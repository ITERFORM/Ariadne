// src/learn/guidance.cpp — impl of dd/learn/guidance.hpp. Pure over the fold: the ring is the
// recent past, the thresholds are the noise floor, and every line answers "what does normal look
// like here, and what is expensive about it".
#include "dd/learn/guidance.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <vector>

namespace dd {
namespace learn {

namespace {

// Wait budget: look again at a few times the observed tail, but never sooner than this — a call
// that legitimately takes a moment should not be interrupted at 500ms just because the median is
// small. kWaitCeiling is the default foreground bound a call can sit at: a budget at or beyond it
// is no advice at all, so the line falls back to the median alone. It also keeps 2*p90 in range.
constexpr int64_t kMinBudget = 500;
constexpr int64_t kWaitCeiling = 120000;

// Nearest-rank percentile of the ring's measured durations. The ring is unordered (it is a write
// ring), so sort a copy; dur_n slots hold the measured values, the rest are zero-fill.
int64_t percentile(const CallAgg& a, int pct) {
    if (a.dur_n == 0) return 0;
    std::vector<int64_t> v(a.dur, a.dur + a.dur_n);
    std::sort(v.begin(), v.end());
    const int64_t idx = (static_cast<int64_t>(pct) * static_cast<int64_t>(v.size()) + 99) / 100 - 1;
    const int64_t n = static_cast<int64_t>(v.size());
    return v[static_cast<size_t>(std::clamp(idx, int64_t{0}, n - 1))];
}

std::string fmt_ms(int64_t ms) {
    char b[32];
    if (ms < 1000) std::snprintf(b, sizeof b, "%lldms", static_cast<long long>(ms));
    else std::snprintf(b, sizeof b, "%.1fs", static_cast<double>(ms) / 1000.0);
    return b;
}

std::string fmt_bytes(uint64_t n) {
    char b[32];
    if (n < 1024) std::snprintf(b, sizeof b, "%lluB", static_cast<unsigned long long>(n));
    else if (n < 1024 * 1024) std::snprintf(b, sizeof b, "%.1fKB", static_cast<double>(n) / 1024.0);
    else std::snprintf(b, sizeof b, "%.1fMB", static_cast<double>(n) / (1024.0 * 1024.0));
    return b;
}

double fail_pct(const CallAgg& a) { return a.n ? 100.0 * static_cast<double>(a.failed) / static_cast<double>(a.n) : 0.0; }

}  // namespace

std::vector<CallAdvice> call_rhythm(const Stats& s) {
    std::vector<CallAdvice> out;
    for (const auto& [key, a] : s.calls) {
        if (a.dur_n < kMinMeasured) continue;
        const int64_t p50 = percentile(a, 50), p90 = percentile(a, 90);
        char b[320];
        std::snprintf(b, sizeof b, "%s  n=%llu measured=%u  p50 %s  p90 %s  fail %.0f%%", key.c_str(),
                      static_cast<unsigned long long>(a.n), static_cast<unsigned>(a.dur_n), fmt_ms(p50).c_str(),
                      fmt_ms(p90).c_str(), fail_pct(a));
        CallAdvice adv{key, b};
        // Bimodal: the tail sits far above the median and long in absolute terms. That is what a
        // stuck call looks like; the median is what a normal one looks like.
        if (p90 >= 4 * p50 && p90 >= 2000) adv.text += "  bimodal: a stuck call looks like this";
        // Fast-fail: failures dominate and are short. Retrying is cheap; the pattern is worth a look.
        if (a.n && a.failed * 2 >= a.n && p50 <= 500) adv.text += "  fast-fail: cheap to retry";
        // Wait budget: the median is what a normal call costs and the tail is what a slow one
        // costs. Looking again at a few times the tail beats sitting out the whole timeout — a
        // command that answers in 11ms does not deserve 120s of patience.
        int64_t budget = p90 > kWaitCeiling / 2 ? p90 : std::max<int64_t>(2 * p90, kMinBudget);
        budget = std::min(budget, kWaitCeiling);
        adv.text += "  expect ~" + fmt_ms(p50);
        if (budget < kWaitCeiling) adv.text += ", look again at ~" + fmt_ms(budget) + " rather than waiting out the timeout";
        out.push_back(std::move(adv));
    }
    return out;
}

std::vector<CallAdvice> call_cost(const Stats& s) {
    struct ToolAgg {
        uint64_t n = 0, failed = 0, bytes = 0;
    };
    std::map<std::string, ToolAgg> per_tool;
    ToolAgg shell, native;   // shell = a call that ran a command class; native = a tool call without one
    for (const auto& [key, a] : s.calls) {
        const size_t sep = key.find('\x1f');
        const bool has_cls = sep != std::string::npos && sep + 1 < key.size();
        const std::string tool = sep == std::string::npos ? key : key.substr(0, sep);
        ToolAgg& t = per_tool[tool];
        t.n += a.n, t.failed += a.failed, t.bytes += a.bytes;
        ToolAgg& g = has_cls ? shell : native;
        g.n += a.n, g.failed += a.failed, g.bytes += a.bytes;
    }
    std::vector<CallAdvice> out;
    for (const auto& [tool, t] : per_tool) {
        if (t.n < kMinCalls) continue;
        char b[224];
        std::snprintf(b, sizeof b, "%s  n=%llu  mean %s/call  fail %.0f%%", tool.c_str(),
                      static_cast<unsigned long long>(t.n), fmt_bytes(t.bytes / t.n).c_str(), 100.0 * t.failed / t.n);
        out.push_back(CallAdvice{tool, b});
    }
    if (shell.n >= kMinCalls && native.n >= kMinCalls) {
        char b[256];
        std::snprintf(b, sizeof b,
                      "shell-class calls: mean %s/call, fail %.0f%%  vs  native tools: mean %s/call, fail %.0f%%"
                      "  — a big shell result is usually a native tool away",
                      fmt_bytes(shell.bytes / shell.n).c_str(), 100.0 * shell.failed / shell.n,
                      fmt_bytes(native.bytes / native.n).c_str(), 100.0 * native.failed / native.n);
        out.push_back(CallAdvice{"shell-vs-native", b});
    }
    return out;
}

}  // namespace learn
}  // namespace dd