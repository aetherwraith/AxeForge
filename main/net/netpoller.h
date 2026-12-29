#pragma once
#include <stdint.h>

// Cooperative single-task HTTP/HTTPS poller (Core 0, 10 KB PSRAM stack, prio 3).
// Replaces 8 separate periodic polling tasks (weather, mempool, price, solar,
// plug, fwupdate check, notify, poolstats), saving ~54 KB PSRAM + ~2.5 KB internal
// DRAM TCBs and serializing TLS handshakes to cut peak TLS RAM from ~200 KB to ~40 KB.
namespace netpoller {

constexpr uint32_t SLEEP_FOREVER = 0xffffffffu;

// Job step callback. `woken` is true when triggered explicitly via wake(id).
// Return milliseconds until next run, or SLEEP_FOREVER to sleep until woken.
using StepFn = uint32_t (*)(bool woken);

// Register a cooperative job (max 16). Returns job ID (0..15) or -1 if full.
int add(const char *name, StepFn fn, uint32_t initial_delay_ms = 0);

// Schedule job `id` to run immediately (safe from any task).
void wake(int id);

// Start the shared poller task (idempotent; safe to call before or after add()).
void start();

} // namespace netpoller
