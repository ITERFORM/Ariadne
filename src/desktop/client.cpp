// src/desktop/client.cpp — host-side UDS protocol & runtime client for desktopd.
#include "dd/desktop/client.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace dd {
namespace desktop {

namespace {

constexpr std::size_t kReadChunk = 65536;

void put_u32_le(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

std::uint32_t get_u32_le(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

long long now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string expand_tilde(const std::string& p) {
    if (p.empty() || p[0] != '~') return p;
    if (p.size() > 1 && p[1] != '/') return p;
    const char* h = std::getenv("HOME");
    if (!h || !*h) return p;
    return std::string(h) + p.substr(1);
}

bool is_loopback_host(const std::string& host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

struct ScopedFd {
    int fd = -1;
    ~ScopedFd() {
        if (fd >= 0) {
            ::shutdown(fd, SHUT_RDWR);
            ::close(fd);
        }
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    explicit ScopedFd(int f = -1) : fd(f) {}
};

bool write_all(int fd, const std::uint8_t* data, std::size_t n, long long deadline) {
    std::size_t off = 0;
    while (off < n) {
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        long long remaining = deadline - now_ms();
        if (remaining < 0) remaining = 0;
        const int pr = ::poll(&pfd, 1, static_cast<int>(remaining));
        if (pr == 0) return false;
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        const ssize_t w = ::send(fd, data + off, n - off, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        if (w == 0) return false;
        off += static_cast<std::size_t>(w);
    }
    return true;
}

std::uint32_t random_u32() noexcept {
    std::uint32_t v = 0;
    if (::getrandom(&v, sizeof(v), 0) == static_cast<ssize_t>(sizeof(v))) return v;
    return static_cast<std::uint32_t>(now_ms() ^ static_cast<long long>(::getpid()));
}

int connect_uds(const std::string& path, long long deadline, ErrorCode& err_code, std::string& err_msg) {
    if (path.empty() || path.size() >= sizeof(sockaddr_un{}.sun_path)) {
        err_code = ErrorCode::Unavailable;
        err_msg = "desktop socket path is empty or too long";
        return -1;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        err_code = ErrorCode::Unavailable;
        err_msg = std::string("socket: ") + std::strerror(errno);
        return -1;
    }
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    const int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    if (rc == 0) return fd;
    if (errno != EINPROGRESS) {
        const int e = errno;
        ::close(fd);
        err_code = (e == ENOENT || e == ECONNREFUSED) ? ErrorCode::NotReady : ErrorCode::Unavailable;
        err_msg = std::string("connect '") + path + "': " + std::strerror(e);
        return -1;
    }
    for (;;) {
        long long remaining = deadline - now_ms();
        if (remaining <= 0) {
            ::close(fd);
            err_code = ErrorCode::Timeout;
            err_msg = "connect timeout";
            return -1;
        }
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        const int pr = ::poll(&pfd, 1, static_cast<int>(remaining));
        if (pr == 0) {
            ::close(fd);
            err_code = ErrorCode::Timeout;
            err_msg = "connect timeout";
            return -1;
        }
        if (pr < 0) {
            if (errno == EINTR) continue;
            const int e = errno;
            ::close(fd);
            err_code = ErrorCode::Unavailable;
            err_msg = std::string("connect poll: ") + std::strerror(e);
            return -1;
        }
        int soerr = 0;
        socklen_t len = sizeof(soerr);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len) != 0) soerr = errno;
        if (soerr != 0) {
            ::close(fd);
            err_code = (soerr == ENOENT || soerr == ECONNREFUSED) ? ErrorCode::NotReady : ErrorCode::Unavailable;
            err_msg = std::string("connect '") + path + "': " + std::strerror(soerr);
            return -1;
        }
        return fd;
    }
}

CallResult parse_response_envelope(const std::string& metadata, const std::string& expected_req_id) {
    CallResult out;
    core::Json root;
    try {
        root = core::json_parse(metadata);
    } catch (const std::exception& ex) {
        out.code = ErrorCode::ProtocolError;
        out.error = std::string("response metadata is not JSON: ") + ex.what();
        return out;
    }
    if (root.type != core::Json::Obj) {
        out.code = ErrorCode::ProtocolError;
        out.error = "response metadata must be a JSON object";
        return out;
    }
    const core::Json* pv = core::json_get(root, "protocol_version");
    if (!pv || pv->type != core::Json::Num || static_cast<int>(pv->num) != kProtocolVersion) {
        out.code = ErrorCode::ProtocolError;
        out.error = "unsupported protocol_version";
        return out;
    }
    const core::Json* rid = core::json_get(root, "request_id");
    if (!rid || rid->type != core::Json::Str || rid->str != expected_req_id) {
        out.code = ErrorCode::ProtocolError;
        out.error = "request_id mismatch or missing";
        return out;
    }
    const core::Json* ok = core::json_get(root, "ok");
    if (!ok || ok->type != core::Json::Bool) {
        out.code = ErrorCode::ProtocolError;
        out.error = "response missing boolean ok field";
        return out;
    }
    if (const core::Json* rev = core::json_get(root, "revision");
        rev && rev->type == core::Json::Num && rev->num >= 0.0) {
        out.revision = static_cast<std::uint64_t>(rev->num);
    }
    if (ok->b) {
        const core::Json* data = core::json_get(root, "data");
        if (!data || data->type != core::Json::Obj) {
            out.code = ErrorCode::ProtocolError;
            out.error = "ok response missing object data field";
            return out;
        }
        out.ok = true;
        out.code = ErrorCode::Ok;
        out.data = core::json_deep_copy(*data);
        return out;
    }
    const core::Json* err = core::json_get(root, "error");
    if (!err || err->type != core::Json::Obj) {
        out.code = ErrorCode::ProtocolError;
        out.error = "failed response missing error object";
        return out;
    }
    const core::Json* code = core::json_get(*err, "code");
    if (!code || code->type != core::Json::Str) {
        out.code = ErrorCode::ProtocolError;
        out.error = "error object missing string code";
        return out;
    }
    ErrorCode parsed = ErrorCode::ProtocolError;
    if (!parse_error_code(code->str, parsed)) {
        out.code = ErrorCode::ProtocolError;
        out.error = "unknown wire error code: " + code->str;
        return out;
    }
    out.code = parsed;
    if (const core::Json* msg = core::json_get(*err, "message"); msg && msg->type == core::Json::Str)
        out.error = msg->str;
    else
        out.error = code->str;
    return out;
}

}  // namespace

const char* error_code_name(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "ok";
        case ErrorCode::Unavailable: return "unavailable";
        case ErrorCode::NotReady: return "not_ready";
        case ErrorCode::ProtocolError: return "protocol_error";
        case ErrorCode::InvalidRequest: return "invalid_request";
        case ErrorCode::NotFound: return "not_found";
        case ErrorCode::StaleSession: return "stale_session";
        case ErrorCode::Disconnected: return "disconnected";
        case ErrorCode::Rejected: return "rejected";
        case ErrorCode::Timeout: return "timeout";
        case ErrorCode::VerificationFailed: return "verification_failed";
        case ErrorCode::Requested: return "requested";
        case ErrorCode::Restarted: return "restarted";
        case ErrorCode::Shutdown: return "shutdown";
        case ErrorCode::Busy: return "busy";
        case ErrorCode::CommandFailed: return "command_failed";
    }
    return "unavailable";
}

bool parse_error_code(const std::string& s, ErrorCode& out) noexcept {
    if (s == "unavailable") { out = ErrorCode::Unavailable; return true; }
    if (s == "not_ready") { out = ErrorCode::NotReady; return true; }
    if (s == "protocol_error") { out = ErrorCode::ProtocolError; return true; }
    if (s == "invalid_request") { out = ErrorCode::InvalidRequest; return true; }
    if (s == "not_found") { out = ErrorCode::NotFound; return true; }
    if (s == "stale_session") { out = ErrorCode::StaleSession; return true; }
    if (s == "disconnected") { out = ErrorCode::Disconnected; return true; }
    if (s == "rejected") { out = ErrorCode::Rejected; return true; }
    if (s == "timeout") { out = ErrorCode::Timeout; return true; }
    if (s == "verification_failed") { out = ErrorCode::VerificationFailed; return true; }
    if (s == "requested") { out = ErrorCode::Requested; return true; }
    if (s == "restarted") { out = ErrorCode::Restarted; return true; }
    if (s == "shutdown") { out = ErrorCode::Shutdown; return true; }
    if (s == "busy") { out = ErrorCode::Busy; return true; }
    if (s == "command_failed") { out = ErrorCode::CommandFailed; return true; }
    return false;
}

std::vector<std::uint8_t> encode_frame(const WireFrame& frame) {
    std::vector<std::uint8_t> out;
    out.reserve(8 + frame.metadata.size() + frame.binary.size());
    put_u32_le(out, static_cast<std::uint32_t>(frame.metadata.size()));
    put_u32_le(out, static_cast<std::uint32_t>(frame.binary.size()));
    out.insert(out.end(), frame.metadata.begin(), frame.metadata.end());
    out.insert(out.end(), frame.binary.begin(), frame.binary.end());
    return out;
}

FrameReader::FrameReader(std::size_t max_binary_bytes)
    : max_binary_bytes_(max_binary_bytes == 0 ? kDefaultMaxBinaryBytes
                                              : std::min(max_binary_bytes, kHardMaxBinaryBytes)) {}

bool FrameReader::feed(const std::uint8_t* data, std::size_t n) {
    if (failed_) return false;
    const std::size_t cap = 8 + kMaxMetadataBytes + max_binary_bytes_;
    if (n > cap || buf_.size() > cap - n) {
        failed_ = true;
        return false;
    }
    buf_.insert(buf_.end(), data, data + n);
    return true;
}

FrameStatus FrameReader::next_frame(WireFrame& out, std::string& err) {
    if (failed_) {
        err = "frame reader in error state";
        return FrameStatus::Error;
    }
    if (buf_.size() < 8) return FrameStatus::Incomplete;
    const std::uint32_t meta_len = get_u32_le(buf_.data());
    const std::uint32_t bin_len = get_u32_le(buf_.data() + 4);
    if (meta_len > kMaxMetadataBytes) {
        failed_ = true;
        err = "metadata_length exceeds 1 MiB cap";
        return FrameStatus::Error;
    }
    if (bin_len > max_binary_bytes_) {
        failed_ = true;
        err = "binary_length exceeds capture cap";
        return FrameStatus::Error;
    }
    const std::size_t total = 8 + static_cast<std::size_t>(meta_len) + static_cast<std::size_t>(bin_len);
    if (buf_.size() < total) return FrameStatus::Incomplete;
    out.metadata.assign(reinterpret_cast<const char*>(buf_.data() + 8), meta_len);
    out.binary.assign(buf_.begin() + 8 + static_cast<std::ptrdiff_t>(meta_len),
                      buf_.begin() + static_cast<std::ptrdiff_t>(total));
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(total));
    return FrameStatus::Ok;
}

std::string default_socket_path() {
    if (const char* env = std::getenv("DESKTOPD_SOCKET"); env && *env)
        return expand_tilde(env);
    return expand_tilde("~/.local/share/ariadne-desktop/run/desktop.sock");
}

bool load_desktop_config(const core::Config& cfg, DesktopConfig& out, std::string* err) {
    out = DesktopConfig{};
    out.socket_path = default_socket_path();

    if (!cfg.has("desktop")) return true;

    out.enabled = cfg.get_bool("desktop.enabled");
    if (std::string sock = cfg.get_string("desktop.transport.socket"); !sock.empty())
        out.socket_path = expand_tilde(sock);
    else if (std::string sock2 = cfg.get_string("desktop.socket"); !sock2.empty())
        out.socket_path = expand_tilde(sock2);

    if (cfg.has("desktop.transport.timeout_ms")) {
        const long long v = cfg.get_int("desktop.transport.timeout_ms");
        if (v < 500 || v > 120000) {
            if (err) *err = "desktop.transport.timeout_ms must be in [500, 120000]";
            return false;
        }
        out.timeout_ms = static_cast<int>(v);
    }
    if (cfg.has("desktop.capture.max_bytes")) {
        const long long v = cfg.get_int("desktop.capture.max_bytes");
        if (v < 65536 || v > static_cast<long long>(kHardMaxBinaryBytes)) {
            if (err) *err = "desktop.capture.max_bytes must be in [65536, 16777216]";
            return false;
        }
        out.max_binary_bytes = static_cast<std::size_t>(v);
    }
    if (cfg.has("desktop.limits.max_actions_per_task")) {
        const long long v = cfg.get_int("desktop.limits.max_actions_per_task");
        if (v < 1 || v > 10000) {
            if (err) *err = "desktop.limits.max_actions_per_task must be in [1, 10000]";
            return false;
        }
        out.max_actions_per_task = static_cast<int>(v);
    }
    if (cfg.has("desktop.security.allow_host_display") && cfg.get_bool("desktop.security.allow_host_display")) {
        if (err) *err = "desktop.security.allow_host_display=true is forbidden (isolated desktop invariant)";
        return false;
    }
    if (cfg.has("desktop.security.require_fresh_observation"))
        out.require_fresh_observation = cfg.get_bool("desktop.security.require_fresh_observation");

    if (std::string vcmd = cfg.get_string("desktop.viewer.cmd"); !vcmd.empty())
        out.viewer_cmd = vcmd;
    if (std::string vhost = cfg.get_string("desktop.viewer.host"); !vhost.empty()) {
        if (!is_loopback_host(vhost)) {
            if (err) *err = "desktop.viewer.host must be loopback (127.0.0.1, localhost, or ::1)";
            return false;
        }
        out.vnc_host = vhost;
    }
    if (cfg.has("desktop.viewer.port")) {
        const long long p = cfg.get_int("desktop.viewer.port");
        if (p < 1 || p > 65535) {
            if (err) *err = "desktop.viewer.port must be in [1, 65535]";
            return false;
        }
        out.vnc_port = static_cast<int>(p);
    }
    if (cfg.has("desktop.viewer.readonly"))
        out.viewer_readonly = cfg.get_bool("desktop.viewer.readonly");

    return true;
}

DesktopRuntimeClient::DesktopRuntimeClient(DesktopConfig cfg) : cfg_(std::move(cfg)) {
    if (cfg_.socket_path.empty()) cfg_.socket_path = default_socket_path();
    if (cfg_.timeout_ms < 500) cfg_.timeout_ms = 10000;
    if (cfg_.max_binary_bytes < 65536 || cfg_.max_binary_bytes > kHardMaxBinaryBytes)
        cfg_.max_binary_bytes = kDefaultMaxBinaryBytes;
}

CallResult DesktopRuntimeClient::call(const std::string& method,
                                      const core::Json& params,
                                      int timeout_ms) {
    CallResult out;
    if (method.empty()) {
        out.code = ErrorCode::InvalidRequest;
        out.error = "method must be non-empty";
        return out;
    }
    if (params.type != core::Json::Obj && params.type != core::Json::Null) {
        out.code = ErrorCode::InvalidRequest;
        out.error = "params must be a JSON object";
        return out;
    }

    const int eff_timeout = timeout_ms > 0 ? timeout_ms : cfg_.timeout_ms;
    const long long deadline = now_ms() + eff_timeout;

    ErrorCode conn_err = ErrorCode::Unavailable;
    std::string conn_msg;
    const int raw_fd = connect_uds(cfg_.socket_path, deadline, conn_err, conn_msg);
    if (raw_fd < 0) {
        out.code = conn_err;
        out.error = conn_msg;
        return out;
    }
    ScopedFd fd(raw_fd);

    char id_buf[48];
    const std::uint64_t seq = req_seq_.fetch_add(1, std::memory_order_relaxed);
    std::snprintf(id_buf, sizeof(id_buf), "dd%llu-%08x",
                  static_cast<unsigned long long>(seq), random_u32());
    const std::string req_id(id_buf);

    core::Json env = core::json_obj();
    core::obj_set(env, "protocol_version", core::json_num(static_cast<double>(kProtocolVersion)));
    core::obj_set(env, "request_id", core::json_str(req_id));
    core::obj_set(env, "method", core::json_str(method));
    core::obj_set(env, "params", params.type == core::Json::Obj ? params : core::json_obj());

    WireFrame wf;
    wf.metadata = core::json_dump(env);
    if (wf.metadata.size() > kMaxMetadataBytes) {
        out.code = ErrorCode::InvalidRequest;
        out.error = "request envelope exceeds 1 MiB cap";
        return out;
    }

    const std::vector<std::uint8_t> encoded = encode_frame(wf);
    if (!write_all(fd.fd, encoded.data(), encoded.size(), deadline)) {
        out.code = now_ms() >= deadline ? ErrorCode::Timeout : ErrorCode::Disconnected;
        out.error = out.code == ErrorCode::Timeout ? "send deadline expired"
                                                   : "send failed (connection lost)";
        return out;
    }

    FrameReader reader(cfg_.max_binary_bytes);
    std::vector<std::uint8_t> chunk(kReadChunk);
    for (;;) {
        WireFrame resp_frame;
        std::string ferr;
        const FrameStatus st = reader.next_frame(resp_frame, ferr);
        if (st == FrameStatus::Ok) {
            out = parse_response_envelope(resp_frame.metadata, req_id);
            if (out.ok && !resp_frame.binary.empty())
                out.binary = std::move(resp_frame.binary);
            return out;
        }
        if (st == FrameStatus::Error) {
            out.code = ErrorCode::ProtocolError;
            out.error = ferr.empty() ? "malformed response frame" : ferr;
            return out;
        }
        long long remaining = deadline - now_ms();
        if (remaining <= 0) {
            out.code = ErrorCode::Timeout;
            out.error = "response timeout";
            return out;
        }
        struct pollfd pfd {};
        pfd.fd = fd.fd;
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, static_cast<int>(remaining));
        if (pr == 0) {
            out.code = ErrorCode::Timeout;
            out.error = "response timeout";
            return out;
        }
        if (pr < 0) {
            if (errno == EINTR) continue;
            out.code = ErrorCode::Disconnected;
            out.error = std::string("poll: ") + std::strerror(errno);
            return out;
        }
        const ssize_t n = ::recv(fd.fd, chunk.data(), chunk.size(), 0);
        if (n > 0) {
            if (!reader.feed(chunk.data(), static_cast<std::size_t>(n))) {
                out.code = ErrorCode::ProtocolError;
                out.error = "response frame exceeds size limit";
                return out;
            }
            continue;
        }
        if (n == 0) {
            out.code = ErrorCode::Disconnected;
            out.error = "desktopd closed connection before sending a complete frame";
            return out;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
        out.code = ErrorCode::Disconnected;
        out.error = std::string("recv: ") + std::strerror(errno);
        return out;
    }
}

bool DesktopRuntimeClient::health_check(std::string* summary_out, int timeout_ms) {
    const CallResult r = call("desktop_status", core::json_obj(), timeout_ms > 0 ? timeout_ms : 2000);
    if (!r.ok) {
        if (summary_out) *summary_out = std::string(error_code_name(r.code)) + ": " + r.error;
        return false;
    }
    if (summary_out) {
        std::string s = "ready · rev " + std::to_string(r.revision);
        if (const core::Json* wc = core::json_get(r.data, "window_count"); wc && wc->type == core::Json::Num)
            s += " · " + std::to_string(static_cast<long long>(wc->num)) + " window(s)";
        if (const core::Json* foc = core::json_get(r.data, "focused_title");
            foc && foc->type == core::Json::Str && !foc->str.empty())
            s += " · focus \"" + foc->str + "\"";
        *summary_out = std::move(s);
    }
    return true;
}

bool DesktopRuntimeClient::consume_action_budget(std::string* err) {
    if (cfg_.max_actions_per_task <= 0) return true;
    const std::uint64_t next = actions_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (next > static_cast<std::uint64_t>(cfg_.max_actions_per_task)) {
        actions_.fetch_sub(1, std::memory_order_acq_rel);
        if (err) {
            *err = "desktop action budget exceeded (" + std::to_string(cfg_.max_actions_per_task) +
                   " actions per task)";
        }
        return false;
    }
    return true;
}

long DesktopRuntimeClient::launch_viewer(std::string* err) const {
    if (cfg_.viewer_cmd.empty()) {
        if (err) *err = "desktop.viewer.cmd is empty";
        return -1;
    }
    if (!is_loopback_host(cfg_.vnc_host)) {
        if (err) *err = "refusing non-loopback VNC viewer host";
        return -1;
    }
    const std::string target = cfg_.vnc_host + ":" + std::to_string(cfg_.vnc_port);
    const std::string title = cfg_.viewer_readonly ? "Ariadne's Desk (read-only)" : "Ariadne's Desk";

    int exec_pipe[2] = {-1, -1};
    if (::pipe2(exec_pipe, O_CLOEXEC) != 0) {
        if (err) *err = std::string("pipe2: ") + std::strerror(errno);
        return -1;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int e = errno;
        ::close(exec_pipe[0]);
        ::close(exec_pipe[1]);
        if (err) *err = std::string("fork: ") + std::strerror(e);
        return -1;
    }
    if (pid == 0) {
        ::close(exec_pipe[0]);
        ::setsid();
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        std::vector<char*> argv;
        std::string cmd = cfg_.viewer_cmd;
        std::string view_only = "-ViewOnly";
        std::string name_flag = "-Name";
        std::string name_val = title;
        std::string tgt = target;
        argv.push_back(cmd.data());
        if (cfg_.viewer_readonly) argv.push_back(view_only.data());
        argv.push_back(name_flag.data());
        argv.push_back(name_val.data());
        argv.push_back(tgt.data());
        argv.push_back(nullptr);
        ::execvp(cmd.c_str(), argv.data());
        const int e = errno;
        const ssize_t ignored = ::write(exec_pipe[1], &e, sizeof(e));
        (void)ignored;
        ::_exit(127);
    }

    ::close(exec_pipe[1]);
    int child_err = 0;
    const ssize_t r = ::read(exec_pipe[0], &child_err, sizeof(child_err));
    ::close(exec_pipe[0]);
    if (r == static_cast<ssize_t>(sizeof(child_err)) && child_err != 0) {
        if (err) {
            *err = "failed to launch viewer '" + cfg_.viewer_cmd + "': " + std::strerror(child_err);
        }
        return -1;
    }
    return static_cast<long>(pid);
}

}  // namespace desktop
}  // namespace dd
