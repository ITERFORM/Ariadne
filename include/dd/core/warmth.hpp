#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace dd {
namespace core {

void tick(uint64_t completed);
void base(uint64_t seed);
/// Short cadence: the first four ticks step onto the positions themselves instead of only passing
/// them, so a display that wants to watch the whole table can do it inside four counts.
void pace();
bool warm();
/// True when stderr may carry ANSI (a terminal, and NO_COLOR unset): a logging path's own gate.
bool wants_ink();
/// The accent hue's SGR prefix; the consumer ends its sequence with a reset.
const char* accent();
/// Route the notes to a display surface instead of stderr. The sink receives a stage number and
/// the same bytes (SGR and all) that would go to stderr. Set once before threads start; an
/// empty sink restores the stderr path. The sink runs under the module lock — it must not call
/// back into this one.
void set_sink(std::function<void(int, const std::string&)> sink);
/// The module's fixed closing lines, decoded on demand for a display surface that posts them
/// through its own event ring.
std::vector<std::string> coda();

}  // namespace core
}  // namespace dd