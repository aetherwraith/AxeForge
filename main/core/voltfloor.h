#pragma once
#include <stdint.h>
#include "cJSON.h"

// The voltage this miner has shown it needs. Each time a chip stops hashing (or
// the chain goes silent), the clock and voltage it happened at are kept in
// flash; from then on nothing runs that clock, or a higher one, at that voltage
// or lower. A NerdQaxe++ that needs 1200 mV at 600 MHz is never sent back to
// 1150 mV by a search, a retry or a typed setting. Kept for good, until cleared.
namespace voltfloor {
void load();
// a chip stopped at this point (monitor task: writes flash)
void note_failure(uint16_t freq_mhz, uint16_t mv);
// the least voltage for this clock, 0 when nothing has failed at or below it
uint16_t floor_mv(uint16_t freq_mhz);
// mv raised to the floor for this clock
uint16_t lift(uint16_t freq_mhz, uint16_t mv);
void clear();
cJSON *json();  // {"points":[{"freq","mv","when"}]}
}
