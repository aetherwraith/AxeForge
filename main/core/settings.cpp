#include "settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "core/board_config.h"
#include "core/json_util.h"  // depth-limited parse for untrusted JSON
#include "core/state.h"
#include "net/weather.h"

static const char *TAG = "settings";
static Settings s_settings;
// Guards the pool usernames, which the web server rewrites while the job task
// reads them for the payout check. Held only for the copy itself.
static portMUX_TYPE s_user_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_save_lock = nullptr;

// Erase optional empty strings instead of storing "" (saves 2 NVS entries each).
static void set_opt_str(nvs_handle_t h, const char *key, const char *val)
{
    if (val && val[0]) nvs_set_str(h, key, val);
    else nvs_erase_key(h, key);
}

static void get_str(nvs_handle_t h, const char *key, char *dst, size_t len)
{
    size_t n = len;
    nvs_get_str(h, key, dst, &n);  // keeps the default on error
}

static void get_u16(nvs_handle_t h, const char *key, uint16_t &dst)
{
    uint16_t v;
    if (nvs_get_u16(h, key, &v) == ESP_OK) dst = v;
}

static void get_i8(nvs_handle_t h, const char *key, int8_t &dst)
{
    int8_t v;
    if (nvs_get_i8(h, key, &v) == ESP_OK) dst = v;
}

static void get_float(nvs_handle_t h, const char *key, float &dst)
{
    uint32_t v;
    if (nvs_get_u32(h, key, &v) == ESP_OK) memcpy(&dst, &v, 4);
}

static void set_float(nvs_handle_t h, const char *key, float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    nvs_set_u32(h, key, v);
}

static void get_bool(nvs_handle_t h, const char *key, bool &dst)
{
    uint8_t v;
    if (nvs_get_u8(h, key, &v) == ESP_OK) dst = v;
}

static void get_u8(nvs_handle_t h, const char *key, uint8_t &dst)
{
    uint8_t v;
    if (nvs_get_u8(h, key, &v) == ESP_OK) dst = v;
}

namespace settings {

Settings &get() { return s_settings; }

uint8_t active_theme()
{
    if (!s_settings.auto_theme || !g_state.time_synced) return s_settings.theme;
    struct tm t;
    if (!weather::local_time(&t)) return s_settings.theme;
    if (t.tm_hour >= 7 && t.tm_hour < 19) return 1;  // Paper
    return s_settings.theme == 1 ? 0 : s_settings.theme;
}

void pool_user(int pool, char *out, size_t len)
{
    if (!len) return;
    if (pool < 0 || pool >= AF_MAX_POOLS) {
        out[0] = 0;
        return;
    }
    portENTER_CRITICAL(&s_user_mux);
    strncpy(out, s_settings.pools[pool].user, len - 1);
    portEXIT_CRITICAL(&s_user_mux);
    out[len - 1] = 0;
}

char *pools_to_json()
{
    cJSON *a = cJSON_CreateArray();
    for (const PoolCfg &p : s_settings.pools) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "enabled", p.enabled);
        cJSON_AddStringToObject(o, "url", p.url);
        cJSON_AddNumberToObject(o, "port", p.port);
        cJSON_AddStringToObject(o, "user", p.user);
        cJSON_AddStringToObject(o, "pass", p.pass);
        cJSON_AddNumberToObject(o, "proto", (int) p.proto);
        cJSON_AddNumberToObject(o, "weight", p.weight);
        cJSON_AddStringToObject(o, "sv2key", p.sv2_key);
        cJSON_AddNumberToObject(o, "sdiff", p.suggest_diff);
        cJSON_AddItemToArray(a, o);
    }
    char *out = cJSON_PrintUnformatted(a);
    cJSON_Delete(a);
    return out;
}

void pools_from_json(const char *json)
{
    cJSON *a = json_parse(json);
    if (!cJSON_IsArray(a)) {
        cJSON_Delete(a);
        return;
    }
    for (int i = 0; i < AF_MAX_POOLS; i++) {
        cJSON *o = cJSON_GetArrayItem(a, i);
        if (!o) break;
        PoolCfg &p = s_settings.pools[i];
        cJSON *v;
        if ((v = cJSON_GetObjectItem(o, "enabled"))) p.enabled = cJSON_IsTrue(v);
        json_str(o, "url", p.url, sizeof(p.url));
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(o, "port"))) p.port = (uint16_t) v->valueint;
        char user[sizeof(p.user)];
        strcpy(user, p.user);
        json_str(o, "user", user, sizeof(user));
        portENTER_CRITICAL(&s_user_mux);
        memcpy(p.user, user, sizeof(user));
        portEXIT_CRITICAL(&s_user_mux);
        json_str(o, "pass", p.pass, sizeof(p.pass));
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(o, "proto")) && v->valueint >= 0 && v->valueint <= 2)
            p.proto = (PoolProto) v->valueint;
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(o, "weight")))
            p.weight = (uint8_t) (v->valueint < 0 ? 0 : v->valueint > 100 ? 100 : v->valueint);
        json_str(o, "sv2key", p.sv2_key, sizeof(p.sv2_key));
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(o, "sdiff")))
            p.suggest_diff = v->valuedouble < 0 ? 0 : (uint32_t) v->valuedouble;
    }
    cJSON_Delete(a);
}

#if AF_KEEP_STOCK_NVS
// First boot after switching from AxeOS / the NerdQAxe stock firmware: take over its Wi-Fi, pools and
// clock settings (read-only, the "main" namespace is left untouched) so the
// miner comes back on the same network instead of opening a setup AP.
static bool import_axeos(Settings &s)
{
    nvs_handle_t h;
    if (nvs_open("main", NVS_READONLY, &h) != ESP_OK) return false;
    get_str(h, "wifissid", s.wifi_ssid, sizeof(s.wifi_ssid));
    get_str(h, "wifipass", s.wifi_pass, sizeof(s.wifi_pass));
    bool got_wifi = s.wifi_ssid[0] != 0;

    PoolCfg &p = s.pools[0];
    char url[sizeof(p.url)] = "";
    get_str(h, "stratumurl", url, sizeof(url));
    if (url[0]) {
        strcpy(p.url, url);
        p.enabled = true;
        p.proto = PoolProto::V1;
        get_u16(h, "stratumport", p.port);
        get_str(h, "stratumuser", p.user, sizeof(p.user));
        get_str(h, "stratumpass", p.pass, sizeof(p.pass));
    }
    PoolCfg &fb = s.pools[1];
    url[0] = 0;
    get_str(h, "fbstratumurl", url, sizeof(url));
    if (url[0]) {
        strcpy(fb.url, url);
        fb.enabled = true;
        fb.proto = PoolProto::V1;
        get_u16(h, "fbstratumport", fb.port);
        get_str(h, "fbstratumuser", fb.user, sizeof(fb.user));
        get_str(h, "fbstratumpass", fb.pass, sizeof(fb.pass));
        s.pool_mode = PoolMode::Failover;  // AxeOS treats it as a fallback, not a split
    }
    char f[16] = "";
    get_str(h, "asicfrequency_f", f, sizeof(f));  // AxeOS stores it as a string
    if (atof(f) > 0) s.freq_mhz = (uint16_t) atof(f);
    else get_u16(h, "asicfrequency", s.freq_mhz);  // ESP-Miner-NerdQAxePlus: a number
    get_u16(h, "asicvoltage", s.core_mv);
    nvs_close(h);
    ESP_LOGW(TAG, "imported AxeOS settings: wifi '%s', pool %s:%u, %u MHz @ %u mV", s.wifi_ssid, p.url, p.port,
             s.freq_mhz, s.core_mv);
    return got_wifi;
}
#endif

void load()
{
    nvs_handle_t h;
    Settings &s = s_settings;
    // sensible default so a fresh device has one pool slot ready to fill in
    strcpy(s.pools[0].url, "public-pool.io");
    s.pools[0].port = 21496;
    s.pools[0].enabled = true;
    // the board's stock point and screen, from its boards/<id>.toml
    s.freq_mhz = AF_STOCK_FREQ_MHZ;
    s.core_mv = AF_STOCK_MV;
    s.display_type = AF_STOCK_DISPLAY;
    s.rotate_180 = AF_STOCK_ROTATE_180;
#ifdef AF_STOCK_FAN_MIN_PCT
    s.fan_min_pct = AF_STOCK_FAN_MIN_PCT;
#endif

    if (nvs_open("axeforge", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "no saved settings, using defaults");
#if AF_KEEP_STOCK_NVS
        if (import_axeos(s)) save();
#endif
        return;
    }
    get_str(h, "ssid", s.wifi_ssid, sizeof(s.wifi_ssid));
    get_str(h, "wpass", s.wifi_pass, sizeof(s.wifi_pass));
    get_bool(h, "wtrial", s.wifi_trial);
    get_str(h, "ssidold", s.wifi_old_ssid, sizeof(s.wifi_old_ssid));
    get_str(h, "wpassold", s.wifi_old_pass, sizeof(s.wifi_old_pass));
    get_str(h, "ipwifi", s.ip_wifi, sizeof(s.ip_wifi));
    get_str(h, "ipeth", s.ip_eth, sizeof(s.ip_eth));
    get_str(h, "ipmask", s.ip_mask, sizeof(s.ip_mask));
    get_str(h, "ipgw", s.ip_gw, sizeof(s.ip_gw));
    get_str(h, "ipdns", s.ip_dns, sizeof(s.ip_dns));
    get_str(h, "host", s.hostname, sizeof(s.hostname));

    size_t len = 0;
    if (nvs_get_str(h, "pools", NULL, &len) == ESP_OK && len > 1) {
        char *json = (char *) malloc(len);
        if (json) {
            if (nvs_get_str(h, "pools", json, &len) == ESP_OK) pools_from_json(json);
            free(json);
        }
    } else {
        // migrate the single-pool settings from earlier versions
        PoolCfg &p = s.pools[0];
        get_str(h, "purl", p.url, sizeof(p.url));
        get_u16(h, "pport", p.port);
        get_str(h, "puser", p.user, sizeof(p.user));
        get_str(h, "ppass", p.pass, sizeof(p.pass));
    }
    uint8_t mode = (uint8_t) s.pool_mode;
    get_u8(h, "pmode", mode);
    s.pool_mode = mode ? PoolMode::Failover : PoolMode::Split;

    get_bool(h, "chipwork", s.chip_workers);
    get_u16(h, "freq", s.freq_mhz);
    get_u16(h, "mv", s.core_mv);
    get_bool(h, "atune", s.autotune);
    get_u16(h, "tfreq", s.tuned_freq);
    get_u16(h, "tmv", s.tuned_mv);
    get_u8(h, "tgoal", s.tune_goal);
    get_bool(h, "oc", s.overclock);
    get_u16(h, "pcap", s.power_cap_w);
    get_u8(h, "tchipc", s.tuner_chip_c);
    get_u8(h, "tvrc", s.tuner_vr_c);
    get_bool(h, "chiptune", s.chip_tune);
    {
        size_t n = sizeof(s.chip_off);
        if (nvs_get_blob(h, "chipoff", s.chip_off, &n) != ESP_OK || n != sizeof(s.chip_off))
            memset(s.chip_off, 0, sizeof(s.chip_off));
    }
    get_u8(h, "fantgt", s.fan_target_c);
    get_u8(h, "fanmin", s.fan_min_pct);
    get_u8(h, "fmode0", s.fan_mode[0]);
    get_u8(h, "fmode1", s.fan_mode[1]);
    get_u8(h, "fman0", s.fan_manual[0]);
    get_u8(h, "fman1", s.fan_manual[1]);
    get_u8(h, "theme", s.theme);
    get_bool(h, "autothm", s.auto_theme);
    get_u8(h, "tiles", s.tiles);
    get_u8(h, "bright", s.brightness);
    get_u8(h, "scroff", s.screen_off_min);
    get_u8(h, "scrdim", s.screen_dim_pct);
    get_u8(h, "disptype", s.display_type);
    get_str(h, "pages", s.pages, sizeof(s.pages));
    get_u8(h, "defpage", s.default_page);
    get_u8(h, "rotate", s.page_rotate_s);
    get_bool(h, "rot180", s.rotate_180);
    get_str(h, "city", s.city, sizeof(s.city));
    get_float(h, "lat", s.lat);
    get_float(h, "lon", s.lon);
    get_bool(h, "fahr", s.fahrenheit);
    get_bool(h, "h24", s.clock_24h);
    get_bool(h, "mempool", s.mempool_on);
    get_str(h, "mpurl", s.mempool_url, sizeof(s.mempool_url));
    get_u8(h, "paymode", s.payout_mode);
    get_u8(h, "payfee", s.payout_max_fee);
    get_u16(h, "jobms", s.job_ms);
    nvs_get_u32(h, "vrhz", &s.vr_hz);
    get_str(h, "discord", s.discord_url, sizeof(s.discord_url));
    get_str(h, "tgtoken", s.tg_token, sizeof(s.tg_token));
    get_str(h, "tgchat", s.tg_chat, sizeof(s.tg_chat));
    get_u8(h, "notify", s.notify_events);
    get_bool(h, "bap", s.bap_on);
    get_bool(h, "blesetup", s.ble_setup);
    get_bool(h, "ethonly", s.eth_only);
    get_bool(h, "otaguard", s.ota_guard);
    get_bool(h, "autoupd", s.auto_update);
    get_bool(h, "priceon", s.price_on);
    get_u8(h, "pricesrc", s.price_src);
    get_str(h, "pricezone", s.price_zone, sizeof(s.price_zone));
    get_str(h, "priceurl", s.price_url, sizeof(s.price_url));
    get_str(h, "pricepath", s.price_path, sizeof(s.price_path));
    get_float(h, "pricemax", s.price_max);
    get_float(h, "eprice", s.energy_price);
    get_str(h, "currency", s.currency, sizeof(s.currency));
    get_u8(h, "ffl0", s.fan_floor_pct[0]);
    get_u8(h, "ffl1", s.fan_floor_pct[1]);
    get_bool(h, "quietsh", s.quiet_shares);
    get_u8(h, "cerrwarn", s.chip_err_warn_pct);
    get_str(h, "apitok", s.api_token, sizeof(s.api_token));
    get_bool(h, "quieton", s.quiet_on);
    get_u8(h, "quietfrom", s.quiet_from);
    get_u8(h, "quietto", s.quiet_to);
    get_u8(h, "quietclk", s.quiet_clock_pct);
    get_u8(h, "quietfan", s.quiet_fan_pct);
    get_u8(h, "quietscr", s.quiet_screen_pct);
    get_u8(h, "rephour", s.report_hour);
    get_bool(h, "solaron", s.solar_on);
    get_u8(h, "solartype", s.solar_type);
    get_str(h, "solarhost", s.solar_host, sizeof(s.solar_host));
    get_str(h, "solartok", s.solar_token, sizeof(s.solar_token));
    get_u16(h, "solarbase", s.solar_base_w);
    get_str(h, "solarurl", s.solar_url, sizeof(s.solar_url));
    get_str(h, "solarpath", s.solar_path, sizeof(s.solar_path));
    get_bool(h, "solarinv", s.solar_invert);
    get_u16(h, "solarfull", s.solar_full_w);
    get_u8(h, "solarlow", s.solar_low_pct);
    get_bool(h, "heateron", s.heater_on);
    get_i8(h, "heatcold", s.heater_cold_c);
    get_i8(h, "heatwarm", s.heater_warm_c);
    get_u8(h, "heateco", s.heater_eco_pct);
    get_bool(h, "poolauto", s.pool_auto);
    get_bool(h, "sproxy", s.stratum_proxy);
    get_u16(h, "fleetw", s.fleet_budget_w);
    get_u8(h, "fleetc", s.fleet_temp_c);
    get_u16(h, "mpfee", s.mempool_fee_alert);
    get_str(h, "mppool", s.mempool_pool_alert, sizeof(s.mempool_pool_alert));
    get_bool(h, "mqtton", s.mqtt_on);
    get_str(h, "mqtturi", s.mqtt_uri, sizeof(s.mqtt_uri));
    get_str(h, "mqttuser", s.mqtt_user, sizeof(s.mqtt_user));
    get_str(h, "mqttpass", s.mqtt_pass, sizeof(s.mqtt_pass));
    get_str(h, "mqttpre", s.mqtt_prefix, sizeof(s.mqtt_prefix));
    get_str(h, "updurl", s.update_url, sizeof(s.update_url));
    if (s.update_url[0]) s.update_src = 3;  // set before there was a choice
    get_u8(h, "updsrc", s.update_src);
    get_bool(h, "updbeta", s.update_beta);
    get_bool(h, "plugon", s.plug_on);
    get_u8(h, "plugtype", s.plug_type);
    get_str(h, "plughost", s.plug_host, sizeof(s.plug_host));
    get_str(h, "plugpath", s.plug_path, sizeof(s.plug_path));
    get_float(h, "plugratio", s.plug_ratio);
    get_bool(h, "schedon", s.sched_on);
    get_str(h, "sched", s.sched, sizeof(s.sched));
    get_u8(h, "schedeco", s.sched_eco_pct);
    get_str(h, "fcurve", s.fan_curve, sizeof(s.fan_curve));
    get_str(h, "lang", s.lang, sizeof(s.lang));
    get_bool(h, "poolsmart", s.pool_smart);
    get_u8(h, "poolrej", s.pool_rej_pct);
    get_u16(h, "poolslow", s.pool_slow_ms);
    uint8_t nev_fixed = 0;
    nvs_get_u8(h, "nevfix", &nev_fixed);
    nvs_close(h);

    // #91, once: on 1.4.9/1.4.10 in the DTV theme the web UI never drew the event
    // switches, so saving the notification card stored "no events" and only the
    // test message (which ignores them) got through. A channel set up with every
    // event off is that, not a choice: turn them all back on.
    if (!nev_fixed) {
        nvs_handle_t w;
        if (nvs_open("axeforge", NVS_READWRITE, &w) == ESP_OK) {
            if (s.notify_events == 0 && (s.discord_url[0] || (s.tg_token[0] && s.tg_chat[0]))) {
                s.notify_events = 0x3f;
                nvs_set_u8(w, "notify", s.notify_events);
                ESP_LOGW(TAG, "notifications: every event was off with a channel set up, turned them back on");
            }
            nvs_set_u8(w, "nevfix", 1);
            nvs_commit(w);
            nvs_close(w);
        }
    }
}

static volatile bool s_save_pending = false;

void save_later() { s_save_pending = true; }

void flush()
{
    if (!s_save_pending) return;
    s_save_pending = false;
    save();
}

void save()
{
    if (!s_save_lock) s_save_lock = xSemaphoreCreateMutex();
    if (s_save_lock) xSemaphoreTake(s_save_lock, portMAX_DELAY);
    nvs_handle_t h;
    if (nvs_open("axeforge", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed");
        if (s_save_lock) xSemaphoreGive(s_save_lock);
        return;
    }
    const Settings &s = s_settings;
    nvs_set_str(h, "ssid", s.wifi_ssid);
    nvs_set_str(h, "wpass", s.wifi_pass);
    nvs_set_u8(h, "wtrial", s.wifi_trial);
    set_opt_str(h, "ssidold", s.wifi_old_ssid);
    set_opt_str(h, "wpassold", s.wifi_old_pass);
    set_opt_str(h, "ipwifi", s.ip_wifi);
    set_opt_str(h, "ipeth", s.ip_eth);
    set_opt_str(h, "ipmask", s.ip_mask);
    set_opt_str(h, "ipgw", s.ip_gw);
    set_opt_str(h, "ipdns", s.ip_dns);
    nvs_set_str(h, "host", s.hostname);
    char *pools = pools_to_json();
    if (pools) {
        nvs_set_str(h, "pools", pools);
        free(pools);
    }
    nvs_set_u8(h, "pmode", (uint8_t) s.pool_mode);
    nvs_set_u8(h, "chipwork", s.chip_workers);
    nvs_set_u16(h, "freq", s.freq_mhz);
    nvs_set_u16(h, "mv", s.core_mv);
    nvs_set_u8(h, "atune", s.autotune);
    nvs_set_u16(h, "tfreq", s.tuned_freq);
    nvs_set_u16(h, "tmv", s.tuned_mv);
    nvs_set_u8(h, "tgoal", s.tune_goal);
    nvs_set_u8(h, "oc", s.overclock);
    nvs_set_u16(h, "pcap", s.power_cap_w);
    nvs_set_u8(h, "tchipc", s.tuner_chip_c);
    nvs_set_u8(h, "tvrc", s.tuner_vr_c);
    nvs_set_u8(h, "chiptune", s.chip_tune);
    nvs_set_blob(h, "chipoff", s.chip_off, sizeof(s.chip_off));
    nvs_set_u8(h, "fantgt", s.fan_target_c);
    nvs_set_u8(h, "fanmin", s.fan_min_pct);
    nvs_set_u8(h, "fmode0", s.fan_mode[0]);
    nvs_set_u8(h, "fmode1", s.fan_mode[1]);
    nvs_set_u8(h, "fman0", s.fan_manual[0]);
    nvs_set_u8(h, "fman1", s.fan_manual[1]);
    nvs_set_u8(h, "theme", s.theme);
    nvs_set_u8(h, "autothm", s.auto_theme);
    nvs_set_u8(h, "tiles", s.tiles);
    nvs_set_u8(h, "bright", s.brightness);
    nvs_set_u8(h, "scroff", s.screen_off_min);
    nvs_set_u8(h, "scrdim", s.screen_dim_pct);
    nvs_set_u8(h, "disptype", s.display_type);
    nvs_set_str(h, "pages", s.pages);
    nvs_set_u8(h, "defpage", s.default_page);
    nvs_set_u8(h, "rotate", s.page_rotate_s);
    nvs_set_u8(h, "rot180", s.rotate_180);
    set_opt_str(h, "city", s.city);
    set_float(h, "lat", s.lat);
    set_float(h, "lon", s.lon);
    nvs_set_u8(h, "fahr", s.fahrenheit);
    nvs_set_u8(h, "h24", s.clock_24h);
    nvs_set_u8(h, "mempool", s.mempool_on);
    nvs_set_str(h, "mpurl", s.mempool_url);
    nvs_set_u8(h, "paymode", s.payout_mode);
    nvs_set_u8(h, "payfee", s.payout_max_fee);
    nvs_set_u16(h, "jobms", s.job_ms);
    nvs_set_u32(h, "vrhz", s.vr_hz);
    set_opt_str(h, "discord", s.discord_url);
    set_opt_str(h, "tgtoken", s.tg_token);
    set_opt_str(h, "tgchat", s.tg_chat);
    nvs_set_u8(h, "notify", s.notify_events);
    nvs_set_u8(h, "bap", s.bap_on);
    nvs_set_u8(h, "blesetup", s.ble_setup);
    nvs_set_u8(h, "ethonly", s.eth_only);
    nvs_set_u8(h, "otaguard", s.ota_guard);
    nvs_set_u8(h, "autoupd", s.auto_update);
    nvs_set_u8(h, "priceon", s.price_on);
    nvs_set_u8(h, "pricesrc", s.price_src);
    nvs_set_str(h, "pricezone", s.price_zone);
    set_opt_str(h, "priceurl", s.price_url);
    set_opt_str(h, "pricepath", s.price_path);
    set_float(h, "pricemax", s.price_max);
    set_float(h, "eprice", s.energy_price);
    nvs_set_str(h, "currency", s.currency);
    nvs_set_u8(h, "ffl0", s.fan_floor_pct[0]);
    nvs_set_u8(h, "ffl1", s.fan_floor_pct[1]);
    nvs_set_u8(h, "quietsh", s.quiet_shares);
    nvs_set_u8(h, "cerrwarn", s.chip_err_warn_pct);
    set_opt_str(h, "apitok", s.api_token);
    nvs_set_u8(h, "quieton", s.quiet_on);
    nvs_set_u8(h, "quietfrom", s.quiet_from);
    nvs_set_u8(h, "quietto", s.quiet_to);
    nvs_set_u8(h, "quietclk", s.quiet_clock_pct);
    nvs_set_u8(h, "quietfan", s.quiet_fan_pct);
    nvs_set_u8(h, "quietscr", s.quiet_screen_pct);
    nvs_set_u8(h, "rephour", s.report_hour);
    nvs_set_u8(h, "solaron", s.solar_on);
    nvs_set_u8(h, "solartype", s.solar_type);
    set_opt_str(h, "solarhost", s.solar_host);
    set_opt_str(h, "solartok", s.solar_token);
    nvs_set_u16(h, "solarbase", s.solar_base_w);
    set_opt_str(h, "solarurl", s.solar_url);
    set_opt_str(h, "solarpath", s.solar_path);
    nvs_set_u8(h, "solarinv", s.solar_invert);
    nvs_set_u16(h, "solarfull", s.solar_full_w);
    nvs_set_u8(h, "solarlow", s.solar_low_pct);
    nvs_set_u8(h, "heateron", s.heater_on);
    nvs_set_i8(h, "heatcold", s.heater_cold_c);
    nvs_set_i8(h, "heatwarm", s.heater_warm_c);
    nvs_set_u8(h, "heateco", s.heater_eco_pct);
    nvs_set_u8(h, "poolauto", s.pool_auto);
    nvs_set_u8(h, "sproxy", s.stratum_proxy);
    nvs_set_u16(h, "fleetw", s.fleet_budget_w);
    nvs_set_u8(h, "fleetc", s.fleet_temp_c);
    nvs_set_u16(h, "mpfee", s.mempool_fee_alert);
    set_opt_str(h, "mppool", s.mempool_pool_alert);
    nvs_set_u8(h, "mqtton", s.mqtt_on);
    set_opt_str(h, "mqtturi", s.mqtt_uri);
    set_opt_str(h, "mqttuser", s.mqtt_user);
    set_opt_str(h, "mqttpass", s.mqtt_pass);
    nvs_set_str(h, "mqttpre", s.mqtt_prefix);
    set_opt_str(h, "updurl", s.update_url);
    nvs_set_u8(h, "updsrc", s.update_src);
    nvs_set_u8(h, "updbeta", s.update_beta);
    nvs_set_u8(h, "plugon", s.plug_on);
    nvs_set_u8(h, "plugtype", s.plug_type);
    set_opt_str(h, "plughost", s.plug_host);
    set_opt_str(h, "plugpath", s.plug_path);
    set_float(h, "plugratio", s.plug_ratio);
    nvs_set_u8(h, "schedon", s.sched_on);
    set_opt_str(h, "sched", s.sched);
    nvs_set_u8(h, "schedeco", s.sched_eco_pct);
    nvs_set_str(h, "fcurve", s.fan_curve);
    nvs_set_str(h, "lang", s.lang);
    nvs_set_u8(h, "poolsmart", s.pool_smart);
    nvs_set_u8(h, "poolrej", s.pool_rej_pct);
    nvs_set_u16(h, "poolslow", s.pool_slow_ms);
    esp_err_t ce = nvs_commit(h);
    if (ce != ESP_OK) ESP_LOGE(TAG, "nvs_commit failed: %s", esp_err_to_name(ce));
    nvs_close(h);
    if (s_save_lock) xSemaphoreGive(s_save_lock);
}

bool valid_hostname(const char *h)
{
    size_t n = strlen(h);
    if (n < 1 || n > 32 || h[0] == '-' || h[n - 1] == '-') return false;
    for (size_t i = 0; i < n; i++) {
        char c = h[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return false;
    }
    return true;
}

void worker_of(const char *user, char *out, size_t len)
{
    const char *dot = strchr(user, '.');
    snprintf(out, len, "%s", dot ? dot + 1 : "");
}

void own_worker(char *out, size_t len)
{
    const Settings &s = s_settings;
    int pick = -1;
    for (int i = 0; i < AF_MAX_POOLS && pick < 0; i++)
        if (s.pools[i].enabled && g_state.pools[i].connected) pick = i;
    for (int i = 0; i < AF_MAX_POOLS && pick < 0; i++)
        if (s.pools[i].enabled && s.pools[i].user[0]) pick = i;
    if (pick < 0) {
        if (len) out[0] = 0;
    } else {
        char user[sizeof(s.pools[pick].user)];
        pool_user(pick, user, sizeof(user));
        worker_of(user, out, len);
    }
}

} // namespace settings
