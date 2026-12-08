#pragma once
#include <stdint.h>

// Weekly schedule (Settings::sched): one letter per hour of the week, Monday
// 00:00 first. 'n' normal, 'e' eco (sched_eco_pct of the clock), 'o' chips off.
namespace sched {
char now();              // the letter for this hour, 'n' when off or the clock isn't set
uint8_t clock_pct();     // 100, or the eco clock in an 'e' hour
bool want_pause();       // an 'o' hour
}
