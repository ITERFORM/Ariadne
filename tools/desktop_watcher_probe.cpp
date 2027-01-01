// tools/desktop_watcher_probe.cpp — live end-to-end check of DesktopFrameWatcher against a
// running desktopd. Not part of the shipped binaries; a build/ smoke tool. Compile with the
// desktop sources + client. Usage: desktop_watcher_probe [socket_path]
#include "dd/desktop/client.hpp"
#include "dd/desktop/frame_watcher.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

int main(int argc, char** argv) {
    dd::desktop::DesktopConfig cfg;
    cfg.enabled = true;
    if (argc > 1) cfg.socket_path = argv[1];
    else cfg.socket_path = dd::desktop::default_socket_path();

    std::printf("socket: %s\n", cfg.socket_path.c_str());

    // 1. Direct client: does desktop_status answer?
    {
        dd::desktop::DesktopRuntimeClient client(cfg);
        const auto r = client.call("desktop_status", dd::core::json_obj(), 2500);
        std::printf("desktop_status ok=%d code=%d revision=%llu\n", (int)r.ok, (int)r.code,
                    (unsigned long long)r.revision);
        if (!r.ok) {
            std::printf("  error: %s\n", r.error.c_str());
            return 1;
        }
    }

    // 2. Watcher: start it, wait for a frame, read it back.
    {
        dd::desktop::DesktopFrameWatcher watcher(cfg);
        if (!watcher.start()) {
            std::printf("watcher.start() failed\n");
            return 1;
        }
        // Give the poller a moment to capture (interval is 500ms; allow up to 5s).
        bool got = false;
        for (int i = 0; i < 50 && !got; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            got = watcher.has_frame();
        }
        std::printf("watcher.has_frame=%d captured=%llu\n", (int)got,
                    (unsigned long long)watcher.captured_count());
        if (got) {
            const auto read = watcher.latest();
            if (read) {
                const auto& f = *read;
                std::printf("  frame: %dx%d rev=%llu capture_id=%lld apps=%d png=%zu sha=%s\n", f.screen_width,
                            f.screen_height, (unsigned long long)f.revision, (long long)f.capture_id, f.app_count,
                            f.png.size(), f.sha256_hex.empty() ? "(none)" : f.sha256_hex.substr(0, 16).c_str());
                if (!f.window_lines.empty()) std::printf("  windows:\n%s", f.window_lines.c_str());
            }
        }
        watcher.stop();
        std::printf("watcher stopped cleanly\n");
    }

    std::printf("PROBE OK\n");
    return 0;
}