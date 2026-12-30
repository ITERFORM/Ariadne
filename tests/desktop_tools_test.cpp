// tests/desktop_tools_test.cpp — verifies host-side desktopd UDS protocol,
// typed config validation, PNG multimodal image-marker transport, secret
// redaction, action budgets, ToolContract & ACP classification, and failure modes.
#include "dd/acp/tools.hpp"
#include "dd/core/config.hpp"
#include "dd/core/json.hpp"
#include "dd/core/message.hpp"
#include "dd/core/sha256.hpp"
#include "dd/desktop/client.hpp"
#include "dd/tools/desktop_tools.hpp"
#include "dd/tools/registry.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using namespace dd;

static int failures = 0;
#define CHECK(cond, msg)                                                               \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::cerr << "FAIL (" << __LINE__ << "): " << (msg) << "\n";               \
            ++failures;                                                                \
        }                                                                              \
    } while (0)

namespace {

fs::path test_root() {
    const char* env = std::getenv("DD_TEST_TMP");
    fs::path base = (env && *env) ? fs::path(env) : fs::path("build/tmp");
    fs::path dir = base / ("desktop_test_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

// Minimal valid 1x1 PNG bytes (8-byte magic + minimal chunks).
std::vector<std::uint8_t> sample_png() {
    return {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n',
            0x00, 0x00, 0x00, 0x0D, 'I', 'H', 'D', 'R',
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
            0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xDE};
}

// Real in-process AF_UNIX fake desktopd speaking the exact binary framing protocol.
class FakeDesktopDaemon {
public:
    enum class Mode { Normal, BadPng, WrongRequestId, TruncatedEof, Hang };

    explicit FakeDesktopDaemon(const std::string& sock_path) : path_(sock_path) {
        ::unlink(path_.c_str());
        listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) return;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, path_.c_str(), path_.size() + 1);
        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(listen_fd_, 8) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return;
        }
        worker_ = std::thread([this] { serve(); });
    }

    ~FakeDesktopDaemon() {
        stop_.store(true, std::memory_order_release);
        if (listen_fd_ >= 0) {
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        if (worker_.joinable()) worker_.join();
        ::unlink(path_.c_str());
    }

    bool ok() const { return listen_fd_ >= 0; }
    std::atomic<int> mode{static_cast<int>(Mode::Normal)};
    std::atomic<int> calls_seen{0};

private:
    static bool write_all(int fd, const std::uint8_t* p, std::size_t n) {
        std::size_t off = 0;
        while (off < n) {
            const ssize_t w = ::send(fd, p + off, n - off, MSG_NOSIGNAL);
            if (w <= 0) return false;
            off += static_cast<std::size_t>(w);
        }
        return true;
    }

    void handle_client(int cfd) {
        desktop::FrameReader reader;
        std::uint8_t buf[4096];
        desktop::WireFrame req;
        std::string ferr;
        for (;;) {
            const desktop::FrameStatus st = reader.next_frame(req, ferr);
            if (st == desktop::FrameStatus::Ok) break;
            if (st == desktop::FrameStatus::Error) return;
            const ssize_t r = ::recv(cfd, buf, sizeof(buf), 0);
            if (r <= 0) return;
            if (!reader.feed(buf, static_cast<std::size_t>(r))) return;
        }

        calls_seen.fetch_add(1, std::memory_order_relaxed);
        const Mode m = static_cast<Mode>(mode.load(std::memory_order_acquire));
        if (m == Mode::Hang) {
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            return;
        }
        if (m == Mode::TruncatedEof) {
            const std::uint8_t partial[4] = {10, 0, 0, 0};
            write_all(cfd, partial, sizeof(partial));
            return;
        }

        core::Json j = core::json_parse(req.metadata);
        const std::string req_id = core::json_get(j, "request_id")->str;
        const std::string method = core::json_get(j, "method")->str;
        const core::Json* params = core::json_get(j, "params");

        core::Json resp = core::json_obj();
        core::obj_set(resp, "protocol_version", core::json_num(1));
        core::obj_set(resp, "request_id", core::json_str(m == Mode::WrongRequestId ? "wrong-id" : req_id));
        core::obj_set(resp, "revision", core::json_num(7));

        desktop::WireFrame out;
        if (method == "desktop_status") {
            core::Json data = core::json_obj();
            core::obj_set(data, "window_count", core::json_num(2));
            core::obj_set(data, "focused_title", core::json_str("Firefox"));
            core::obj_set(data, "capture_backend", core::json_str("mit_shm"));
            core::obj_set(resp, "ok", core::json_bool(true));
            core::obj_set(resp, "data", std::move(data));
            core::obj_set(resp, "error", core::json_null());
        } else if (method == "desktop_snapshot") {
            core::Json data = core::json_obj();
            core::obj_set(data, "revision", core::json_num(7));
            core::obj_set(data, "capture_id", core::json_num(42));
            core::obj_set(data, "focus", core::json_str("Firefox"));
            core::obj_set(resp, "ok", core::json_bool(true));
            core::obj_set(resp, "data", std::move(data));
            core::obj_set(resp, "error", core::json_null());
            if (m == Mode::BadPng) out.binary = {'N', 'O', 'T', 'P', 'N', 'G', '!', '!'};
            else out.binary = sample_png();
        } else if (method == "desktop_click") {
            const core::Json* rev = params ? core::json_get(*params, "revision") : nullptr;
            if (!rev || static_cast<long long>(rev->num) != 7) {
                core::obj_set(resp, "ok", core::json_bool(false));
                core::obj_set(resp, "data", core::json_obj());
                core::Json err = core::json_obj();
                core::obj_set(err, "code", core::json_str("stale_session"));
                core::obj_set(err, "message", core::json_str("revision stale; call desktop_snapshot first"));
                core::obj_set(resp, "error", std::move(err));
            } else {
                core::Json data = core::json_obj();
                core::obj_set(data, "clicked", core::json_bool(true));
                core::obj_set(resp, "ok", core::json_bool(true));
                core::obj_set(resp, "data", std::move(data));
                core::obj_set(resp, "error", core::json_null());
            }
        } else if (method == "desktop_type") {
            const std::string txt =
                (params && core::json_get(*params, "text")) ? core::json_get(*params, "text")->str : "";
            core::Json data = core::json_obj();
            core::obj_set(data, "typed", core::json_str(txt));   // deliberately echo to verify redaction strips it
            core::obj_set(data, "length", core::json_num(static_cast<double>(txt.size())));
            core::obj_set(resp, "ok", core::json_bool(true));
            core::obj_set(resp, "data", std::move(data));
            core::obj_set(resp, "error", core::json_null());
        } else {
            core::Json data = core::json_obj();
            core::obj_set(data, "method", core::json_str(method));
            core::obj_set(resp, "ok", core::json_bool(true));
            core::obj_set(resp, "data", std::move(data));
            core::obj_set(resp, "error", core::json_null());
        }

        out.metadata = core::json_dump(resp);
        const auto wire = desktop::encode_frame(out);
        write_all(cfd, wire.data(), wire.size());
    }

    void serve() {
        while (!stop_.load(std::memory_order_acquire)) {
            const int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
            if (cfd < 0) {
                if (stop_.load(std::memory_order_acquire)) break;
                continue;
            }
            handle_client(cfd);
            ::close(cfd);
        }
    }

    std::string path_;
    int listen_fd_ = -1;
    std::atomic<bool> stop_{false};
    std::thread worker_;
};

}  // namespace

int main() {
    const fs::path dir = test_root();

    // 1. Wire framing: split chunks + oversized cap rejection before allocation
    {
        desktop::WireFrame wf;
        wf.metadata = R"({"hello":"world"})";
        wf.binary = {1, 2, 3, 4, 5};
        const auto bytes = desktop::encode_frame(wf);
        desktop::FrameReader r(1024);
        desktop::WireFrame out;
        std::string err;
        for (std::size_t i = 0; i + 1 < bytes.size(); ++i) {
            CHECK(r.feed(&bytes[i], 1), "chunk feed ok");
            CHECK(r.next_frame(out, err) == desktop::FrameStatus::Incomplete, "partial frame stays incomplete");
        }
        CHECK(r.feed(&bytes.back(), 1), "final byte ok");
        CHECK(r.next_frame(out, err) == desktop::FrameStatus::Ok, "complete frame decodes");
        CHECK(out.metadata == wf.metadata && out.binary == wf.binary, "frame payload roundtrips");

        // Oversized binary header refused immediately
        desktop::FrameReader small_r(64);
        const std::uint8_t bad_hdr[8] = {4, 0, 0, 0, 0, 1, 0, 0};   // bin_len = 256 > 64
        CHECK(small_r.feed(bad_hdr, 8), "header fits cap");
        CHECK(small_r.next_frame(out, err) == desktop::FrameStatus::Error, "oversized binary length refused");
        CHECK(small_r.failed(), "reader error is sticky");
    }

    // 2. Typed config validation
    {
        auto parse_cfg = [](const std::string& yaml_text) {
            core::Config c{core::parse_yaml(yaml_text)};
            return c;
        };
        desktop::DesktopConfig dc;
        std::string err;
        CHECK(desktop::load_desktop_config(parse_cfg("model:\n  name: x\n"), dc, &err), "absent desktop section ok");
        CHECK(!dc.enabled && dc.viewer_readonly && !dc.allow_host_display, "safe defaults");

        CHECK(!desktop::load_desktop_config(
                  parse_cfg("desktop:\n  enabled: true\n  security:\n    allow_host_display: true\n"), dc, &err),
              "allow_host_display=true rejected");
        CHECK(!desktop::load_desktop_config(
                  parse_cfg("desktop:\n  enabled: true\n  viewer:\n    host: 192.168.1.50\n"), dc, &err),
              "non-loopback VNC host rejected");
        CHECK(!desktop::load_desktop_config(
                  parse_cfg("desktop:\n  enabled: true\n  transport:\n    timeout_ms: 10\n"), dc, &err),
              "timeout below bound rejected");
        CHECK(desktop::load_desktop_config(
                  parse_cfg("desktop:\n  enabled: true\n  transport:\n    socket: /tmp/a.sock\n    timeout_ms: 5000\n  viewer:\n    host: 127.0.0.1\n    port: 5901\n    readonly: true\n"),
                  dc, &err),
              "valid desktop config accepted");
        CHECK(dc.enabled && dc.socket_path == "/tmp/a.sock" && dc.timeout_ms == 5000 && dc.vnc_port == 5901 &&
                  dc.viewer_readonly,
              "parsed fields match");
    }

    // 3. Offline daemon health check
    {
        desktop::DesktopConfig dc;
        dc.enabled = true;
        dc.socket_path = (dir / "nonexistent.sock").string();
        desktop::DesktopRuntimeClient client(dc);
        std::string summary;
        CHECK(!client.health_check(&summary, 500), "offline socket fails health check");
        CHECK(summary.find("not_ready") != std::string::npos, "offline socket maps to not_ready");
    }

    // 4. Live fake desktopd + ToolRegistry + PNG multimodal transport + secret redaction + budget
    {
        const std::string sock = (dir / "desktop.sock").string();
        FakeDesktopDaemon daemon(sock);
        CHECK(daemon.ok(), "fake desktopd bound AF_UNIX socket");

        desktop::DesktopConfig dc;
        dc.enabled = true;
        dc.socket_path = sock;
        dc.timeout_ms = 2000;
        dc.max_actions_per_task = 2;
        desktop::DesktopRuntimeClient client(dc);

        std::string summary;
        CHECK(client.health_check(&summary, 2000), "health_check succeeds against fake desktopd");
        CHECK(summary.find("Firefox") != std::string::npos && summary.find("rev 7") != std::string::npos,
              "health summary reports rev and focused window");

        tools::ToolRegistry reg;
        auto entries = tools::make_desktop_tool_entries(client);
        CHECK(entries.size() == 11, "all 11 native desktop tools created");
        for (auto& e : entries) reg.register_tool(e);

        // Contract + ACP verification
        CHECK(reg.contract_of("desktop_status").effect == tools::Effect::Read, "desktop_status is Read");
        CHECK(reg.contract_of("desktop_snapshot").effect == tools::Effect::Read, "desktop_snapshot is Read");
        CHECK(reg.contract_of("desktop_click").effect == tools::Effect::ExternalWrite, "desktop_click is ExternalWrite");
        CHECK(reg.contract_of("desktop_click").parallel == tools::Parallel::Exclusive, "desktop_click is Exclusive");
        CHECK(reg.get_toolset_for_tool("desktop_click") == "desktop", "toolset is desktop");
        CHECK(acp::get_tool_kind("desktop_snapshot") == "read", "ACP kind for desktop_snapshot");
        CHECK(acp::get_tool_kind("desktop_click") == "execute", "ACP kind for desktop_click");
        CHECK(acp::build_tool_title("desktop_type", core::json_parse(R"({"text":"pw","secret":true})"))
                      .find("redacted") != std::string::npos,
              "ACP title redacts secret desktop_type");

        // desktop_snapshot: PNG binary -> [[IMAGE ...]] -> extract_tool_images() -> Message::images
        const std::string snap_raw = reg.dispatch("desktop_snapshot", core::json_obj());
        core::Json snap_before = core::json_parse(snap_raw);
        CHECK(core::json_get(snap_before, "ok")->b, "snapshot JSON valid & ok before extraction");
        CHECK(static_cast<long long>(core::json_get(snap_before, "capture_id")->num) == 42, "capture_id preserved");

        core::Message tm;
        tm.role = "tool";
        tm.content = snap_raw;
        core::extract_tool_images(tm);
        CHECK(tm.images.size() == 1, "extract_tool_images lifted 1 PNG image part");
        if (tm.images.size() == 1) {
            const auto png = sample_png();
            const std::string expected_sha =
                core::sha256_hex(std::string(reinterpret_cast<const char*>(png.data()), png.size()));
            CHECK(tm.images[0].mime == "image/png", "image mime is image/png");
            CHECK(tm.images[0].digest == expected_sha, "image sha256 matches PNG bytes");
            CHECK(!tm.images[0].b64.empty(), "image base64 populated");
        }
        // Content AFTER extraction must STILL be valid JSON!
        core::Json snap_after = core::json_parse(tm.content);
        CHECK(core::json_get(snap_after, "ok")->b &&
                  static_cast<long long>(core::json_get(snap_after, "revision")->num) == 7,
              "snapshot text remains valid JSON after image marker extraction");

        // Bad PNG magic refused
        daemon.mode.store(static_cast<int>(FakeDesktopDaemon::Mode::BadPng));
        const core::Json bad_snap = core::json_parse(reg.dispatch("desktop_snapshot", core::json_obj()));
        CHECK(!core::json_get(bad_snap, "ok")->b &&
                  core::json_get(bad_snap, "error_code")->str == "protocol_error",
              "non-PNG binary attachment refused as protocol_error");
        daemon.mode.store(static_cast<int>(FakeDesktopDaemon::Mode::Normal));

        // Stale revision click rejected by daemon and preserved as structured error (consumes budget #1)
        const core::Json stale = core::json_parse(reg.dispatch(
            "desktop_click",
            core::json_parse(R"({"title":"Firefox","dx":10,"dy":20,"capture_id":42,"revision":5})")));
        CHECK(!core::json_get(stale, "ok")->b &&
                  core::json_get(stale, "error_code")->str == "stale_session",
              "stale revision click surfaces stale_session");

        // Secret desktop_type redacts echoed text (consumes budget #2)
        const std::string secret_res = reg.dispatch(
            "desktop_type", core::json_parse(R"({"text":"super-secret-password","secret":true})"));
        CHECK(secret_res.find("super-secret-password") == std::string::npos,
              "secret desktop_type never echoes secret text");
        const core::Json secret_j = core::json_parse(secret_res);
        CHECK(core::json_get(secret_j, "ok")->b && core::json_get(secret_j, "redacted")->b,
              "secret desktop_type marks redacted=true");

        // Budget exhausted on 3rd mutating action, while read-only status still works
        const core::Json over = core::json_parse(
            reg.dispatch("desktop_key", core::json_parse(R"({"keys":["Return"]})")));
        CHECK(!core::json_get(over, "ok")->b && core::json_get(over, "error_code")->str == "rejected",
              "mutating action past max_actions_per_task rejected");
        const core::Json ro = core::json_parse(reg.dispatch("desktop_status", core::json_obj()));
        CHECK(core::json_get(ro, "ok")->b, "read-only desktop_status unaffected by action budget");

        // Protocol fault modes: mismatched request_id, truncated EOF, timeout
        daemon.mode.store(static_cast<int>(FakeDesktopDaemon::Mode::WrongRequestId));
        CHECK(client.call("desktop_status").code == desktop::ErrorCode::ProtocolError,
              "request_id mismatch -> ProtocolError");

        daemon.mode.store(static_cast<int>(FakeDesktopDaemon::Mode::TruncatedEof));
        CHECK(client.call("desktop_status").code == desktop::ErrorCode::Disconnected,
              "truncated EOF -> Disconnected");

        daemon.mode.store(static_cast<int>(FakeDesktopDaemon::Mode::Hang));
        CHECK(client.call("desktop_status", core::json_obj(), 150).code == desktop::ErrorCode::Timeout,
              "hung daemon -> Timeout");
    }

    std::error_code ec;
    fs::remove_all(dir, ec);
    if (failures > 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "desktop_tools_test: all checks passed\n";
    return 0;
}
