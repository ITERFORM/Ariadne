// Atlas Panel: 3D telemetry viewer for limbo.

#include "panel/app.hpp"
#include <iostream>
#include <thread>
#include <chrono>

namespace ariadne::panel {

App::App(const std::string& host, int port)
    : client_(host, port) {}

App::~App() = default;

int App::run() {
    if (!renderer_.init(1280, 720, "Atlas Panel — Limbo Telemetry")) {
        std::cerr << "Failed to initialize renderer\n";
        return 1;
    }
    
    while (!renderer_.should_close()) {
        poll_telemetry();
        renderer_.render(telem_);
        renderer_.swap_and_poll();
        
        // Poll telemetry at ~10 Hz.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    
    return 0;
}

void App::poll_telemetry() {
    TelemetrySnapshot snapshot;
    if (client_.poll(snapshot)) {
        telem_ = snapshot;
    }
    // On failure, keep the last snapshot.
}

}  // namespace ariadne::panel

int main(int argc, char** argv) {
    std::string host = "127.0.0.1";
    int port = 8080;
    
    if (argc > 1) {
        // Parse host:port or just host.
        std::string arg = argv[1];
        size_t colon = arg.find(':');
        if (colon != std::string::npos) {
            host = arg.substr(0, colon);
            port = std::stoi(arg.substr(colon + 1));
        } else {
            host = arg;
        }
    }
    
    ariadne::panel::App app(host, port);
    return app.run();
}