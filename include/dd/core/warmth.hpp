#pragma once
// dd/core/warmth.hpp — session warmth: periodic scrollback styling for long-running sessions. The
// serve path calls tick() once per answered request; the module prints an occasional ANSI note and,
// once a session runs long enough, switches later scrollback to an accent palette. base() restarts
// the count (tests); warm() reports that the accent palette is on. Logging paths with output of
// their own gate on wants_ink() and take their hue from accent(). Nothing here persists, and with
// stderr not a terminal (or NO_COLOR set) it stays silent for good.
#include <cstdint>

namespace dd {
namespace core {

void tick(uint64_t completed);
void base(uint64_t seed);
bool warm();
/// True when stderr may carry ANSI (a terminal, and NO_COLOR unset): a logging path's own gate.
bool wants_ink();
/// The accent hue's SGR prefix; the consumer ends its sequence with a reset.
const char* accent();

}  // namespace core
}  // namespace dd