#pragma once
#include <stdint.h>

// Lightweight zero-heap static event bus for cross-module settings notifications.
// Modules subscribe to their domain bits at startup; web/settings_post publishes
// a single domain bitmask instead of directly invoking every subsystem.
namespace events {

enum Domain : uint32_t {
    DOM_NONE     = 0,
    DOM_POOLS    = 1u << 0,
    DOM_TUNING   = 1u << 1,
    DOM_WEATHER  = 1u << 2,
    DOM_MEMPOOL  = 1u << 3,
    DOM_PRICE    = 1u << 4,
    DOM_SOLAR    = 1u << 5,
    DOM_PLUG     = 1u << 6,
    DOM_MQTT     = 1u << 7,
    DOM_PROXY    = 1u << 8,
    DOM_UPDATE   = 1u << 9,
    DOM_ETH      = 1u << 10,
};

using SettingsFn = void (*)(uint32_t changed_mask);

// Register a callback for any matching domain bit (max 16 subscribers, idempotent on (mask, fn)).
void on_settings(uint32_t mask, SettingsFn fn);

// Invoke all subscribers whose mask overlaps changed_mask.
void publish_settings(uint32_t changed_mask);

} // namespace events
