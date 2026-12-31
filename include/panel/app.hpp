// Atlas Panel: 3D telemetry viewer for limbo.

#pragma once

#include "panel/telemetry_client.hpp"
#include "panel/renderer.hpp"
#include <memory>
#include <string>

namespace ariadne::panel {

class App {
public:
    App(const std::string& host, int port);
    ~App();
    
    // Run the main loop. Returns exit code.
    int run();

private:
    TelemetryClient client_;
    Renderer renderer_;
    TelemetrySnapshot telem_;
    
    // Poll telemetry at regular intervals.
    void poll_telemetry();
};

}  // namespace ariadne::panel