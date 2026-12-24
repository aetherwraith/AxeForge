#pragma once
#include <stddef.h>
#include <stdint.h>

// Swarm: the other miners on the LAN, polled by this miner so the browser
// never has to talk to them (keeps the API guard strict, no CORS needed).
// Understands the AxeOS / ESP-Miner-NerdQAxePlus API (/api/system/info) and
// AxeForge's own (/api/status). The list is kept in NVS.
namespace swarm {
void start();
char *to_json();               // caller frees
bool add(const char *ip);      // false if not a valid IPv4 address or the list is full
bool remove(const char *ip);
void request_scan();           // probes the local /24 for miners, in the background
void request_sync(uint8_t mask); // 1=pools, 2=display/theme/clock, 3=both
void request_bulk_update();    // triggers GitHub release OTA on online AxeForge peers
bool start_bulk_ota(char *psram_bin, size_t len); // takes ownership of psram_bin
size_t metrics_prom(char *out, size_t cap);
void flush();                  // the monitor task: writes a changed list to flash
// Swarm control: sends one action to every AxeForge miner in the list that is
// online ("restart", "update", "quiet_on", "quiet_off", "identify",
// "preset_eco", "preset_bal", "preset_max", "boost", "boost_off"), in
// the background. "rollout" updates them one at a time: the next one starts only
// when the last is back on the new version and mining, and a failure stops it.
// "stop" ends a rollout after the miner it is on.
// False if the action is unknown or one is already running.
bool request_action(const char *action);
// Fleet-wide coordinated power & thermal clock cap (100 = no limit).
uint8_t fleet_clock_pct();
// Posts this JSON (copied) to /api/settings on every online AxeForge miner.
bool request_copy(const char *settings_json);
}
