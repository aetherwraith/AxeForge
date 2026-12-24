#pragma once
#include <stdint.h>

// Boost: full power for a few hours, whatever quiet hours, the schedule, solar,
// heater mode or the electricity price say. It runs the normal (tuned or manual)
// point, never above it: a higher clock would be one nobody has tested. Kept in
// RAM only, so a restart ends it.
namespace boost {
void start(int hours);  // 1..12, 0 stops it
bool active();
uint32_t remaining_s();
}
