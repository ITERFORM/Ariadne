// Telemetry client: polls limbo's /v1/telemetry endpoint.
// Lock-free by design: single-threaded polling, no synchronization needed.

#pragma once

#include <string>
#include <vector>
#include <chrono>
#include <cstdint>

namespace ariadne::panel {

struct TelemEvent {
    uint64_t seq = 0;
    std::string request_id;
    std::string event;  // queued | admitted | first_token | finished | failed | aborted
    std::string outcome;
};

struct RecentRequest {
    std::string id;
    double time = 0;
    double duration_s = 0;
    std::string finish;
    int prompt_tokens = 0;
    int output_tokens = 0;
    int reused = 0;
};

struct LiveSlot {
    int slot = -1;
    std::string request_id;
    std::string state;  // reading | generating
    int generated = 0;
};

struct TelemetrySnapshot {
    std::vector<RecentRequest> recent;
    std::vector<TelemEvent> events;
    std::vector<LiveSlot> slots;
    double sampled_at = 0;
};

class TelemetryClient {
public:
    explicit TelemetryClient(const std::string& host = "127.0.0.1", int port = 8080);
    
    // Poll /v1/telemetry and return a snapshot. Returns false on connection failure.
    bool poll(TelemetrySnapshot& out);
    
    // Get the last successful snapshot (cached).
    const TelemetrySnapshot& last() const { return last_; }
    
    // Check if we've ever connected successfully.
    bool connected() const { return connected_; }

private:
    std::string host_;
    int port_;
    TelemetrySnapshot last_;
    bool connected_ = false;
    
    // Simple HTTP GET (no keep-alive, no threading).
    bool http_get(const std::string& path, std::string& out);
};

}  // namespace ariadne::panel