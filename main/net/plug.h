#pragma once
#include "cJSON.h"

// A smart plug measuring the miner at the wall: Shelly (Gen2+ and Gen1), Tasmota,
// or any URL that returns JSON with the watts in it. Its reading includes what
// the miner's own sensors can't see (the power supply's own losses), so when
// one is set up, efficiency and the energy counter use it.
namespace plug {
void start();
void refresh_now();
float watts();   // NAN when off, or no reading for a minute
cJSON *json();   // {"on","type","watts","age","error"}
}
