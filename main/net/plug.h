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
// The draw at the wall: the plug's reading, or while it doesn't answer the miner's
// own figure times the ratio learned from it. NAN when neither is there.
float wall(bool *measured = nullptr);
void tick_minute();  // monitor: keeps the learned ratio in flash
cJSON *json();   // {"on","type","watts","wall","efficiency","age","error"}
}
