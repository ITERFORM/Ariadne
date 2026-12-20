// dd/agent/tape_window.cpp — one agent's tape window: the transcript it sends,
// and the direct adjustment that keeps it inside the server's window.
#include "dd/agent/tape_window.hpp"

#include <cctype>
#include <cstdlib>
#include <algorithm>

#include "dd/core/message.hpp"

namespace dd::agent {

namespace {
// The error text with its line breaks folded: the parser reads numbers, not layout.
std::string squash(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    bool space = false;
    for (const char c : s) {
        const bool ws = c == '\n' || c == '\r' || c == '\t' || c == ' ';
        if (ws) { if (!space && !o.empty()) o += ' '; space = true; }
        else { o += c; space = false; }
    }
    return o;
}
}  // namespace

// ---- the server's refusal for the window ----
// One parser for the shapes the servers and proxies emit. The engine's compaction
// and this window read the same numbers, so they live in one place.
bool parse_window_refusal(const std::string& what, long* prompt, long* window) {
    const std::string t = squash(what);
    if (t.empty()) return false;
    long p = -1, w = -1;

    // limbo's K/V pool: "the prompt needs 5888 positions, the K/V pool holds 4096
    // positions in all and the other slots take 1024 of them"
    if (t.find("the prompt needs ") != std::string::npos && t.find("positions") != std::string::npos &&
        t.find("holds") != std::string::npos) {
        const size_t k = t.find("the prompt needs ");
        size_t e = k + std::string("the prompt needs ").size();
        while (e < t.size() && std::isdigit(static_cast<unsigned char>(t[e]))) ++e;
        p = e > k + 17 ? std::atol(t.substr(k + 17, e - k - 17).c_str()) : 0;
        const size_t h = t.find("holds ");
        e = h == std::string::npos ? 0 : h + 6;
        const size_t b = e;
        while (e < t.size() && std::isdigit(static_cast<unsigned char>(t[e]))) ++e;
        w = e > b ? std::atol(t.substr(b, e - b).c_str()) : 0;
        if (p > 0 && w > 0) {
            if (prompt) *prompt = p;
            if (window) *window = w;
            return true;
        }
    }

    // limbo's window refusal: "the prompt has 16384 tokens, the context holds 8192"
    {
        const std::string k1 = "the prompt has ";
        const std::string k2 = "context holds ";
        const size_t a = t.find(k1);
        if (a != std::string::npos) {
            size_t e = a + k1.size();
            const size_t b = e;
            while (e < t.size() && std::isdigit(static_cast<unsigned char>(t[e]))) ++e;
            if (e > b) {
                p = std::atol(t.substr(b, e - b).c_str());
                const size_t c = t.find(k2, a);
                if (c != std::string::npos) {
                    e = c + k2.size();
                    const size_t d = e;
                    while (e < t.size() && std::isdigit(static_cast<unsigned char>(t[e]))) ++e;
                    if (e > d) w = std::atol(t.substr(d, e - d).c_str());
                }
            }
        }
        if (p > 0 && w > 0) {
            if (prompt) *prompt = p;
            if (window) *window = w;
            return true;
        }
    }

    // A provider's: "request exceeds the context window: prompt (N tokens) ... in
    // the context (M)".
    if (t.find("exceeds the context window") != std::string::npos ||
        (t.find("context window") != std::string::npos && t.find("token") != std::string::npos)) {
        const auto digits_after = [&](const std::string& key) -> long {
            const size_t k = t.find(key);
            if (k == std::string::npos) return -1;
            const size_t b = k + key.size();
            size_t e = b;
            while (e < t.size() && std::isdigit(static_cast<unsigned char>(t[e]))) ++e;
            return e > b ? std::atol(t.substr(b, e - b).c_str()) : -1;
        };
        p = digits_after("prompt (");
        w = digits_after("in the context (");
        if (p < 0) p = digits_after("prompt is ");
        if (w < 0) w = digits_after("context is ");
        if (p >= 0 && w > 0) {
            if (prompt) *prompt = p;
            if (window) *window = w;
            return true;
        }
    }
    return false;
}

// ---- the window ----
void TapeWindow::push(core::Message m) { items_.push_back(std::move(m)); }

long TapeWindow::estimate() const {
    long n = 0;
    for (const auto& m : items_) n += static_cast<long>(m.content.size()) / 4;
    return n;
}

long TapeWindow::limit() const {
    // A refusal at the edge means the prompt left the answer no room, so a sized
    // window aims under the server's by a margin rather than at it. The next
    // refusal re-sizes and adjusts again; the margin is self-correcting.
    return window_ > 0 ? window_ - 1024 : 0;
}

bool TapeWindow::on_refusal(const std::string& what) {
    long p = 0, w = 0;
    if (!parse_window_refusal(what, &p, &w)) return false;
    prompt_seen_ = p;
    window_ = w;
    return true;
}

bool TapeWindow::adjust() {
    const size_t n = items_.size();
    if (n < 2) return false;

    // The live tail: the tool results of the group in flight, and the assistant
    // call that opened it. Everything before is history the window may collapse.
    size_t tail = n;
    while (tail > 1 && items_[tail - 1].role == "tool") --tail;
    if (tail > 1 && items_[tail - 1].role == "assistant" && items_[tail - 1].has_tool_calls()) --tail;

    // The floor: the standing prompt (the first message), every anchor (a user
    // message -- the question, or the request a refusal must not erase), and the
    // live tail.
    std::vector<std::string> gone_names;
    std::size_t steps = 0;
    for (size_t i = 1; i < tail; ++i) {
        if (items_[i].role == "user") continue;
        if (items_[i].role == "assistant")
            for (const auto& tc : items_[i].tool_calls) gone_names.push_back(tc.name);
        ++steps;
    }
    if (steps == 0) return false;

    // The line that names what ran: the collapse's only statement.
    std::string line = "The session ran " + std::to_string(steps) + " step";
    if (steps != 1) line += "s";
    if (!gone_names.empty()) {
        line += " (tools: ";
        for (size_t i = 0; i < gone_names.size(); ++i) {
            if (i) line += ", ";
            line += gone_names[i];
        }
        line += ")";
    }
    line += " — the tape window was adjusted directly; the steps above collapsed.";

    std::vector<core::Message> next;
    next.reserve(n - steps + 1);
    next.push_back(items_[0]);
    core::Message note;
    note.role = "user";
    note.content = std::move(line);
    next.push_back(std::move(note));
    for (size_t i = 1; i < tail; ++i)
        if (items_[i].role == "user") next.push_back(items_[i]);
    for (size_t i = tail; i < n; ++i) next.push_back(items_[i]);
    items_ = std::move(next);
    return true;
}

bool TapeWindow::keep_within() {
    if (window_ <= 0) return false;
    if (estimate() <= limit()) return false;
    return adjust();
}

}  // namespace dd::agent