#pragma once
// dd/core/history.hpp — structured session & step-by-step history index parsed
// from <home>/logs/harness.jsonl (and its rotated .1 predecessor).
//
// Pure read-only parser: zero mutexes, bounded memory, resilient to partial or
// malformed trailing lines while a live harness is still appending.

#include <cstddef>
#include <string>
#include <vector>

namespace dd {
namespace core {

struct HistoryField {
    std::string key;
    std::string value;
};

struct HistoryStep {
    int seq = 0;                 // 1-based step index within the session
    int turn = 0;                // 1-based turn index (0 before first turn.start)
    double t = 0.0;              // unix epoch seconds
    double delta_ms = 0.0;       // elapsed ms since previous step in this session
    std::string clock;           // "HH:MM:SS" local time
    std::string lvl;             // "error", "warn", "info", "debug", "full"
    std::string cat;             // "agent", "tool", "wire", "delegate", "execution", ...
    std::string ev;              // "turn.start", "call", "done", "fail", ...
    std::string headline;        // concise single-line summary for timeline view
    bool ok = true;
    bool is_error = false;
    bool is_warn = false;
    double ms = 0.0;
    long in_tokens = 0;
    long out_tokens = 0;
    long cached_tokens = 0;
    std::vector<HistoryField> fields;   // structured non-envelope fields
    std::string raw_json;               // exact JSONL record line
};

struct SessionHistory {
    std::string id;              // logbook "session" id (or "pid-<N>" fallback)
    std::string model;
    double start_t = 0.0;
    double end_t = 0.0;
    std::string started_at;      // "YYYY-MM-DD HH:MM:SS"
    int turns = 0;
    int llm_calls = 0;
    int tool_calls = 0;
    int errors = 0;
    int delegates = 0;
    int fabric_events = 0;
    long in_tokens = 0;
    long out_tokens = 0;
    long cached_tokens = 0;
    std::string preview;         // first user prompt, goal, or activity headline
    std::vector<HistoryStep> steps;

    int cache_pct() const noexcept {
        if (in_tokens <= 0) return -1;
        const double pct = 100.0 * static_cast<double>(cached_tokens) / static_cast<double>(in_tokens);
        return static_cast<int>(pct + 0.5);
    }
    double duration_s() const noexcept {
        return end_t >= start_t ? (end_t - start_t) : 0.0;
    }
};

struct HistoryLoadOptions {
    std::size_t max_sessions = 256;
    std::size_t max_steps_per_session = 4000;
    bool include_rotated = true;   // read <log_path>.1 before <log_path>
};

struct HistoryIndex {
    std::vector<SessionHistory> sessions;   // newest-first by end_t
    std::size_t total_lines = 0;
    std::size_t malformed_lines = 0;
    std::string source_path;
    std::string error;
};

// Parse harness.jsonl (plus optional harness.jsonl.1) into a newest-first
// index of all recorded sessions and their step-by-step chronological events.
HistoryIndex load_session_history(const std::string& log_path,
                                  const HistoryLoadOptions& opt = {});

}  // namespace core
}  // namespace dd
