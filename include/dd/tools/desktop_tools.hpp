#pragma once
// dd/tools/desktop_tools.hpp — shared ToolEntry factory for Ariadne's isolated
// Podman desktop (`desktopd`). Used identically by both `src/dd_tui.cpp` and
// `src/dd_agent_main.cpp` so schemas, contracts, image-marker lifting, and
// secret redaction never drift between binaries.

#include <memory>
#include <string>
#include <vector>

#include "dd/core/config.hpp"
#include "dd/desktop/client.hpp"
#include "dd/tools/tool.hpp"

namespace dd {
namespace tools {

// Build all 11 native desktop ToolEntries bound to `client` (toolset "desktop",
// typed ToolContract for the Execution Fabric, PNG binary -> [[IMAGE ...]]
// multimodal transport on desktop_snapshot, secret redaction on desktop_type).
// Caller keeps `client` alive for the lifetime of the ToolRegistry.
std::vector<ToolEntry> make_desktop_tool_entries(desktop::DesktopRuntimeClient& client);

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
