#pragma once
// W10 — resource telemetry: the measuring half of resource-aware scheduling
// (masterplan §11). The scheduler stays deterministic and boring; this module
// only observes. Sampling reads the kernel's own counters (/proc, getrusage)
// and never throws: a snapshot that could not be read is marked !ok and the
// caller treats it as "no information", never as "zero".
//
// The baseline is the comparison anchor §11 asks for ("record resource
// estimates, observed usage, and prediction error"): a small JSON file of
// observed per-operation aggregates, saved after a run and compared against
// the next run's observations. No learning here — comparison is ratios and a
// verdict.
#include <cstdint>
#include <string>

namespace dd {
namespace execution {

struct ResourceSnapshot {
    std::uint64_t mono_ns = 0;       // steady clock at sample time
    bool ok = false;                 // false => the numbers below are not usable
    double mem_available_mb = 0.0;   // MemAvailable from /proc/meminfo
    double load_1m = 0.0;            // 1-minute load average from /proc/loadavg
    std::uint64_t proc_cpu_ns = 0;   // process CPU time (user+sys), getrusage
    std::uint64_t proc_rss_kb = 0;   // resident set size, /proc/self/statm
};

// Samples the current resource state. Never throws; ok=false when /proc or
// getrusage is unavailable (non-Linux host, or a read failure).
ResourceSnapshot sample_resources();

// Process CPU time (user+sys, nanoseconds) from getrusage(RUSAGE_SELF).
// Monotonic for the process lifetime; 0 when unavailable.
std::uint64_t proc_cpu_ns();

// Monotonic wall nanoseconds (steady clock) for operation durations.
std::uint64_t mono_ns();

// The per-operation aggregates a baseline summarizes. Saved and compared as
// a JSON object with a fixed key order, so two runs over the same corpus
// produce byte-identical files.
struct ResourceBaseline {
    std::uint64_t samples = 0;
    double p50_wall_ms = 0.0;
    double p95_wall_ms = 0.0;
    double mean_cpu_ms = 0.0;
    double mean_result_bytes = 0.0;
};

bool save_resource_baseline(const std::string& path, const ResourceBaseline& b);
bool load_resource_baseline(const std::string& path, ResourceBaseline& out);

struct BaselineComparison {
    bool ok = false;          // false when the baseline has no samples
    double wall_ratio = 0.0;  // observed p95 wall / baseline p95 wall
    double cpu_ratio = 0.0;   // observed mean CPU / baseline mean CPU
    double bytes_ratio = 0.0; // observed mean result bytes / baseline mean bytes
    std::string verdict;      // "within" | "exceeded" | "no data"
};

// Pure comparison of observed aggregates against a loaded baseline. Any ratio
// above exceed_ratio (with a positive denominator) makes the verdict
// "exceeded"; a baseline with no samples yields "no data".
BaselineComparison compare_baseline(const ResourceBaseline& baseline,
                                    double observed_p95_wall_ms,
                                    double observed_mean_cpu_ms,
                                    double observed_mean_result_bytes,
                                    double exceed_ratio = 2.0);

}  // namespace execution
}  // namespace dd