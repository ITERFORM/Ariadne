#pragma once
// dd/learn/guidance.hpp — turns the call-rhythm fold into lines of advice. Pure functions over a
// Stats fold: no clock, no disk, no side effects. The curator report and `dd learn calls` render
// these; nothing else decides what the rhythm means.
//
// The fold's key space is "tool" or "tool\x1fclass", where class is the command a shell call ran
// (its first binary). A call the agent measured carries duration_ms > 0; the ring in CallAgg holds
// the last kDurRing of those, so every line below is about recent behaviour, not the whole life.

#include <cstdint>
#include <string>
#include <vector>

#include "dd/learn/stats.hpp"

namespace dd {
namespace learn {

// One line of call guidance. key is the fold key ("tool" or "tool\x1fclass"); text is one line.
struct CallAdvice {
    std::string key;
    std::string text;
};

// A rhythm line needs this many measured durations before it speaks; a cost line needs this many
// calls. Below that the ring is noise, and a wrong rhythm is worse than none.
constexpr uint64_t kMinMeasured = 8;
constexpr uint64_t kMinCalls = 16;

// Duration rhythm: per (tool, command class) with enough measured calls — median and p90 of the
// recent ring, failure share, and a flag when the distribution is bimodal (a stuck call looks like
// this) or when failures are fast (cheap to retry, but the pattern is worth a look).
std::vector<CallAdvice> call_rhythm(const Stats& s);

// Tool cost: per tool — mean result bytes and failure share — plus the shell-vs-native comparison
// that motivates preferring a native tool over a shell one-liner.
std::vector<CallAdvice> call_cost(const Stats& s);

}  // namespace learn
}  // namespace dd