#include "solar.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "core/board.h"
#include "core/boost.h"
#include "core/gates.h"
#include "core/incidents.h"
#include "core/json_util.h"
#include "core/settings.h"
#include "core/state.h"
#include "net/http_util.h"
#include "net/wifi.h"

static const char *TAG = "solar";

#define POLL_S 30
#define STALE_S 600       // no reading this long: back to normal mining
#define MIN_SWITCH_S 300  // at least this long between full and low
#define BODY_MAX (16 * 1024)

static TaskHandle_t s_task;
static float s_export = NAN;   // W sent to the grid (negative: drawn from it)
static float s_avail = NAN;    // export plus what the miner draws now
static uint32_t s_read_s = 0;  // uptime of the last good reading
static volatile bool s_low = false;
static char s_err[64] = "";

// the surplus that counts as enough: the user's figure, else the board's power limit
static float full_w()
{
    const uint16_t w = settings::get().solar_full_w;
    return w ? (float) w : gates::max_power();
}

// Where each known device keeps its watts. `inverter`: the figure is what the
// panels make, not what goes to the grid. `import_pos`: a meter that counts what
// the house draws as positive.
struct Source {
    const char *url, *path, *path2;  // path2: the second input to add, or another place to look
    bool add, inverter, import_pos;
};
static const Source SOURCES[] = {
    {},                                                                                       // 0 URL
    {"%s%s:8050/getOutputData", "data.p1", "data.p2", true, true, false},                     // 1 APsystems EZ1
    {"%s%s/api/livedata/status", "total.Power.v", nullptr, false, true, false},               // 2 OpenDTU
    {"%s%s/api/inverter/id/0", "ch.0.2", nullptr, false, true, false},                        // 3 AhoyDTU
    {"%s%s/status", "total_power", "emeters.0.power", false, false, true},                    // 4 Shelly 3EM, EM
    {"%s%s/rpc/EM.GetStatus?id=0", "total_act_power", nullptr, false, false, true},           // 5 Shelly Pro 3EM
    {"%s%s/solar_api/v1/GetPowerFlowRealtimeData.fcgi", "Body.Data.Site.P_Grid", nullptr, false, false, true},  // 6 Fronius
    {"%s%s/api/states/%s", "state", nullptr, false, false, false},                            // 7 Home Assistant
};
#define N_SOURCES (sizeof(SOURCES) / sizeof(SOURCES[0]))
#define NIGHT_S (18 * 3600)  // an inverter that answered this recently is asleep, not misconfigured

static const Source &source()
{
    const uint8_t t = settings::get().solar_type;
    return SOURCES[t < N_SOURCES ? t : 0];
}

static bool configured(const Settings &c)
{
    if (!c.solar_type) return c.solar_url[0];
    return c.solar_host[0] && (c.solar_type != 7 || c.solar_path[0]);
}

static void build_url(uint8_t type, const char *host, const char *custom_url, const char *path, char *out, size_t out_len)
{
    const Source &src = SOURCES[type < N_SOURCES ? type : 0];
    if (!type) {
        snprintf(out, out_len, "%s", custom_url ? custom_url : "");
        return;
    }
    const char *h = host ? host : "";
    const char *pre = strstr(h, "://") ? "" : "http://";
    // APsystems EZ1 defaults to :8050, but don't append :8050 if the host already includes a port
    if (type == 1) {
        const char *after_scheme = strstr(h, "://");
        const char *host_part = after_scheme ? after_scheme + 3 : h;
        if (strchr(host_part, ':')) {
            snprintf(out, out_len, "%s%s/getOutputData", pre, h);
            return;
        }
    }
    snprintf(out, out_len, src.url, pre, h, path ? path : "");
}

static bool extract_watts(uint8_t type, const char *custom_path, bool custom_invert, const char *body, float *out_w,
                          char *err, size_t err_len)
{
    const Source &src = SOURCES[type < N_SOURCES ? type : 0];
    const char *path = type ? src.path : (custom_path ? custom_path : "");
    cJSON *j = json_parse(body);
    if (!j) {
        snprintf(err, err_len, "Invalid JSON response");
        return false;
    }
    float v = json_number(json_walk(j, path));
    if (src.path2) {
        const float v2 = json_number(json_walk(j, src.path2));
        if (src.add) {
            if (isnan(v)) v = v2;
            else if (!isnan(v2)) v += v2;
        } else if (isnan(v)) {
            v = v2;
        }
    }
    if (type == 7) {
        cJSON *u = json_walk(j, "attributes.unit_of_measurement");
        if (cJSON_IsString(u) && !strcmp(u->valuestring, "kW")) v *= 1000;
    }
    cJSON_Delete(j);
    if (isnan(v)) {
        snprintf(err, err_len, "No number at \"%.40s\"", path);
        return false;
    }
    const bool invert = type == 0 || type == 7 ? custom_invert : src.import_pos;
    *out_w = invert ? -v : v;
    return true;
}

static bool fetch(http::Session &hs, const Settings &c)
{
    static uint32_t s_answered_s = 0;  // when this inverter last answered
    static uint32_t s_who = 0;         // which one that was
    const Source &src = source();
    char url[256];
    build_url(c.solar_type, c.solar_host, c.solar_url, c.solar_path, url, sizeof(url));
    uint32_t who = 5381;
    for (const char *p = url; *p; p++) who = who * 33 + (uint8_t) *p;
    if (who != s_who) { s_who = who; s_answered_s = 0; hs.reset(); }

    char *body = hs.get(url, BODY_MAX, 8000, true, c.solar_type == 7 ? c.solar_token : nullptr);
    if (!body) {
        // these inverters run off the panels and are simply gone at night. Counting
        // that as 0 W needs a sign that it is night, or a wrong address would keep
        // the miner off for good.
        const WeatherState &w = g_state.weather;
        const bool night = w.valid && !w.is_day;
        const bool asleep = s_answered_s && g_state.uptime_s - s_answered_s < NIGHT_S;
        if (src.inverter && (night || asleep)) {
            s_export = 0;
            return true;
        }
        snprintf(s_err, sizeof(s_err), c.solar_type == 7 ? "Home Assistant refused the token or didn't answer" : "It didn't answer");
        return false;
    }
    float out_w = NAN;
    bool ok = extract_watts(c.solar_type, c.solar_path, c.solar_invert, body, &out_w, s_err, sizeof(s_err));
    free(body);
    if (!ok) return false;
    s_answered_s = g_state.uptime_s ? g_state.uptime_s : 1;
    s_export = out_w;
    return true;
}

static void solar_task(void *)
{
    uint32_t switched_s = 0;
    http::Session hs;
    while (true) {
        const Settings &c = settings::get();
        if (!c.solar_on || !configured(c)) {
            hs.reset();
            s_low = false;
            s_export = s_avail = NAN;
            s_read_s = 0;
            s_err[0] = 0;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (!wifi::connected()) {
            hs.reset();
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000));
            continue;
        }
        const uint32_t up = g_state.uptime_s;
        if (fetch(hs, c)) {
            s_read_s = up ? up : 1;
            s_err[0] = 0;
        } else {
            ESP_LOGW(TAG, "%s", s_err);
        }
        const bool fresh = s_read_s && up - s_read_s < STALE_S;
        if (!fresh) s_export = NAN;
        // the meter already counts what the miner draws: add it back to get what
        // would be there for it
        const float draw = board::is_powered() && !isnan(g_state.pin) ? g_state.pin : 0;
        // (an inverter only knows what the panels make: the house comes off that)
        s_avail = !fresh ? NAN : source().inverter ? fmaxf(0, s_export - c.solar_base_w) : s_export + draw;
        const float full = full_w();
        const bool want_low = fresh && (s_low ? s_avail < full : s_avail < full * 0.9f);  // 10 % hysteresis
        if (want_low != s_low && (!switched_s || up - switched_s >= MIN_SWITCH_S)) {
            s_low = want_low;
            switched_s = up;
            ESP_LOGW(TAG, "%.0f W surplus for a %.0f W miner: %s", s_avail, full,
                     want_low ? (c.solar_low_pct ? "reduced clock" : "chips off") : "full power");
            if (want_low)
                incidents::add(incidents::Pause, "Solar: %.0f W surplus, %s", s_avail,
                               c.solar_low_pct ? "reduced clock" : "chips off");
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(POLL_S * 1000));
    }
}

namespace solar {

void start()
{
    // PSRAM stack: HTTP only, no flash writes (the monitor writes the History)
    xTaskCreatePinnedToCoreWithCaps(solar_task, "solar", 8192, NULL, 2, &s_task, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}

void refresh_now()
{
    if (s_task) xTaskNotifyGive(s_task);
}

uint8_t clock_pct()
{
    const Settings &c = settings::get();
    if (!c.solar_on || !s_low || !c.solar_low_pct || boost::active()) return 100;
    return c.solar_low_pct < 30 ? 30 : c.solar_low_pct > 100 ? 100 : c.solar_low_pct;
}

bool want_pause()
{
    const Settings &c = settings::get();
    return c.solar_on && s_low && !c.solar_low_pct && !boost::active();
}

float export_w() { return s_export; }

bool test(uint8_t type, const char *host, const char *url_in, const char *path, const char *token, bool invert,
          float *out_w, char *err, size_t err_len)
{
    if (type >= N_SOURCES) type = 0;
    if (!type && (!url_in || !url_in[0])) {
        snprintf(err, err_len, "No solar URL provided");
        return false;
    }
    if (type && (!host || !host[0])) {
        snprintf(err, err_len, "No solar device address provided");
        return false;
    }
    if (type == 7 && (!path || !path[0])) {
        snprintf(err, err_len, "No Home Assistant entity provided");
        return false;
    }
    char url[256];
    build_url(type, host, url_in, path, url, sizeof(url));
    const char *bearer = (type == 7 && token && token[0]) ? token : nullptr;
    char *body = http::get(url, BODY_MAX, 8000, true, bearer);
    if (!body) {
        snprintf(err, err_len, type == 7 ? "Home Assistant refused the token or didn't answer" : "The URL didn't answer");
        return false;
    }
    bool ok = extract_watts(type, path, invert, body, out_w, err, err_len);
    free(body);
    return ok;
}

cJSON *json()
{
    const Settings &c = settings::get();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "on", c.solar_on);
    cJSON_AddNumberToObject(r, "type", c.solar_type);
    cJSON_AddBoolToObject(r, "inverter", source().inverter);  // "export" is then what the panels make
    if (!isnan(s_export)) cJSON_AddNumberToObject(r, "export", roundf(s_export));
    if (!isnan(s_avail)) cJSON_AddNumberToObject(r, "available", roundf(s_avail));
    cJSON_AddNumberToObject(r, "full", roundf(full_w()));
    cJSON_AddStringToObject(r, "state", !c.solar_on ? "off" : !s_low ? "full" : c.solar_low_pct ? "reduced" : "paused");
    cJSON_AddNumberToObject(r, "age", s_read_s ? (double) (g_state.uptime_s - s_read_s) : -1.0);
    cJSON_AddStringToObject(r, "error", s_err);
    return r;
}

}
