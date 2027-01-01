#pragma once
// dd/tools/desktop_tools.hpp — shared ToolEntry factory for Ariadne's isolated
// Podman desktop (`desktopd`). Used identically by both `src/dd_tui.cpp` and
// `src/dd_agent_main.cpp` so schemas, contracts, image-marker lifting, and
// secret redaction never drift between binaries.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "dd/core/config.hpp"
#include "dd/core/message.hpp"
#include "dd/desktop/client.hpp"
#include "dd/desktop/frame_watcher.hpp"
#include "dd/tools/tool.hpp"

namespace dd {
namespace tools {

// Stateful, worker-thread-owned live perception bridge between `desktopd` and
// Ariadne's turn loop (zero mutexes).
// - On every turn start, `perceive_turn()` queries `desktop.sock` so the agent
//   ALWAYS knows what windows are open, what is focused, the exact screen size,
//   and a valid (capture_id, revision) — plus attaches the live PNG frame when
//   an application window is open and the frame changed since the last frame
//   already on the tape.
// - After every mutating desktop action, `record_frame()` records the attached
//   post-action frame hash so the next turn never pays duplicate vision tokens.
struct DesktopPerceiver {
    std::string last_state_sig;
    std::string last_image_sha256;
    std::uint64_t last_revision = 0;
    std::int64_t last_capture_id = 0;
    bool observed_once = false;

    // The warm-frame poller. When non-null, perceive_turn() reads the freshest frame from
    // this watcher instead of paying a desktop_snapshot round-trip on the turn boundary.
    // Owned by DesktopBoot; the perceiver borrows it. Null when the watcher is not running.
    desktop::DesktopFrameWatcher* watcher = nullptr;

    void record_frame(const std::string& sha256, std::uint64_t rev, std::int64_t capture_id);
    void perceive_turn(desktop::DesktopRuntimeClient& client, core::Message& um, bool server_has_vision);
};

// Build all 17 native desktop ToolEntries bound to `client` (toolset "desktop",
// typed ToolContract for the Execution Fabric, PNG binary -> [[IMAGE ...]]
// multimodal transport, 1-round-trip auto-observation on mutating GUI actions,
// and secret redaction on desktop_type).
// Caller keeps `client` (and optional `perceiver`) alive for the lifetime of
// the ToolRegistry.
std::vector<ToolEntry> make_desktop_tool_entries(desktop::DesktopRuntimeClient& client,
                                                 DesktopPerceiver* perceiver = nullptr);

// Shared startup helper used by both `ariadne` (TUI) and `ariadne-agent`:
// validates `desktop.*` config, constructs the client, probes daemon readiness
// when enabled, and populates `tools` only when the daemon answers.
struct DesktopBoot {
    bool config_ok = true;
    bool ready = false;
    std::string error;
    std::string summary;
    desktop::DesktopConfig cfg;
    std::unique_ptr<desktop::DesktopRuntimeClient> client;
    std::shared_ptr<DesktopPerceiver> perceiver;
    std::unique_ptr<desktop::DesktopFrameWatcher> watcher;
    std::vector<ToolEntry> tools;
};

DesktopBoot init_desktop_tools(const core::Config& cfg, int health_timeout_ms = 1500);

// Boot desktop integration and register its tools when live (used by TUI).
DesktopBoot boot_and_register_desktop(const core::Config& cfg,
                                      const std::function<void(ToolEntry&)>& add_fn,
                                      std::vector<std::string>& sources,
                                      std::vector<std::string>& boot_errors,
                                      const std::function<void(const std::string&)>& progress,
                                      int health_timeout_ms = 1500);

// Redact secret payload when logging desktop_type args at logbook Level::Full.
std::string safe_tool_log_args(const std::string& tool_name, const core::Json& args);

}  // namespace tools
}  // namespace dd
