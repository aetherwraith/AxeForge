#pragma once
#include <stddef.h>
#include <stdint.h>

#include "core/board_config.h"  // AF_NUM_ASICS

#define AF_MAX_POOLS 4

enum class PoolProto : uint8_t { V1 = 0, V1Tls = 1, V2 = 2 };
enum class PoolMode : uint8_t { Split = 0, Failover = 1 };

struct PoolCfg {
    bool enabled = false;
    char url[64] = "";
    uint16_t port = 3333;
    char user[96] = "";
    char pass[32] = "x";
    PoolProto proto = PoolProto::V1;
    uint8_t weight = 100;     // split mode: share of work in percent
    char sv2_key[64] = "";    // optional SV2 authority pubkey (base58)
    uint32_t suggest_diff = 0; // Stratum V1 mining.suggest_difficulty (0 = default 1024)
};

// Persistent user settings (NVS namespace "axeforge").
struct Settings {
    char wifi_ssid[33] = "";
    char wifi_pass[65] = "";
    // a new network is on trial until it has connected; the old one is kept until then
    bool wifi_trial = false;
    char wifi_old_ssid[33] = "";
    char wifi_old_pass[65] = "";
    // fixed addresses, "" = DHCP (net/staticip.h); mask, router and DNS serve both
    char ip_wifi[16] = "";
    char ip_eth[16] = "";
    char ip_mask[16] = "255.255.255.0";
    char ip_gw[16] = "";
    char ip_dns[16] = "";          // "" = the router
    char hostname[33] = "";       // empty: stock firmware's name, else axeforge-XXXX

    PoolCfg pools[AF_MAX_POOLS];
    PoolMode pool_mode = PoolMode::Split;
    bool chip_workers = false;     // Stratum V1: each chip submits under its own worker name

    uint16_t freq_mhz = 600;     // stock NerdQaxe++ point
    uint16_t core_mv = 1150;
    bool autotune = true;
    // last stable point found by the tuner, reused on boot
    uint16_t tuned_freq = 0;
    uint16_t tuned_mv = 0;
    // what the tuner looks for: 0 = most hashrate, 1 = most hashrate under
    // power_cap_w, 2 = best efficiency (J/TH)
    uint8_t tune_goal = 0;
    // overclock unlocked (typed confirmation in the UI): the tuner and the manual
    // values may use the board's envelope instead of its stock limits (core/gates.h)
    bool overclock = false;
    uint16_t power_cap_w = 0;      // 0 = the board's limit
    uint8_t tuner_chip_c = 0;      // 0 = board ceiling, else custom max ASIC temp (C)
    uint8_t tuner_vr_c = 0;        // 0 = board ceiling, else custom max VR temp (C)
    // per-chip clocks: once locked, the tuner raises each chip on its own;
    // chip_off is each chip's offset (MHz) from the chain clock
    bool chip_tune = true;
    int8_t chip_off[AF_NUM_ASICS] = {};

    uint8_t fan_target_c = 60;   // PID target for hottest chip
    uint8_t fan_min_pct = 30;
    uint8_t fan_floor_pct[2] = {0, 0}; // learned minimum fan % per header after stall recovery
    // per fan header: 0 = auto (temperature loop), 1 = manual duty, 2 = curve (fan_curve)
    uint8_t fan_mode[2] = {0, 0};
    uint8_t fan_manual[2] = {60, 60};
    uint8_t tiles = 0;             // dashboard telemetry cards: 0 = bars (as before), 1 = gauges
    uint8_t theme = 0;             // 0 = Forge (dark neon), 1 = Paper (e-ink style), 2 = Ember (Bitcoin orange), 3 = DTV (DTV Electronics, First Supporter)
    bool auto_theme = false;       // Paper 07:00-19:00, dark theme at night
    uint8_t brightness = 100;
    uint8_t screen_off_min = 0;   // backlight off/dim after this many idle minutes, 0 = never
    uint8_t screen_dim_pct = 0;   // 0 = off when idle, >0 = dim night-clock %

    // display
    uint8_t display_type = 0;      // 0 = 3.5" 480x320, 1 = LilyGo T-Display-S3 320x170
    char pages[12] = "dcbpxs";     // page order, see ui.cpp PAGE_* letters
    uint8_t default_page = 0;      // index into pages
    uint8_t page_rotate_s = 0;     // 0 = off, else seconds per page
    bool rotate_180 = false;

    // clock & weather
    char city[48] = "";
    float lat = 0, lon = 0;        // resolved from city, 0/0 = unset
    bool fahrenheit = false;
    bool clock_24h = true;

    // mempool.space (or a self-hosted instance)
    bool mempool_on = true;
    char mempool_url[64] = "https://mempool.space";
    uint16_t mempool_fee_alert = 0;  // alert when fast fee <= this (sat/vB), 0 = off
    char mempool_pool_alert[32] = ""; // alert when a mined block matches this pool substring

    // solo payout check: 0 = warn only, 1 = don't mine on a pool whose coinbase
    // doesn't pay the address in its username (or keeps more than payout_max_fee %)
    uint8_t payout_mode = 0;
    uint8_t payout_max_fee = 100;  // percent; 100 = no fee limit

    // advanced chip timing, 0 = the board's default
    uint16_t job_ms = 0;           // new job for the chips every N ms
    uint32_t vr_hz = 0;            // BM1370 version-rolling speed (Hz)

    // notifications
    char discord_url[160] = "";    // https://discord.com/api/webhooks/...
    char tg_token[64] = "";        // Telegram bot token
    char tg_chat[24] = "";         // Telegram chat id
    uint8_t notify_events = 0x3f;  // NOTIFY_* bits
    uint8_t chip_err_warn_pct = 5; // per-chip error % alert threshold (0 = off)
    char api_token[48] = "";       // read-only Bearer token for /api/metrics, /api/status, /api/swarm

    bool bap_on = true;            // Bitaxe accessory port
    bool eth_only = false;         // Wi-Fi off while the Ethernet cable is in
    bool ble_setup = true;         // Bluetooth Wi-Fi setup while in setup mode
    bool quiet_shares = false;     // rate-limit per-share "share accepted" UART logs (BitHalo quiet mode)

    // after a web update, go back to the previous firmware if the new one
    // crashes at start-up or doesn't mine within 10 minutes
    bool ota_guard = true;
    // install a new GitHub release by itself (checked every 6 h); off = the web UI
    // offers it and the user presses Update now
    bool auto_update = false;

    // electricity price: stop mining while the price is above price_max
    bool price_on = false;
    uint8_t price_src = 0;         // 0 = Energy-Charts day-ahead price, 1 = your own URL
    char price_zone[12] = "DE-LU"; // Energy-Charts bidding zone
    char price_url[128] = "";      // returns JSON with a number (or numeric string)
    char price_path[40] = "";      // dotted path to it, e.g. "state" or "data.0.price"
    float price_max = 15;          // ct/kWh for Energy-Charts, the URL's own unit otherwise

    // what the electricity costs, for the power bill card: per kWh in `currency`;
    // 0 = use the market price from the price mode, if that is on
    float energy_price = 0;
    char currency[5] = "€";

    // quiet hours: a lower clock and capped fans from quiet_from to quiet_to (local hours)
    bool quiet_on = false;
    uint8_t quiet_from = 22;
    uint8_t quiet_to = 7;
    uint8_t quiet_clock_pct = 80;  // of the normal clock, 50..100
    uint8_t quiet_fan_pct = 50;    // fan cap, 20..100
    uint8_t quiet_screen_pct = 10; // screen brightness cap in quiet hours, 0 = screen off
    uint8_t report_hour = 8;       // local hour of the daily report (NOTIFY_REPORT)

    // solar surplus: watts exported to the grid, read from a URL
    bool solar_on = false;
    uint8_t solar_type = 0;        // 0 URL, 1 APsystems EZ1, 2 OpenDTU, 3 AhoyDTU, 4 Shelly EM/3EM (Gen1),
                                   // 5 Shelly Pro 3EM, 6 Fronius, 7 Home Assistant
    char solar_host[64] = "";      // types 1-7: address, with a port if it isn't the usual one
    char solar_token[224] = "";    // Home Assistant long-lived access token
    uint16_t solar_base_w = 0;     // inverter types: what the house itself uses, kept back
    char solar_url[128] = "";
    char solar_path[64] = "";      // where the number is; for Home Assistant the entity
    bool solar_invert = false;     // the meter reports import as positive
    uint16_t solar_full_w = 0;     // surplus needed for full power; 0 = the board's power limit
    uint8_t solar_low_pct = 0;     // clock with less surplus, % of normal; 0 = chips off

    // heater mode: full power when it's cold outside, less when it's warm
    bool heater_on = false;
    int8_t heater_cold_c = 5;
    int8_t heater_warm_c = 18;
    uint8_t heater_eco_pct = 60;

    bool pool_auto = false;        // failover: mine on the pool that sees new blocks first
    bool stratum_proxy = false;    // LAN Stratum V1 mini-proxy on port 3334
    uint16_t fleet_budget_w = 0;   // fleet-wide total watt cap across AxeForge peers, 0 = off
    uint8_t fleet_temp_c = 0;      // fleet-wide thermal ceiling (C), 0 = off

    // Home Assistant over MQTT (auto-discovery)
    bool mqtt_on = false;
    char mqtt_uri[96] = "";        // mqtt://host:1883 or mqtts://host:8883
    char mqtt_user[40] = "";
    char mqtt_pass[64] = "";
    char mqtt_prefix[24] = "homeassistant";

    // where self-updates come from: a repo address that serves
    // <url>/releases/latest; empty = AxeForge's own site, then GitHub
    char update_url[112] = "";
    uint8_t update_src = 0;        // 0 AxeForge site then GitHub, 1 AxeForge site, 2 GitHub, 3 update_url
    bool update_beta = false;      // also take pre-releases

    // a smart plug measuring the miner at the wall
    bool plug_on = false;
    uint8_t plug_type = 0;         // 0 Shelly (Gen2+), 1 Shelly Gen1, 2 Tasmota, 3 any URL + JSON path
    char plug_host[96] = "";       // IP/hostname, or the full URL for type 3
    char plug_path[40] = "";       // type 3: dotted path to the watts
    float plug_ratio = 0;          // wall watts per watt the miner measures itself, learned; 0 = not yet

    // weekly schedule: one letter per hour, Monday 00:00 first (7 x 24):
    // 'n' normal, 'e' eco (sched_eco_pct of the clock), 'o' chips off
    bool sched_on = false;
    char sched[169] = "";
    uint8_t sched_eco_pct = 70;

    // fan curve (fan_mode 2): up to 4 points of hottest-chip C -> duty %
    char fan_curve[48] = "45:30,55:45,65:75,72:100";

    char lang[4] = "en";           // web page language: en, de, ro, es, fr

    // failover: also leave a pool that rejects too many shares or answers slowly
    bool pool_smart = false;
    uint8_t pool_rej_pct = 10;     // rejected shares over the last 50, in percent
    uint16_t pool_slow_ms = 3000;  // average share answer time
};

// notify_events bits
#define NOTIFY_BLOCK 0x01
#define NOTIFY_BEST 0x02
#define NOTIFY_FAULT 0x04
#define NOTIFY_POOL 0x08
#define NOTIFY_BOOT 0x10
#define NOTIFY_MAINTENANCE 0x20  // clean the heatsink
#define NOTIFY_REPORT 0x40       // the daily report (off by default)
#define NOTIFY_MEMPOOL 0x80      // mempool fee-drop / tracked-pool block alerts

namespace settings {
void load();
void save();
// For tasks whose stack is in PSRAM, which must never touch flash: the monitor
// task does the save within a second (flush()).
void save_later();
void flush();  // the monitor: a pending save_later()
Settings &get();
uint8_t active_theme();
// pools are stored as one JSON blob
char *pools_to_json();  // caller frees
void pools_from_json(const char *json);
// A consistent copy of a pool's username (the web server may be rewriting it).
void pool_user(int pool, char *out, size_t len);
// 1-32 letters, digits and hyphens, not starting or ending with a hyphen
bool valid_hostname(const char *h);
// The worker part of a pool user ("address.worker" -> "worker"), or "".
void worker_of(const char *user, char *out, size_t len);
// This miner's worker name on the pool it is mining for.
void own_worker(char *out, size_t len);
}
