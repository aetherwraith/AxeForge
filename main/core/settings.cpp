#include "settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "core/board_config.h"
#include "core/json_util.h"  // depth-limited parse for untrusted JSON
#include "core/settings_schema.h"
#include "core/state.h"
#include "net/weather.h"

static const char *TAG = "settings";
static Settings s_settings;
// Guards the pool usernames, which the web server rewrites while the job task
// reads them for the payout check. Held only for the copy itself.
static portMUX_TYPE s_user_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_save_lock = nullptr;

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

static void *cfg_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

static void load_legacy(nvs_handle_t h, Settings &s)
{
    uint8_t *base = reinterpret_cast<uint8_t *>(&s);
    for (const settings_codec::Field &f : settings_codec::FIELDS) {
        uint8_t *dst = base + f.offset;
        if (strcmp(f.key, "updsrc") == 0 && s.update_url[0]) s.update_src = 3;
        switch (f.type) {
        case settings_codec::F_STR:
            get_str(h, f.key, reinterpret_cast<char *>(dst), f.size);
            break;
        case settings_codec::F_BOOL: {
            uint8_t v = 0;
            if (nvs_get_u8(h, f.key, &v) == ESP_OK) {
                bool b = v != 0;
                memcpy(dst, &b, sizeof(bool));
            }
            break;
        }
        case settings_codec::F_U8: {
            uint8_t v = 0;
            if (nvs_get_u8(h, f.key, &v) == ESP_OK) dst[0] = v;
            break;
        }
        case settings_codec::F_I8: {
            int8_t v = 0;
            if (nvs_get_i8(h, f.key, &v) == ESP_OK) memcpy(dst, &v, 1);
            break;
        }
        case settings_codec::F_U16: {
            uint16_t v = 0;
            if (nvs_get_u16(h, f.key, &v) == ESP_OK) memcpy(dst, &v, 2);
            break;
        }
        case settings_codec::F_U32:
        case settings_codec::F_FLOAT: {
            uint32_t v = 0;
            if (nvs_get_u32(h, f.key, &v) == ESP_OK) memcpy(dst, &v, 4);
            break;
        }
        case settings_codec::F_BLOB: {
            size_t n = f.size;
            if (nvs_get_blob(h, f.key, dst, &n) != ESP_OK || n != f.size) memset(dst, 0, f.size);
            break;
        }
        }
    }
    s.pool_mode = ((uint8_t) s.pool_mode) ? PoolMode::Failover : PoolMode::Split;

    size_t len = 0;
    if (nvs_get_str(h, "pools", NULL, &len) == ESP_OK && len > 1) {
        char *json = (char *) cfg_alloc(len);
        if (json) {
            if (nvs_get_str(h, "pools", json, &len) == ESP_OK) settings::pools_from_json(json);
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
    char raw[sizeof(PoolCfg::user)];
    portENTER_CRITICAL(&s_user_mux);
    strncpy(raw, s_settings.pools[pool].user, sizeof(raw) - 1);
    portEXIT_CRITICAL(&s_user_mux);
    raw[sizeof(raw) - 1] = 0;

    if (!strchr(raw, '{')) {
        strncpy(out, raw, len - 1);
        out[len - 1] = 0;
        return;
    }
    static char s_mac4[5] = "";
    if (!s_mac4[0]) {
        uint8_t mac[6] = {};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(s_mac4, sizeof(s_mac4), "%02x%02x", mac[4], mac[5]);
    }
    const char *host = g_state.hostname[0] ? g_state.hostname
                       : (s_settings.hostname[0] ? s_settings.hostname : AF_BOARD_ID);
    settings_codec::expand_worker(raw, host, AF_BOARD_ID, s_mac4, out, len);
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
    if (!s_save_lock) s_save_lock = xSemaphoreCreateMutex();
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

    bool loaded_v2 = false;
    size_t v2_len = 0;
    if (nvs_get_blob(h, "cfg_v2", NULL, &v2_len) == ESP_OK && v2_len >= 8 && v2_len <= 8192) {
        uint8_t *buf = (uint8_t *) cfg_alloc(v2_len);
        if (buf && nvs_get_blob(h, "cfg_v2", buf, &v2_len) == ESP_OK) {
            loaded_v2 = settings_codec::decode(buf, v2_len, s, [](const char *pj, size_t plen) {
                char *z = (char *) cfg_alloc(plen + 1);
                if (!z) return;
                memcpy(z, pj, plen);
                z[plen] = 0;
                pools_from_json(z);
                free(z);
            });
            if (!loaded_v2) ESP_LOGW(TAG, "cfg_v2 CRC/framing invalid, falling back to legacy NVS keys");
        }
        free(buf);
    }

    uint8_t nev_fixed = 0;
    if (!loaded_v2) {
        load_legacy(h, s);
        nvs_get_u8(h, "nevfix", &nev_fixed);
    }
    nvs_close(h);

    if (!loaded_v2) {
        // #91, once: turn all notification events back on if a channel was set with 0 events
        if (!nev_fixed && s.notify_events == 0 && (s.discord_url[0] || (s.tg_token[0] && s.tg_chat[0]))) {
            s.notify_events = 0x3f;
            ESP_LOGW(TAG, "notifications: every event was off with a channel set up, turned them back on");
        }
        ESP_LOGI(TAG, "migrated legacy NVS settings to atomic cfg_v2 blob");
        save();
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
    char *pools = pools_to_json();
    const size_t cap = 4096 + (pools ? strlen(pools) : 0);
    uint8_t *buf = (uint8_t *) cfg_alloc(cap);
    size_t len = buf ? settings_codec::encode(s_settings, pools, buf, cap) : 0;
    free(pools);
    if (!len) {
        ESP_LOGE(TAG, "cfg_v2 encode failed (cap %u)", (unsigned) cap);
        free(buf);
        if (s_save_lock) xSemaphoreGive(s_save_lock);
        return;
    }
    nvs_handle_t h;
    if (nvs_open("axeforge", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed");
        free(buf);
        if (s_save_lock) xSemaphoreGive(s_save_lock);
        return;
    }
    esp_err_t we = nvs_set_blob(h, "cfg_v2", buf, len);
    esp_err_t ce = (we == ESP_OK) ? nvs_commit(h) : we;
    if (ce != ESP_OK) ESP_LOGE(TAG, "cfg_v2 save failed (%u B): %s", (unsigned) len, esp_err_to_name(ce));
    nvs_close(h);
    free(buf);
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
