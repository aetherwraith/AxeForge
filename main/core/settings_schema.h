#pragma once
// Declarative descriptor table for Settings and atomic CRC32-protected TLV
// codec ("cfg_v2") used by core/settings.cpp and tested on the host.
//
// Wire format of "cfg_v2":
//   [0..3]  magic   = 'A','F','C','2'
//   [4..7]  crc32   = IEEE 802.3 CRC32 over bytes [8..end] (little-endian)
//   [8..]   entries = sequence of { uint8_t key_len, uint8_t type, uint16_t val_len (LE),
//                                   char key[key_len], uint8_t val[val_len] }
//
// Unknown keys are skipped on decode (forward compatible); missing keys retain
// their defaults (backward compatible). Optional empty strings are omitted.

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <type_traits>

#include "core/settings.h"

namespace settings_codec {

enum FieldType : uint8_t {
    F_STR   = 1,
    F_BOOL  = 2,
    F_U8    = 3,
    F_I8    = 4,
    F_U16   = 5,
    F_U32   = 6,
    F_FLOAT = 7,
    F_BLOB  = 8,
};

struct Field {
    const char *key;
    FieldType type;
    uint16_t offset;
    uint16_t size;
};

#define AF_F(k, t, m) {k, t, (uint16_t) offsetof(Settings, m), (uint16_t) sizeof(((Settings *) 0)->m)}

static constexpr Field FIELDS[] = {
    // Wi-Fi & network
    AF_F("ssid",      F_STR,   wifi_ssid),
    AF_F("wpass",     F_STR,   wifi_pass),
    AF_F("wtrial",    F_BOOL,  wifi_trial),
    AF_F("ssidold",   F_STR,   wifi_old_ssid),
    AF_F("wpassold",  F_STR,   wifi_old_pass),
    AF_F("ipwifi",    F_STR,   ip_wifi),
    AF_F("ipeth",     F_STR,   ip_eth),
    AF_F("ipmask",    F_STR,   ip_mask),
    AF_F("ipgw",      F_STR,   ip_gw),
    AF_F("ipdns",     F_STR,   ip_dns),
    AF_F("host",      F_STR,   hostname),
    // Pools global (pool array itself is stored as "pools" JSON TLV entry)
    AF_F("pmode",     F_U8,    pool_mode),
    AF_F("chipwork",  F_BOOL,  chip_workers),
    // Tuning
    AF_F("freq",      F_U16,   freq_mhz),
    AF_F("mv",        F_U16,   core_mv),
    AF_F("atune",     F_BOOL,  autotune),
    AF_F("tfreq",     F_U16,   tuned_freq),
    AF_F("tmv",       F_U16,   tuned_mv),
    AF_F("tgoal",     F_U8,    tune_goal),
    AF_F("oc",        F_BOOL,  overclock),
    AF_F("pcap",      F_U16,   power_cap_w),
    AF_F("tchipc",    F_U8,    tuner_chip_c),
    AF_F("tvrc",      F_U8,    tuner_vr_c),
    AF_F("chiptune",  F_BOOL,  chip_tune),
    AF_F("chipoff",   F_BLOB,  chip_off),
    // Cooling
    AF_F("fantgt",    F_U8,    fan_target_c),
    AF_F("fanmin",    F_U8,    fan_min_pct),
    AF_F("ffl0",      F_U8,    fan_floor_pct[0]),
    AF_F("ffl1",      F_U8,    fan_floor_pct[1]),
    AF_F("fmode0",    F_U8,    fan_mode[0]),
    AF_F("fmode1",    F_U8,    fan_mode[1]),
    AF_F("fman0",     F_U8,    fan_manual[0]),
    AF_F("fman1",     F_U8,    fan_manual[1]),
    AF_F("fcurve",    F_STR,   fan_curve),
    // Display
    AF_F("theme",     F_U8,    theme),
    AF_F("autothm",   F_BOOL,  auto_theme),
    AF_F("tiles",     F_U8,    tiles),
    AF_F("bright",    F_U8,    brightness),
    AF_F("scroff",    F_U8,    screen_off_min),
    AF_F("scrdim",    F_U8,    screen_dim_pct),
    AF_F("disptype",  F_U8,    display_type),
    AF_F("pages",     F_STR,   pages),
    AF_F("defpage",   F_U8,    default_page),
    AF_F("rotate",    F_U8,    page_rotate_s),
    AF_F("rot180",    F_BOOL,  rotate_180),
    // Weather & clock
    AF_F("city",      F_STR,   city),
    AF_F("lat",       F_FLOAT, lat),
    AF_F("lon",       F_FLOAT, lon),
    AF_F("fahr",      F_BOOL,  fahrenheit),
    AF_F("h24",       F_BOOL,  clock_24h),
    // Mempool
    AF_F("mempool",   F_BOOL,  mempool_on),
    AF_F("mpurl",     F_STR,   mempool_url),
    AF_F("mpfee",     F_U16,   mempool_fee_alert),
    AF_F("mppool",    F_STR,   mempool_pool_alert),
    // Payout & ASIC timing
    AF_F("paymode",   F_U8,    payout_mode),
    AF_F("payfee",    F_U8,    payout_max_fee),
    AF_F("jobms",     F_U16,   job_ms),
    AF_F("vrhz",      F_U32,   vr_hz),
    // Notifications & auth
    AF_F("discord",   F_STR,   discord_url),
    AF_F("tgtoken",   F_STR,   tg_token),
    AF_F("tgchat",    F_STR,   tg_chat),
    AF_F("notify",    F_U8,    notify_events),
    AF_F("cerrwarn",  F_U8,    chip_err_warn_pct),
    AF_F("apitok",    F_STR,   api_token),
    // System
    AF_F("bap",       F_BOOL,  bap_on),
    AF_F("blesetup",  F_BOOL,  ble_setup),
    AF_F("ethonly",   F_BOOL,  eth_only),
    AF_F("quietsh",   F_BOOL,  quiet_shares),
    AF_F("otaguard",  F_BOOL,  ota_guard),
    AF_F("autoupd",   F_BOOL,  auto_update),
    // Electricity price & energy
    AF_F("priceon",   F_BOOL,  price_on),
    AF_F("pricesrc",  F_U8,    price_src),
    AF_F("pricezone", F_STR,   price_zone),
    AF_F("priceurl",  F_STR,   price_url),
    AF_F("pricepath", F_STR,   price_path),
    AF_F("pricemax",  F_FLOAT, price_max),
    AF_F("eprice",    F_FLOAT, energy_price),
    AF_F("currency",  F_STR,   currency),
    // Quiet hours & daily report
    AF_F("quieton",   F_BOOL,  quiet_on),
    AF_F("quietfrom", F_U8,    quiet_from),
    AF_F("quietto",   F_U8,    quiet_to),
    AF_F("quietclk",  F_U8,    quiet_clock_pct),
    AF_F("quietfan",  F_U8,    quiet_fan_pct),
    AF_F("quietscr",  F_U8,    quiet_screen_pct),
    AF_F("rephour",   F_U8,    report_hour),
    // Solar surplus
    AF_F("solaron",   F_BOOL,  solar_on),
    AF_F("solartype", F_U8,    solar_type),
    AF_F("solarhost", F_STR,   solar_host),
    AF_F("solartok",  F_STR,   solar_token),
    AF_F("solarbase", F_U16,   solar_base_w),
    AF_F("solarurl",  F_STR,   solar_url),
    AF_F("solarpath", F_STR,   solar_path),
    AF_F("solarinv",  F_BOOL,  solar_invert),
    AF_F("solarfull", F_U16,   solar_full_w),
    AF_F("solarlow",  F_U8,    solar_low_pct),
    // Heater
    AF_F("heateron",  F_BOOL,  heater_on),
    AF_F("heatcold",  F_I8,    heater_cold_c),
    AF_F("heatwarm",  F_I8,    heater_warm_c),
    AF_F("heateco",   F_U8,    heater_eco_pct),
    // Swarm / proxy / smart failover
    AF_F("poolauto",  F_BOOL,  pool_auto),
    AF_F("sproxy",    F_BOOL,  stratum_proxy),
    AF_F("fleetw",    F_U16,   fleet_budget_w),
    AF_F("fleetc",    F_U8,    fleet_temp_c),
    AF_F("poolsmart", F_BOOL,  pool_smart),
    AF_F("poolrej",   F_U8,    pool_rej_pct),
    AF_F("poolslow",  F_U16,   pool_slow_ms),
    // MQTT
    AF_F("mqtton",    F_BOOL,  mqtt_on),
    AF_F("mqtturi",   F_STR,   mqtt_uri),
    AF_F("mqttuser",  F_STR,   mqtt_user),
    AF_F("mqttpass",  F_STR,   mqtt_pass),
    AF_F("mqttpre",   F_STR,   mqtt_prefix),
    // Updates (updurl before updsrc for legacy migration ordering)
    AF_F("updurl",    F_STR,   update_url),
    AF_F("updsrc",    F_U8,    update_src),
    AF_F("updbeta",   F_BOOL,  update_beta),
    // Smart plug
    AF_F("plugon",    F_BOOL,  plug_on),
    AF_F("plugtype",  F_U8,    plug_type),
    AF_F("plughost",  F_STR,   plug_host),
    AF_F("plugpath",  F_STR,   plug_path),
    AF_F("plugratio", F_FLOAT, plug_ratio),
    // Schedule & UI lang
    AF_F("schedon",   F_BOOL,  sched_on),
    AF_F("sched",     F_STR,   sched),
    AF_F("schedeco",  F_U8,    sched_eco_pct),
    AF_F("lang",      F_STR,   lang),
};

#undef AF_F

static_assert(sizeof(PoolMode) == 1, "PoolMode must be 1 byte");

inline uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

inline void put_u16_le(uint8_t *p, uint16_t v) { p[0] = (uint8_t) v; p[1] = (uint8_t) (v >> 8); }
inline void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) v; p[1] = (uint8_t) (v >> 8); p[2] = (uint8_t) (v >> 16); p[3] = (uint8_t) (v >> 24);
}
inline uint16_t get_u16_le(const uint8_t *p) { return (uint16_t) (p[0] | ((uint16_t) p[1] << 8)); }
inline uint32_t get_u32_le(const uint8_t *p)
{
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

// Encode Settings (+ optional pools_json string) into dst[0..cap].
// Returns encoded byte length, or 0 if cap is too small.
inline size_t encode(const Settings &s, const char *pools_json, uint8_t *dst, size_t cap)
{
    if (cap < 8) return 0;
    const Settings def;
    const uint8_t *base = reinterpret_cast<const uint8_t *>(&s);
    const uint8_t *dbase = reinterpret_cast<const uint8_t *>(&def);
    size_t pos = 8;

    auto emit = [&](const char *key, uint8_t type, const void *val, size_t vlen) -> bool {
        size_t klen = strlen(key);
        if (klen == 0 || klen > 255 || vlen > 65535) return false;
        if (pos + 4 + klen + vlen > cap) return false;
        dst[pos] = (uint8_t) klen;
        dst[pos + 1] = type;
        put_u16_le(dst + pos + 2, (uint16_t) vlen);
        memcpy(dst + pos + 4, key, klen);
        if (vlen) memcpy(dst + pos + 4 + klen, val, vlen);
        pos += 4 + klen + vlen;
        return true;
    };

    for (const Field &f : FIELDS) {
        const uint8_t *p = base + f.offset;
        if (f.type == F_STR) {
            const char *str = reinterpret_cast<const char *>(p);
            const char *dstr = reinterpret_cast<const char *>(dbase + f.offset);
            size_t slen = strnlen(str, f.size);
            // Omit empty optional strings whose default is also empty (saves flash space)
            if (slen == 0 && dstr[0] == 0) continue;
            if (!emit(f.key, F_STR, str, slen)) return 0;
        } else if (f.type == F_BOOL) {
            uint8_t v = (*reinterpret_cast<const bool *>(p)) ? 1 : 0;
            if (!emit(f.key, F_BOOL, &v, 1)) return 0;
        } else if (f.type == F_U8 || f.type == F_I8) {
            if (!emit(f.key, f.type, p, 1)) return 0;
        } else if (f.type == F_U16) {
            uint8_t b[2];
            uint16_t v;
            memcpy(&v, p, 2);
            put_u16_le(b, v);
            if (!emit(f.key, F_U16, b, 2)) return 0;
        } else if (f.type == F_U32 || f.type == F_FLOAT) {
            uint8_t b[4];
            uint32_t v;
            memcpy(&v, p, 4);
            put_u32_le(b, v);
            if (!emit(f.key, f.type, b, 4)) return 0;
        } else if (f.type == F_BLOB) {
            if (!emit(f.key, F_BLOB, p, f.size)) return 0;
        }
    }
    if (pools_json && pools_json[0]) {
        if (!emit("pools", F_STR, pools_json, strlen(pools_json))) return 0;
    }

    dst[0] = 'A'; dst[1] = 'F'; dst[2] = 'C'; dst[3] = '2';
    put_u32_le(dst + 4, crc32_ieee(dst + 8, pos - 8));
    return pos;
}

// Decode a "cfg_v2" blob into `s`. Calls `on_pools(json_zstr)` if a "pools" entry is present.
// Returns false if header magic, CRC32, or TLV framing is invalid (leaving `s` untouched).
template <typename OnPools>
inline bool decode(const uint8_t *src, size_t len, Settings &s, OnPools on_pools)
{
    if (!src || len < 8) return false;
    if (src[0] != 'A' || src[1] != 'F' || src[2] != 'C' || src[3] != '2') return false;
    if (get_u32_le(src + 4) != crc32_ieee(src + 8, len - 8)) return false;

    // Validate full TLV framing before mutating `s`
    size_t pos = 8;
    while (pos < len) {
        if (pos + 4 > len) return false;
        uint8_t klen = src[pos];
        uint16_t vlen = get_u16_le(src + pos + 2);
        if (klen == 0 || pos + 4 + klen + vlen > len) return false;
        pos += 4 + klen + vlen;
    }

    uint8_t *base = reinterpret_cast<uint8_t *>(&s);
    pos = 8;
    while (pos < len) {
        uint8_t klen = src[pos];
        uint8_t type = src[pos + 1];
        uint16_t vlen = get_u16_le(src + pos + 2);
        const char *key = reinterpret_cast<const char *>(src + pos + 4);
        const uint8_t *val = src + pos + 4 + klen;
        pos += 4 + klen + vlen;

        if (klen == 5 && memcmp(key, "pools", 5) == 0 && type == F_STR) {
            on_pools(reinterpret_cast<const char *>(val), vlen);
            continue;
        }
        for (const Field &f : FIELDS) {
            if (strlen(f.key) != klen || memcmp(f.key, key, klen) != 0) continue;
            if (f.type != type) break;
            uint8_t *dst = base + f.offset;
            if (f.type == F_STR) {
                size_t copy = vlen < (size_t) (f.size - 1) ? vlen : (size_t) (f.size - 1);
                if (copy) memcpy(dst, val, copy);
                dst[copy] = 0;
            } else if (f.type == F_BOOL && vlen == 1) {
                bool b = val[0] != 0;
                memcpy(dst, &b, sizeof(bool));
            } else if ((f.type == F_U8 || f.type == F_I8) && vlen == 1) {
                dst[0] = val[0];
            } else if (f.type == F_U16 && vlen == 2) {
                uint16_t v = get_u16_le(val);
                memcpy(dst, &v, 2);
            } else if ((f.type == F_U32 || f.type == F_FLOAT) && vlen == 4) {
                uint32_t v = get_u32_le(val);
                memcpy(dst, &v, 4);
            } else if (f.type == F_BLOB) {
                memset(dst, 0, f.size);
                size_t copy = vlen < f.size ? vlen : f.size;
                if (copy) memcpy(dst, val, copy);
            }
            break;
        }
    }
    s.pool_mode = ((uint8_t) s.pool_mode) ? PoolMode::Failover : PoolMode::Split;
    return true;
}

// Expand {host}, {board}, {mac4} placeholders inside a pool username template.
// Unknown placeholders are copied literally; output is always NUL-terminated.
inline void expand_worker(const char *tmpl, const char *host, const char *board, const char *mac4, char *out,
                          size_t cap)
{
    if (!cap) return;
    if (!tmpl) { out[0] = 0; return; }
    size_t pos = 0;
    auto put = [&](const char *s) {
        if (!s) return;
        while (*s && pos + 1 < cap) out[pos++] = *s++;
    };
    for (const char *p = tmpl; *p && pos + 1 < cap;) {
        if (*p == '{') {
            if (strncmp(p, "{host}", 6) == 0) { put(host); p += 6; continue; }
            if (strncmp(p, "{board}", 7) == 0) { put(board); p += 7; continue; }
            if (strncmp(p, "{mac4}", 6) == 0) { put(mac4); p += 6; continue; }
        }
        out[pos++] = *p++;
    }
    out[pos] = 0;
}

} // namespace settings_codec
