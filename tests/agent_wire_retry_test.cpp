// The wire's send policy: which failures a request is re-sent for, how long the pause
// before the second send is, and what a re-send would cost once the stream has already
// spoken. A fake endpoint on loopback is the only way to count sends — curl's own answer
// cannot tell you how many times it connected, so the server counts connections instead.
#include "dd/agent/http_llm.hpp"
#include "dd/agent/retry.hpp"
#include "dd/net/http.hpp"

#include <curl/curl.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "dd/core/message.hpp"

using dd::agent::CallStats;
using dd::agent::HttpLLM;
using dd::agent::WireFailure;
using dd::agent::WireResult;
using dd::core::Message;
using dd::core::json_arr;

static int g_fail = 0;
static void chk(bool ok, const std::string& label) {
    if (!ok) { ++g_fail; std::printf("FAIL %s\n", label.c_str()); }
}

// ── A one-shot HTTP endpoint on loopback ───────────────────────────────────────
// It answers each connection with the next response in `answers`. Nothing is ever
// answered twice, so a third connection is a failure the test can see rather than a
// hang it has to explain.
struct FakeEndpoint {
    std::vector<std::string> answers;
    std::atomic<int> served{0};
    std::atomic<bool> stop{false};
    int fd = -1;
    uint16_t port = 0;
    std::thread th;
    // A keep-alive server holds the socket open after the answer and waits for the next
    // request on it. Every real backend does this (llama-server, vLLM, OpenAI), so a
    // a reader that ends a turn on the socket rather than on the stream's terminator is
    // only caught by a server that keeps the connection — which `hold_ms` stages.
    int hold_ms = 0;
    // > 0: the answer dribbles out in 64-byte pieces this far apart. A stream that keeps
    // moving must never be called a stall, however long the whole answer takes — the clock
    // measures the gaps, not the call's age.
    int drip_ms = 0;
    std::vector<std::pair<int, std::chrono::steady_clock::time_point>> held_;
    // Every request as it arrived, headers and body. The client's own view of what it sent is
    // not evidence; these bytes are what a provider would file the call under.
    mutable std::mutex mu;
    std::vector<std::string> requests;

    std::string request(size_t i) const {
        std::lock_guard<std::mutex> lk(mu);
        return i < requests.size() ? requests[i] : std::string();
    }

    FakeEndpoint(std::vector<std::string> a, int answers_after = 1) : answers(std::move(a)) {
        for (int i = 0; i < answers_after; ++i) answers.push_back(kClosed);
    }

    static const std::string kClosed;   // a server with nothing left to say

    void start() {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(fd, 8) != 0) {
            std::printf("FAIL cannot bind a loopback endpoint\n");
            ++g_fail;
            return;
        }
        socklen_t len = sizeof(a);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        th = std::thread([this] { run(); });
    }

    void halt() {
        stop.store(true);
        if (th.joinable()) th.join();
        if (fd >= 0) { ::close(fd); fd = -1; }
        for (const auto& h : held_) ::close(h.first);
        held_.clear();
    }

    void run() {
        for (;;) {
            // A held socket that ran out its hold closes: the test cannot hang on one.
            for (size_t i = 0; i < held_.size();) {
                if (std::chrono::steady_clock::now() >= held_[i].second) { ::close(held_[i].first); held_.erase(held_.begin() + static_cast<long>(i)); }
                else ++i;
            }
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, 150) <= 0) {
                if (stop.load()) return;
                continue;
            }
            const int c = ::accept(fd, nullptr, nullptr);
            if (c < 0) return;

            // Read the request whole: a body left unread makes curl see a broken pipe on
            // its own write, which is a hiccup the test did not stage.
            std::string req;
            size_t need = 0;
            bool headers = false;
            while (!headers || req.size() < need) {
                char buf[2048];
                const ssize_t n = ::recv(c, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
                if (!headers && req.find("\r\n\r\n") != std::string::npos) {
                    headers = true;
                    const size_t body_at = req.find("\r\n\r\n") + 4;   // first byte of the body
                    const size_t at = req.find("Content-Length: ");
                    // Content-Length counts the body, not the bytes seen so far. The body is
                    // usually already in this very read, so adding the length to req.size()
                    // waits for bytes that never come.
                    need = body_at + (at < body_at ? std::strtoul(req.c_str() + at + 16, nullptr, 10) : 0);
                }
            }
            // The cut-off point: a cancelled call connects but never asks. Serving nothing
            // for it is what keeps "zero retries" true rather than merely unobserved.
            if (!headers) { ::close(c); continue; }
            { std::lock_guard<std::mutex> lk(mu); requests.push_back(req); }

            const int n = ++served;
            const std::string& resp = n <= static_cast<int>(answers.size()) ? answers[n - 1] : kClosed;
            if (resp != kClosed && drip_ms <= 0) ::send(c, resp.data(), resp.size(), MSG_NOSIGNAL);
            else if (resp != kClosed) {
                for (size_t at = 0; at < resp.size();) {
                    const size_t n = at + 64 < resp.size() ? 64 : resp.size() - at;
                    ::send(c, resp.data() + at, n, MSG_NOSIGNAL);
                    at += n;
                    if (at < resp.size()) std::this_thread::sleep_for(std::chrono::milliseconds(drip_ms));
                }
            }
            if (hold_ms > 0 && resp != kClosed) held_.emplace_back(c, std::chrono::steady_clock::now() + std::chrono::milliseconds(hold_ms));
            else ::close(c);
        }
    }
};

const std::string FakeEndpoint::kClosed = "";

// A response with the body's own length in the header, so curl reads exactly what is there.
// `extra` is how a server adds a header a body cannot carry — Retry-After, here.
static std::string http(long status, const std::string& body, const std::string& ctype = "application/json",
                        const std::string& extra = "") {
    const char* reason = status == 200 ? "OK"
                       : status == 429 ? "Too Many Requests"
                       : status == 500 ? "Internal Server Error"
                       : status == 501 ? "Not Implemented"
                       : status == 503 ? "Service Unavailable"
                       : "Bad Request";
    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
    head += "Content-Type: " + ctype + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" +
            extra + "Connection: close\r\n\r\n";
    return head + body;
}

static const char* kSse =
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"},\"finish_reason\":null}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"2 + 2 = 4\"},\"finish_reason\":null}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":9}}\n\n"
    "data: [DONE]\n\n";

static HttpLLM endpoint_llm(const FakeEndpoint& ep) {
    HttpLLM llm;
    llm.base_url = "http://127.0.0.1:" + std::to_string(ep.port) + "/v1";
    llm.model = "test-model";
    llm.stall_timeout_s = 5;   // a call that stops moving is a test failure, not a hang
    return llm;
}

static Message user(const std::string& text) {
    Message m;
    m.role = "user";
    m.content = text;
    return m;
}

int main() {
    curl_global_init(CURL_GLOBAL_DEFAULT);

    // ── The policy itself: which failures a second send can turn into an answer ──
    chk(dd::agent::wire_failure(WireResult{CURLE_COULDNT_CONNECT, 0, false, false, false, false, false}) == WireFailure::Transient,
        "refused connect is transient");
    chk(dd::agent::wire_failure(WireResult{CURLE_RECV_ERROR, 0, false, false, false, false, false}) == WireFailure::Transient,
        "socket cut before a byte is transient");
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 500, false, false, false, false, false}) == WireFailure::Transient,
        "a 5xx that handed nothing out is transient");
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 500, false, false, true, false, false}) == WireFailure::Answer,
        "a 5xx after the stream spoke is an answer");
    chk(dd::agent::wire_failure(WireResult{CURLE_RECV_ERROR, 0, false, false, true, false, false}) == WireFailure::Answer,
        "a socket cut after the stream spoke is an answer");
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 400, false, false, false, false, false}) == WireFailure::Answer,
        "a 400 is an answer, not a hiccup");
    // An error chunk under a 200 is the provider failing: before the first token it is a state
    // ("please retry the request", in the upstream's own words), after one it is an answer --
    // a second send there would hand the caller the same words twice.
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 200, false, false, false, false, true}) == WireFailure::Transient,
        "an error chunk before the first token is a provider hiccup");
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 200, false, false, true, false, true}) == WireFailure::Answer,
        "an error chunk after the stream spoke is an answer");
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 200, false, false, false, false, false}) == WireFailure::None,
        "a streamed answer is an answer");
    chk(dd::agent::wire_failure(WireResult{CURLE_ABORTED_BY_CALLBACK, 0, false, true, false, false, false}) == WireFailure::Cancelled,
        "a cut call is never transient");
    // The stall clock fires on the SERVER's silence, which is a state, not a verdict: before
    // the first word it is the same case as a provider that failed before its first token and
    // one more send can differ. After words were handed out it is final — those words are kept
    // (HttpLLM returns them as a wire_cut reply) and a re-send would say them twice.
    chk(dd::agent::wire_failure(WireResult{CURLE_OPERATION_TIMEDOUT, 0, true, false, false, false, false}) == WireFailure::Transient,
        "a silent server before the first word is worth one more send");
    chk(dd::agent::wire_failure(WireResult{CURLE_OPERATION_TIMEDOUT, 0, true, false, true, false, false}) == WireFailure::Answer,
        "a stall after the stream spoke is final: the words are kept, never re-sent");
    chk(dd::agent::wire_failure(WireResult{CURLE_WRITE_ERROR, 0, false, false, false, true, false}) == WireFailure::Answer,
        "the byte cap answering is not a hiccup");
    // A keep-alive server holds the socket after `data: [DONE]`; curl aborts the transfer
    // there, so its write error is the reader stopping. A policy that read it as a socket
    // fact would re-send a stream whose words the caller already has.
    chk(dd::agent::wire_failure(WireResult{CURLE_WRITE_ERROR, 200, false, false, true, false, false, true}) == WireFailure::None,
        "a stream that reached its terminator is an answer");
    chk(!dd::agent::transient(dd::agent::wire_failure(WireResult{CURLE_WRITE_ERROR, 200, false, false, true, false, false, true})),
        "a completed stream is never re-sent");
    chk(dd::agent::transient(WireFailure::Transient) && !dd::agent::transient(WireFailure::Answer) &&
            !dd::agent::transient(WireFailure::Cancelled) && !dd::agent::transient(WireFailure::None),
        "only Transient is re-sent");

    // ── A rate limit is a "come back", not a verdict ──
    // 429 was the case this policy got wrong: the request was never refused, it was not
    // served yet. 501 and the rest of the 4xx are verdicts, and re-sending those is the toy.
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 429, false, false, false, false, false}) == WireFailure::Transient,
        "a 429 is transient");
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 408, false, false, false, false, false}) == WireFailure::Transient,
        "a 408 is transient");
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 503, false, false, false, false, false}) == WireFailure::Transient,
        "a 503 is transient");
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 501, false, false, false, false, false}) == WireFailure::Answer,
        "a 501 is an answer: a second send asks the same unimplementable thing");
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 401, false, false, false, false, false}) == WireFailure::Answer,
        "a 401 is an answer, not a hiccup");
    chk(dd::agent::wire_failure(WireResult{CURLE_OK, 429, false, false, true, false, false}) == WireFailure::Answer,
        "a 429 after the stream spoke is an answer");
    chk(!dd::agent::retryable_status(400) && !dd::agent::retryable_status(501) &&
            !dd::agent::retryable_status(505) && dd::agent::retryable_status(429) &&
            dd::agent::retryable_status(502) && dd::agent::retryable_status(504),
        "only the come-back states are retryable");

    // ── Retry-After is the server's instruction; the budget is the limit ──
    chk(dd::agent::wire_wait_ms(1, 2) >= 2000.0, "a Retry-After longer than the backoff wins");
    chk(dd::agent::wire_wait_ms(1, 0) >= 250.0 && dd::agent::wire_wait_ms(1, 0) <= 375.0,
        "no Retry-After leaves the backoff as the wait");
    chk(dd::agent::wire_wait_ms(3, 0, 250.0, 2000.0, 50000.0) > 0.0,
        "a wait inside the budget is allowed");
    chk(dd::agent::wire_wait_ms(1, 120, 250.0, 2000.0, 400.0) < 0.0,
        "a Retry-After past the budget refuses to send again instead of sleeping");
    chk(dd::agent::wire_wait_ms(20, 0, 250.0, 2000.0, 5000.0) > 0.0,
        "a capped backoff inside a larger budget is allowed");
    chk(dd::agent::wire_wait_ms(20, 0, 250.0, 2000.0, 500.0) < 0.0,
        "a 2s-capped backoff does not fit in 500ms: the send is refused, not taken early");

    // ── A rate limit climbs the operator's ladder, not the millisecond backoff ──
    // Three quick re-sends for a blip, then 1 s, 5 s, 15 s, 30 s, 1 min. The rungs are the
    // contract: a client that comes back inside the server's window spends a send to learn
    // nothing, and one that gives up after 250 ms loses a turn a minute would have saved.
    {
        struct Rung { int attempt; double lo, hi; };
        const Rung rungs[] = {{1, 250.0, 275.0}, {2, 500.0, 550.0}, {3, 1000.0, 1100.0},
                              {4, 1000.0, 1100.0}, {5, 5000.0, 5500.0}, {6, 15000.0, 16500.0},
                              {7, 30000.0, 33000.0}, {8, 60000.0, 66000.0}};
        for (const Rung& r : rungs) {
            const double w = dd::agent::wire_rate_wait_ms(r.attempt, 0);
            chk(w >= r.lo && w <= r.hi, "rate rung " + std::to_string(r.attempt) + " waits " +
                                            std::to_string(static_cast<long>(r.lo)) + " ms (" +
                                            std::to_string(static_cast<long>(w)) + ")");
        }
        chk(dd::agent::wire_rate_wait_ms(9, 0) >= 60000.0, "the minute rung repeats past its end");
        chk(dd::agent::wire_rate_wait_ms(1, 30) >= 30000.0, "a longer Retry-After beats the rung");
        chk(dd::agent::wire_rate_wait_ms(8, 0) > dd::agent::wire_rate_wait_ms(3, 0) * 10.0,
            "the ladder grows by orders of magnitude, not by the millisecond backoff's cap");
        chk(dd::agent::wire_rate_wait_ms(8, 0, 30000.0) < 0.0,
            "a rung past the budget refuses the send instead of taking it early");
        chk(dd::agent::wire_rate_wait_ms(1, 0, 5000.0) > 0.0, "a rung inside the budget is taken");
    }

    // ── The header parser both curl paths share ──
    chk(dd::net::retry_after_seconds("Retry-After: 7\r\n") == 7, "Retry-After: 7 reads as 7s");
    chk(dd::net::retry_after_seconds("retry-after: 12\r\n") == 12, "the header name is case-insensitive");
    chk(dd::net::retry_after_seconds("Retry-After: Wed, 21 Oct 2015 07:28:00 GMT\r\n") == 0,
        "the HTTP-date form is not guessed at");
    chk(dd::net::retry_after_seconds("Content-Type: text/event-stream\r\n") == 0,
        "another header names no wait");

    // ── The pause: milliseconds, doubling, capped, jittered on top ──
    const double a1 = dd::agent::wire_backoff_ms(1);
    const double a2 = dd::agent::wire_backoff_ms(2);
    const double a3 = dd::agent::wire_backoff_ms(3);
    const double a20 = dd::agent::wire_backoff_ms(20);
    chk(a1 >= 250.0 && a1 <= 375.0, "first backoff is 250ms plus jitter");
    chk(a2 >= 500.0 && a2 <= 750.0, "second backoff doubles");
    chk(a3 >= 1000.0 && a3 <= 1500.0, "third backoff doubles again");
    chk(a20 >= 2000.0 && a20 <= 3000.0, "the backoff is capped at 2s plus jitter");

    // ── A restarting server: 500 on the first connection, 200 on the second ──
    {
        FakeEndpoint ep({http(500, "{\"error\":{\"message\":\"model still loading\"}}"), http(200, kSse, "text/event-stream")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        int sends_seen = 0;
        double latency_seen = 0;
        llm.on_stats = [&](const CallStats& st) { sends_seen = st.attempts; latency_seen = st.latency_ms; };
        const auto t0 = std::chrono::steady_clock::now();
        std::string answer;
        bool threw = false;
        try { answer = llm.chat({user("hi")}, json_arr()).content; } catch (const std::exception&) { threw = true; }
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ep.halt();
        chk(!threw && answer == "2 + 2 = 4", "the second send answers the turn");
        chk(ep.served.load() == 2, "exactly two connections");
        chk(sends_seen == 2, "the reply says two sends");
        chk(elapsed >= 245.0, "the backoff was waited out, not skipped");
        chk(latency_seen >= 245.0, "latency counts the whole wait, not just the send that answered");
    }

    // ── A refused request: one send, no pause ──
    {
        FakeEndpoint ep({http(400, "{\"error\":{\"message\":\"Unexpected reasoning effort max\"}}")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        const auto t0 = std::chrono::steady_clock::now();
        std::string what;
        try { llm.chat({user("hi")}, json_arr()); } catch (const std::exception& e) { what = e.what(); }
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ep.halt();
        chk(what.find("Unexpected reasoning effort max") != std::string::npos, "the server's own words come back");
        chk(ep.served.load() == 1, "a 400 is never re-sent");
        chk(elapsed < 200.0, "no backoff was paid for a 400");
    }

    // -- A stream that already spoke, then died: the words are kept and the turn continues --
    // The partial comes back as the answer it almost is (finish_reason "wire_cut") instead of
    // an exception: the agent loop continues the turn from it exactly like a budget-cut reply.
    // A re-send stays forbidden -- the caller already has these words on screen.
    {
        std::string partial = R"(data: {"choices":[{"index":0,"delta":{"content":"half"},"finish_reason":null}]}

)";
        std::string resp = std::string("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: ") +
                           std::to_string(partial.size() + 100) + "\r\nConnection: close\r\n\r\n" + partial;
        FakeEndpoint ep({resp}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        std::string streamed;
        llm.on_content = [&](const std::string& d) { streamed += d; };
        Message got;
        bool threw = false;
        try { got = llm.chat({user("hi")}, json_arr()); } catch (const std::exception&) { threw = true; }
        ep.halt();
        chk(streamed == "half", "the delta the caller got is the delta the caller keeps");
        chk(ep.served.load() == 1, "a stream that spoke is never re-sent");
        chk(!threw && got.content == "half", "a cut stream's words come back, not an exception");
        chk(got.finish_reason == "wire_cut", "and are marked cut, so the turn continues from them");
    }

    // -- A stream that keeps moving is never a stall, however long the answer takes --
    // The clock must reset on bytes, not on the call's age: pieces arriving every 500 ms for
    // seconds outlive the 2 s stall guard twice over and must still answer the turn. This is
    // the regression for the dead counter -- a stall clock that measured wall time killed
    // every healthy long stream at exactly stall_timeout_s and filed it as "no bytes".
    {
        FakeEndpoint ep({http(200, kSse, "text/event-stream")}, 0);
        ep.drip_ms = 500;
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        llm.stall_timeout_s = 2;
        const auto t0 = std::chrono::steady_clock::now();
        std::string answer;
        bool threw = false;
        try { answer = llm.chat({user("hi")}, json_arr()).content; } catch (const std::exception&) { threw = true; }
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ep.halt();
        chk(!threw && answer == "2 + 2 = 4", "a slow drip answers the turn instead of dying at the guard");
        chk(ep.served.load() == 1, "a healthy stream is sent once");
        chk(elapsed > 2000.0, "and it outlived the stall guard while moving (" +
                                  std::to_string(static_cast<long>(elapsed)) + " ms)");
    }

    // -- A server that goes silent before the first word: one more send, not the ladder --
    // Headers, then nothing, and the socket held open so only the stall clock ends the read.
    // Silence is a come-back state; the second send is what answers the turn.
    {
        const std::string silent = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n";
        FakeEndpoint ep({silent, http(200, kSse, "text/event-stream")}, 0);
        ep.hold_ms = 6000;
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        llm.stall_timeout_s = 2;
        std::string answer;
        bool threw = false;
        try { answer = llm.chat({user("hi")}, json_arr()).content; } catch (const std::exception&) { threw = true; }
        ep.halt();
        chk(!threw && answer == "2 + 2 = 4", "a silent first send is asked once more, then answered");
        chk(ep.served.load() == 2, "silence costs exactly one more connection, not the ladder");
    }

    // -- Silence on both sends: two connections, then the honest reason --
    {
        const std::string silent = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n";
        FakeEndpoint ep({silent, silent}, 0);
        ep.hold_ms = 6000;
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        llm.stall_timeout_s = 2;
        std::string what;
        try { llm.chat({user("hi")}, json_arr()); } catch (const std::exception& e) { what = e.what(); }
        ep.halt();
        chk(what.find("curl: stalled") != std::string::npos,
            "the failure says the wire went quiet, got '" + what + "'");
        chk(what.find("(0 bytes had arrived)") != std::string::npos,
            "and reports what actually arrived, not just the configured guard");
        chk(what.find("(after 2 sends)") != std::string::npos, "and says it was asked twice");
        chk(ep.served.load() == 2, "a silent server is asked twice, never nine times");
    }

    // ── The provider fails before the first token: nothing was spoken, so a re-send is free ──
    // OpenRouter hands an upstream provider's failure over as an SSE error chunk inside a 200
    // stream — "Upstream error from Sail Research: The response stream was interrupted and could
    // not be recovered. Please retry the request." The server asks for the retry in words, and a
    // 200 was filed as an answer: the turn died with nothing handed out.
    {
        const std::string upstream =
            "data: {\"error\":{\"message\":\"Upstream error from Sail Research: The response stream "
            "was interrupted and could not be recovered. Please retry the request.\"}}\n\n";
        FakeEndpoint ep({http(200, upstream, "text/event-stream"), http(200, kSse, "text/event-stream")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        CallStats seen;
        llm.on_stats = [&](const CallStats& st) { seen = st; };
        std::string answer;
        bool threw = false;
        try { answer = llm.chat({user("hi")}, json_arr()).content; } catch (const std::exception&) { threw = true; }
        ep.halt();
        chk(!threw && answer == "2 + 2 = 4", "a provider that failed before the first token is asked again");
        chk(ep.served.load() == 2, "and that costs exactly one more connection");
        chk(seen.status == 200 && seen.first_status == 200, "both sends were 200s: the body was the failure");
    }

    // ── The same failure as a plain JSON body under 200: a failure, never an empty answer ──
    // A 200 whose body is not a stream and not an answer carries the error the operator needs;
    // read as "the call succeeded with no words", the turn ends with an empty assistant message
    // and the loop moves on as if the model had said nothing.
    {
        const std::string body =
            "{\"error\":{\"message\":\"Upstream error from Sail Research: no first token\"}}";
        FakeEndpoint ep({http(200, body), http(200, body)}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        std::string what;
        try { llm.chat({user("hi")}, json_arr()); } catch (const std::exception& e) { what = e.what(); }
        ep.halt();
        chk(ep.served.load() == 2, "a bodiless 200 is asked again once");
        chk(what.find("Sail Research") != std::string::npos, "then the upstream's own words come back");
    }

    // ── A call the operator cut: zero retries ──
    {
        FakeEndpoint ep({http(200, kSse, "text/event-stream")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        std::atomic<bool> interrupt{true};   // already cut before the call began
        llm.cancel = &interrupt;
        const auto t0 = std::chrono::steady_clock::now();
        std::string what;
        try { llm.chat({user("hi")}, json_arr()); } catch (const std::exception& e) { what = e.what(); }
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ep.halt();
        chk(what == "interrupted", "a cut call says it was cut");
        // curl may have written the request before its progress callback sees the flag, so
        // the proof is that the server was reached once and no pause was paid — never twice.
        chk(ep.served.load() <= 1, "a cut call never reached the server twice");
        chk(elapsed < 200.0, "a cut call pays no backoff");
    }

    // ── A keep-alive server: the terminator ends the turn, not the socket ──
    // No Content-Length, no `Connection: close`, and the socket held open after the last
    // byte — exactly what llama-server and vLLM do. Without the terminator the transfer
    // sits on that socket until the stall clock fires, so every turn costs the stall
    // timeout and is filed as a stalled server.
    {
        const std::string body = std::string(kSse);
        const std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n\r\n" + body;
        FakeEndpoint ep({resp}, 0);
        ep.hold_ms = 4000;   // longer than the call's 5s stall guard: a hang would show as a stall
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        const auto t0 = std::chrono::steady_clock::now();
        std::string answer;
        bool threw = false;
        try { answer = llm.chat({user("hi")}, json_arr()).content; } catch (const std::exception&) { threw = true; }
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ep.halt();
        chk(!threw && answer == "2 + 2 = 4", "a keep-alive stream is answered whole");
        chk(elapsed < 1000.0, "the turn ends at the terminator, not at the stall clock");
        chk(ep.served.load() == 1, "a completed turn is never re-sent");
    }

    // ── DD_WIRE_ATTEMPTS=1 is the old one-shot wire ──
    {
        FakeEndpoint ep({http(500, "{\"error\":{\"message\":\"model still loading\"}}")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        llm.retry_attempts = 1;
        std::string what;
        try { llm.chat({user("hi")}, json_arr()); } catch (const std::exception& e) { what = e.what(); }
        ep.halt();
        chk(what.find("model still loading") != std::string::npos, "the failure still names the server's reason");
        chk(what.find("sends") == std::string::npos, "a single send is not counted as a retry");
        chk(ep.served.load() == 1, "one attempt means one connection");
    }

    // ── A prewarm fill takes the same policy ──
    {
        FakeEndpoint ep({http(500, "{}"), http(200, "{}")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        const bool filled = llm.prime(llm.body({user("hi")}, json_arr()), nullptr, 2000);
        ep.halt();
        chk(filled, "the cache fill lands on the second send");
        chk(ep.served.load() == 2, "the prewarm re-sent once, no more");
    }

    // ── A rate limit: 429 with Retry-After, then the answer ──
    {
        FakeEndpoint ep({http(429, "{\"error\":{\"message\":\"rate limit\"}}", "application/json", "Retry-After: 1\r\n"),
                         http(200, kSse, "text/event-stream")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        int sends_seen = 0;
        llm.on_stats = [&](const CallStats& st) { sends_seen = st.attempts; };
        const auto t0 = std::chrono::steady_clock::now();
        std::string answer;
        bool threw = false;
        try { answer = llm.chat({user("hi")}, json_arr()).content; } catch (const std::exception&) { threw = true; }
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ep.halt();
        chk(!threw && answer == "2 + 2 = 4", "a 429 is waited out and the turn answers");
        chk(ep.served.load() == 2, "a 429 costs exactly one more connection");
        chk(sends_seen == 2, "the reply says two sends");
        chk(elapsed >= 990.0, "the server's Retry-After was waited out, not the 250ms backoff");
    }

    // ── Three rate limits in a row are waited out, not three sends and a dead turn ──
    {
        const std::string limited = http(429, "{\"error\":{\"message\":\"rate limit\"}}");
        // The answer carries the headers an operator would act on, next to the plumbing that
        // says nothing about the call: /verbose verbose shows the first and never the second.
        FakeEndpoint ep({limited, limited, limited,
                         http(200, kSse, "text/event-stream",
                              "x-ratelimit-remaining-requests: 199\r\nserver: fake-openrouter\r\n")},
                        0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        int sends_seen = 0;
        CallStats seen;
        llm.on_stats = [&](const CallStats& st) { sends_seen = st.attempts; seen = st; };
        const auto t0 = std::chrono::steady_clock::now();
        std::string answer;
        bool threw = false;
        try { answer = llm.chat({user("hi")}, json_arr()).content; } catch (const std::exception&) { threw = true; }
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ep.halt();
        chk(!threw && answer == "2 + 2 = 4", "three 429s in a row still answer the turn");
        chk(ep.served.load() == 4, "the ladder's first three rungs are three more sends");
        chk(sends_seen == 4, "the reply says four sends");
        chk(elapsed >= 1700.0, "the quick rungs were waited out: 250 ms + 500 ms + 1 s (" +
                                   std::to_string(static_cast<long>(elapsed)) + " ms)");
        // The numbers a verbose run shows are the numbers the call measured: what answered,
        // what started the climb, the wall clock the pauses cost, and the headers.
        chk(seen.status == 200, "the stats name the status that answered");
        chk(seen.first_status == 429, "and the status that started the re-sends");
        chk(seen.waited_ms >= 1700.0 && seen.waited_ms <= elapsed,
            "the wait is counted, and it is inside the call's own latency");
        chk(seen.last_wait_ms >= 990.0, "the last pause is the last rung, 1 s");
        chk(seen.headers.find("x-ratelimit-remaining-requests: 199") != std::string::npos,
            "a header an operator can act on reaches the stats");
        chk(seen.headers.find("content-type") == std::string::npos, "transport plumbing does not");
        std::printf("rate ladder live: %d sends over %ld ms (rungs 250/500/1000 ms)\n",
                    ep.served.load(), static_cast<long>(elapsed));
    }

    // ── The budget bounds the ladder, not the server's own number. "Retry-After: 180" out of a
    //    150 s budget used to end the operator's first prompt of a session; obeying the number it
    //    handed over is cheaper than the wasted turn and is the only true reading of the sentence ──
    {
        FakeEndpoint ep({http(429, "{\"error\":{\"message\":\"rate limit\"}}", "application/json", "Retry-After: 2\r\n"),
                         http(200, kSse, "text/event-stream")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        llm.retry_budget_ms = 400;        // the ladder has no room for two seconds ...
        llm.retry_after_cap_ms = 30000;   // ... but an instruction inside the ceiling does
        std::vector<std::pair<long, double>> announced;   // what a screen would have shown
        llm.on_wait = [&announced](long status, long, double ms, const std::string&) { announced.push_back({status, ms}); };
        const auto t0 = std::chrono::steady_clock::now();
        std::string what;
        try { llm.chat({user("hi")}, json_arr()); } catch (const std::exception& e) { what = e.what(); }
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ep.halt();
        chk(what.empty(), "an instructed wait inside the ceiling answers the turn instead of failing it");
        chk(ep.served.load() == 2, "the second send is made, not given up on");
        chk(elapsed >= 1900.0, "the server's own number was obeyed (" + std::to_string(static_cast<long>(elapsed)) + " ms)");
        chk(announced.size() == 2 && announced[0].first == 429 && announced[0].second >= 1900.0 && announced[1].second == 0.0,
            "the pause announces itself, and its end");
    }

    // ── Past the ceiling it is not obeyed: the number on the screen is one the operator can act on ──
    {
        FakeEndpoint ep({http(429, "{\"error\":{\"message\":\"rate limit\"}}", "application/json", "Retry-After: 120\r\n"),
                         http(200, kSse, "text/event-stream")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        llm.retry_budget_ms = 400;         // a turn that cannot wait two minutes
        llm.retry_after_cap_ms = 30000;    // and a ceiling below what the server asked
        const auto t0 = std::chrono::steady_clock::now();
        std::string what;
        try { llm.chat({user("hi")}, json_arr()); } catch (const std::exception& e) { what = e.what(); }
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ep.halt();
        chk(ep.served.load() == 1, "a wait past the ceiling is not taken: one connection");
        chk(elapsed < 1000.0, "the client does not sleep toward a failure it already knows");
        chk(what.find("rate limit") != std::string::npos, "the server's own words still come back");
        chk(what.find("120") != std::string::npos, "the failure names the wait the server asked for");
        chk(what.find("ceiling") != std::string::npos, "the failure says which limit stopped it");
        chk(what.find("retry_after_cap_ms") != std::string::npos, "and names the knob that would raise it");
    }

    // ── A ceiling per instruction is not a bound on the call: nine sends that each obey a 180 s
    //    instruction is twenty-seven minutes of one turn spent asleep, which is exactly what a
    //    provider that keeps saying 429 produces. The total allowance for instructed waiting ends it. ──
    {
        FakeEndpoint ep({http(429, "{\"error\":{\"message\":\"rate limit exceeded\"}}", "application/json",
                            "Retry-After: 2\r\n"),
                         http(429, "{\"error\":{\"message\":\"rate limit exceeded\"}}", "application/json",
                              "Retry-After: 2\r\n"),
                         http(200, kSse, "text/event-stream")},
                        0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        llm.retry_attempts = 9;           // the ladder's full count, which used to mean 9 x 180 s
        llm.retry_after_cap_ms = 30000;   // every instruction is well inside the per-instruction ceiling ...
        llm.retry_after_total_ms = 3000;  // ... and only one of them fits what the call may spend
        std::vector<std::string> said;    // what the screen would have shown
        llm.on_wait = [&said](long, long, double, const std::string& why) { said.push_back(why); };
        std::string what;
        try { llm.chat({user("hi")}, json_arr()); } catch (const std::exception& e) { what = e.what(); }
        ep.halt();
        chk(ep.served.load() == 2, "the first instructed wait is taken and the next one is refused");
        chk(!said.empty() && said[0].find("rate limit exceeded") != std::string::npos,
            "the pause carries the server's own sentence, not just the status");
        chk(what.find("rate limit exceeded") != std::string::npos, "the failure carries it too");
        chk(what.find("retry_after_total_ms") != std::string::npos, "and names the knob that would allow more: " + what);
        chk(what.find("already gone") != std::string::npos, "it says how much instructed waiting is spent: " + what);
    }

    // ── A spent budget is spent: 0 left, never read as "unbounded" ──
    {
        FakeEndpoint ep({http(429, "{\"error\":{\"message\":\"rate limit\"}}", "application/json"),
                         http(200, kSse, "text/event-stream")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        llm.retry_budget_ms = 120;   // shorter than the first rung, and no instruction came
        std::string what;
        try { llm.chat({user("hi")}, json_arr()); } catch (const std::exception& e) { what = e.what(); }
        ep.halt();
        chk(ep.served.load() == 1, "no instruction, no room: the ladder stops at the budget");
        chk(what.find("budget") != std::string::npos, "and the failure says so");
    }

    // ── A verdict on the request: 501 is never re-sent ──
    {
        FakeEndpoint ep({http(501, "{\"error\":{\"message\":\"not implemented\"}}")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        const auto t0 = std::chrono::steady_clock::now();
        std::string what;
        try { llm.chat({user("hi")}, json_arr()); } catch (const std::exception& e) { what = e.what(); }
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ep.halt();
        chk(ep.served.load() == 1, "a 501 is never re-sent");
        chk(elapsed < 200.0, "no backoff was paid for a 501");
        chk(what.find("not implemented") != std::string::npos, "the 501's own words come back");
    }

    // ── What the operator asked the upstream for reaches the wire ──
    // One model is served by many providers, and only a request field says which one
    // answers; this transport has no key of its own for it, so the operator's fields
    // ride along verbatim. body() is a pure function, so the contract is checked on the
    // bytes it builds - no endpoint is needed, and none of it is policy we invent.
    {
        HttpLLM llm;
        llm.model = "the-model-we-chose";
        llm.extra = dd::core::json_parse(
            "{\"provider\":{\"only\":[\"deepseek\"],\"allow_fallbacks\":false},"
            "\"model\":\"a-name-the-operator-picked\"}");
        const std::string wire = dd::core::json_dump(llm.body({user("hi")}, json_arr()));
        chk(wire.find("\"only\":[\"deepseek\"]") != std::string::npos,
            "the provider pin reaches the wire verbatim");
        chk(wire.find("\"allow_fallbacks\":false") != std::string::npos,
            "refusing a substitute survives as false, not as a dropped key");
        chk(wire.find("\"model\":\"the-model-we-chose\"") != std::string::npos,
            "a name we decided is ours: the operator's field cannot replace it");
    }

    // ── A band is sent only when one is set: a server without bands never sees the field ──
    {
        HttpLLM llm;
        llm.model = "m";
        chk(dd::core::json_dump(llm.body({user("hi")}, json_arr())).find("\"band\"") == std::string::npos,
            "no band by default");
        llm.band = 7;
        chk(dd::core::json_dump(llm.body({user("hi")}, json_arr())).find("\"band\":7") != std::string::npos,
            "a child's band rides the request");
    }

    // ── A band replaces the endpoint hook's slot pin ──
    // The hook pins the main conversation to its slot (id_slot). limbo never overrules a pin, so a child that kept it
    // would queue behind the parent's slot and a wave of eight would decode one at a time.
    {
        HttpLLM llm;
        llm.model = "m";
        llm.shape = [](dd::core::Json& b) {
            dd::core::obj_set(b, "id_slot", dd::core::json_num(1));
            dd::core::obj_set(b, "n_cache_reuse", dd::core::json_num(256));
        };
        std::string wire = dd::core::json_dump(llm.body({user("hi")}, json_arr()));
        chk(wire.find("\"id_slot\":1") != std::string::npos, "without a band the hook's pin stays: the main conversation keeps its slot");
        llm.band = 7;
        wire = dd::core::json_dump(llm.body({user("hi")}, json_arr()));
        chk(wire.find("\"id_slot\"") == std::string::npos && wire.find("\"band\":7") != std::string::npos,
            "a child's band goes out without the slot pin, so the server may give it a slot of its own");
        chk(wire.find("\"n_cache_reuse\":256") != std::string::npos, "the hook's other fields still ride a banded request");
    }

    // ── App attribution: the identity a provider files the call under ──
    // A provider that files usage by app (OpenRouter) shows "Unknown" for a call with no
    // Referer and creates no app page for it, so the headers are the whole difference between
    // "Ariadne" and the anonymous bucket. They are read off the request as it arrived.
    {
        // The policy first, on strings: where the headers go and where they do not.
        const auto ar = dd::agent::ariadne_attribution();
        chk(ar.referer == "https://github.com/ITERFORM/ariadne" && ar.title == "Ariadne" && ar.categories == "cli-agent",
            "Ariadne's own identity is the public repository, named and filed as a cli-agent");
        chk(dd::agent::files_usage_by_app("https://openrouter.ai/api/v1") &&
                dd::agent::files_usage_by_app("https://OPENROUTER.ai/api/v1/chat/completions"),
            "an OpenRouter endpoint files usage by app");
        chk(!dd::agent::files_usage_by_app("http://127.0.0.1:8080/v1") &&
                !dd::agent::files_usage_by_app("https://my-gateway.example.com/v1") &&
                !dd::agent::files_usage_by_app("https://openrouter.ai.evil.example/v1"),
            "a local server, a gateway and a look-alike host do not");
        chk(dd::agent::attribution_for("https://openrouter.ai/api/v1", {}).referer == ar.referer,
            "on OpenRouter an unnamed run sends Ariadne's own identity");
        chk(dd::agent::attribution_for("http://127.0.0.1:8080/v1", {}).referer.empty(),
            "a local llama-server gets no referer: there is no app to be there");
        chk(dd::agent::attribution_for("http://127.0.0.1:8080/v1",
                                       {"https://myapp.example.com", "My App", "programming-app"})
                    .referer == "https://myapp.example.com",
            "an operator who named their own app is filed under it, anywhere they point the harness");
        chk(dd::agent::attribution_for("https://openrouter.ai/api/v1", {"not a url", "", ""}).referer == ar.referer,
            "a value that is not a URL names no app: the identity falls back rather than going out broken");
        const dd::core::Json off_bool = dd::core::json_bool(false);
        const dd::core::Json off_word = dd::core::json_str("off");
        const dd::core::Json on_url = dd::core::json_str("https://github.com/ITERFORM/ariadne");
        chk(dd::agent::attribution_off(&off_bool) && dd::agent::attribution_off(&off_word),
            "model.attribution: false / off is the operator turning the headers off");
        chk(!dd::agent::attribution_off(nullptr) && !dd::agent::attribution_off(&on_url),
            "an absent or non-switch value leaves the policy in charge");
    }
    {
        // ... and then on the wire, through a real call.
        FakeEndpoint ep({http(200, kSse, "text/event-stream")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        llm.attribution = dd::agent::ariadne_attribution();
        llm.chat({user("hi")}, json_arr());
        const std::string req = ep.request(0);
        ep.halt();
        chk(req.find("HTTP-Referer: https://github.com/ITERFORM/ariadne") != std::string::npos,
            "the referer URL - the app's identifier - reaches the wire");
        chk(req.find("X-OpenRouter-Title: Ariadne") != std::string::npos, "so does the display name");
        chk(req.find("X-OpenRouter-Categories: cli-agent") != std::string::npos, "and the marketplace category");
    }
    {
        // A prewarm is a whole prompt the provider bills, sent on its own one-shot path: if it
        // went out anonymous, part of Ariadne's traffic would stay in the "Unknown" bucket even
        // though every real call is attributed. Same identity, both paths.
        FakeEndpoint ep({http(200, "{\"choices\":[{\"message\":{\"content\":\"ok\"}}]}")}, 0);
        ep.start();
        HttpLLM llm = endpoint_llm(ep);
        llm.attribution = dd::agent::ariadne_attribution();
        llm.retry_attempts = 1;
        const bool warmed = llm.prime(llm.body({user("hi")}, json_arr()), nullptr, 5000);
        const std::string req = ep.request(0);
        ep.halt();
        chk(warmed, "the prewarm landed");
        chk(req.find("HTTP-Referer: https://github.com/ITERFORM/ariadne") != std::string::npos,
            "a prewarm carries the app identity like a main call");
        chk(req.find("X-OpenRouter-Categories: cli-agent") != std::string::npos, "... categories included");
    }
    {
        // An unnamed transport sends no attribution header at all, and a CR/LF cannot split one.
        FakeEndpoint ep({http(200, kSse, "text/event-stream"), http(200, kSse, "text/event-stream")}, 0);
        ep.start();
        HttpLLM plain = endpoint_llm(ep);
        plain.chat({user("hi")}, json_arr());
        const std::string bare = ep.request(0);
        chk(bare.find("HTTP-Referer") == std::string::npos && bare.find("X-OpenRouter-Title") == std::string::npos,
            "no app named: not one attribution header on the wire");

        HttpLLM evil = endpoint_llm(ep);
        evil.attribution = {"https://myapp.example.com", "My App\r\nX-Injected: 1", ""};
        evil.chat({user("hi")}, json_arr());
        const std::string req = ep.request(1);
        ep.halt();
        // The words survive inside the value; the LINE does not, which is the whole point.
        chk(req.find("\r\nX-Injected:") == std::string::npos, "a CR/LF in a value cannot start a header of its own");
        chk(req.find("X-OpenRouter-Title: My AppX-Injected: 1") != std::string::npos,
            "the value loses the line break and stays one header");
    }

    curl_global_cleanup();
    std::printf(g_fail == 0 ? "wire retry: all ok\n" : "wire retry: %d failed\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
