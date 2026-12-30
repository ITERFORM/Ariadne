#pragma once
// dd/desktop/client.hpp — host-side native Unix-domain socket client for
// Ariadne's isolated Podman desktop runtime (`desktopd` in ariadne-desktop).
//
// Zero X11/Wayland host dependencies, zero shell wrappers, zero userspace
// mutexes. Each call() opens a fresh non-blocking AF_UNIX connection matching
// desktopd's one-shot request contract, sends one framed JSON envelope, reads
// one bounded response frame (metadata JSON + optional PNG binary payload),
// and closes the descriptor via RAII.
//
// Wire framing (uint32 little-endian, matching ariadne-desktop/protocol.hpp):
//   uint32 meta_len | uint32 bin_len | meta JSON | binary payload

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "dd/core/config.hpp"
#include "dd/core/json.hpp"

namespace dd {
namespace desktop {

inline constexpr int kProtocolVersion = 1;
inline constexpr std::size_t kMaxMetadataBytes = 1u << 20;   // 1 MiB control JSON
inline constexpr std::size_t kDefaultMaxBinaryBytes = 8u << 20;  // 8 MiB PNG cap
inline constexpr std::size_t kHardMaxBinaryBytes = 16u << 20;    // 16 MiB ceiling

// Typed wire error codes matching desktopd's ErrorCode vocabulary.
enum class ErrorCode {
    Ok,
    Unavailable,
    NotReady,
    ProtocolError,
    InvalidRequest,
    NotFound,
    StaleSession,
    Disconnected,
    Rejected,
    Timeout,
    VerificationFailed,
    Requested,
    Restarted,
    Shutdown,
    Busy,
    CommandFailed,
};

const char* error_code_name(ErrorCode code) noexcept;
bool parse_error_code(const std::string& s, ErrorCode& out) noexcept;

// Wire framing primitives (exposed for protocol unit tests).
struct WireFrame {
    std::string metadata;
    std::vector<std::uint8_t> binary;
};

std::vector<std::uint8_t> encode_frame(const WireFrame& frame);

enum class FrameStatus { Incomplete, Ok, Error };

class FrameReader {
public:
    explicit FrameReader(std::size_t max_binary_bytes = kDefaultMaxBinaryBytes);

    bool feed(const std::uint8_t* data, std::size_t n);
    FrameStatus next_frame(WireFrame& out, std::string& err);
    bool failed() const noexcept { return failed_; }
    std::size_t buffered() const noexcept { return buf_.size(); }

private:
    std::size_t max_binary_bytes_ = kDefaultMaxBinaryBytes;
    std::vector<std::uint8_t> buf_;
    bool failed_ = false;
};

// Typed, validated host-side desktop configuration (parsed from `desktop.*`).
struct DesktopConfig {
    bool enabled = false;
    std::string socket_path;                 // default: $DESKTOPD_SOCKET or ~/.local/share/ariadne-desktop/run/desktop.sock
    int timeout_ms = 10000;                  // bounded [500, 120000]
    std::size_t max_binary_bytes = kDefaultMaxBinaryBytes;  // bounded [65536, 16 MiB]
    int max_actions_per_task = 120;          // bounded [1, 10000]
    bool allow_host_display = false;         // MUST stay false (fail-closed if set true)
    bool require_fresh_observation = true;
    bool approval_required_for_secret = true;

    // Read-only viewer window ("zoo window" — operator watches behind glass).
    std::string viewer_cmd = "vncviewer";
    std::string vnc_host = "127.0.0.1";
    int vnc_port = 5900;
    bool viewer_readonly = true;
};

// Default host bind socket path for the rootless Podman desktop runtime.
std::string default_socket_path();

// Load and validate `desktop.*` from Ariadne config. Returns false and fills
// `err` when an explicit security invariant or numeric bound is violated.
bool load_desktop_config(const core::Config& cfg, DesktopConfig& out, std::string* err = nullptr);

struct CallResult {
    bool ok = false;
    ErrorCode code = ErrorCode::Unavailable;
    std::uint64_t revision = 0;
    core::Json data = core::json_obj();
    std::vector<std::uint8_t> binary;
    std::string error;
};

// Thread-safe (lock-free, per-call RAII socket) client to desktopd.
class DesktopRuntimeClient {
public:
    explicit DesktopRuntimeClient(DesktopConfig cfg = {});

    const DesktopConfig& config() const noexcept { return cfg_; }
    const std::string& socket_path() const noexcept { return cfg_.socket_path; }

    // One-shot framed request/response roundtrip over AF_UNIX.
    // `params` must be a JSON object (empty object when omitted).
    // `timeout_ms <= 0` uses cfg_.timeout_ms.
    CallResult call(const std::string& method,
                    const core::Json& params = core::json_obj(),
                    int timeout_ms = 0);

    // Lightweight readiness check (connect + desktop_status within timeout).
    bool health_check(std::string* summary_out = nullptr, int timeout_ms = 2000);

    // Action budget counter (for mutating actions in a task/session).
    std::uint64_t action_count() const noexcept {
        return actions_.load(std::memory_order_relaxed);
    }
    void reset_action_count() noexcept { actions_.store(0, std::memory_order_relaxed); }
    bool consume_action_budget(std::string* err = nullptr);

    // Launch the host-side VNC viewer window (read-only `-ViewOnly` by default)
    // detached from the terminal so the operator watches Ariadne's isolated
    // desktop beside the TUI without sharing the host X11 server with the pod.
    // Returns child PID on success, or -1 and sets `err`.
    long launch_viewer(std::string* err = nullptr) const;

private:
    DesktopConfig cfg_;
    std::atomic<std::uint64_t> req_seq_{1};
    std::atomic<std::uint64_t> actions_{0};
};

}  // namespace desktop
}  // namespace dd
