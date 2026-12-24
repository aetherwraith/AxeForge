#pragma once
#include "cJSON.h"

// What the pools themselves say about this miner's address: hashrate, workers,
// best share, and on OCEAN the unpaid balance. Read from the pool's public API
// only while someone looks at the Pools page, at most every 10 minutes.
namespace poolstats {
// {"loading":bool,"age":s,"pools":[{"pool","site","hashrate","workers","best",
// "unpaid","nextBlock","link","error"}]}; starts a read when the last one is old.
cJSON *json();
}
