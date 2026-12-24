#include "plug.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "core/board.h"
#include "core/json_util.h"
#include "core/settings.h"
#include "core/state.h"
#include "net/http_util.h"
#include "net/wifi.h"

static const char *TAG = "plug";

#define POLL_S 10
// a plug that stops answering is asked once a minute: every failed connect is
// logged as an error by ESP-IDF, and would fill the log every 10 s
#define OFFLINE_POLL_S 60
#define OFFLINE_MISSES 3
#define STALE_S 60
#define BODY_MAX (8 * 1024)

static TaskHandle_t s_task;
static float s_w = NAN;
static uint32_t s_read_s = 0;
static char s_err[64] = "";

// the address and where the watts sit, per plug type
static void where(const Settings &c, char *url, size_t n, const char **path)
{
    const char *h = c.plug_host;
    // a bare host gets http://; one typed with a scheme keeps it
    const char *pre = strstr(h, "://") ? "" : "http://";
    switch (c.plug_type) {
    case 0: snprintf(url, n, "%s%s/rpc/Switch.GetStatus?id=0", pre, h); *path = "apower"; break;
    case 1: snprintf(url, n, "%s%s/status", pre, h); *path = "meters.0.power"; break;
    case 2: snprintf(url, n, "%s%s/cm?cmnd=Status%%208", pre, h); *path = "StatusSNS.ENERGY.Power"; break;
    default: snprintf(url, n, "%s%s", pre, h); *path = c.plug_path; break;
    }
}

// Wall watts per watt the miner measures itself: what the power supply loses, and
// how far the miner's own sensor is off. Only from steady mining, since the two
// readings are seconds apart.
static float s_ratio = 0;         // running average, 0 = none yet
static int s_samples = 0;
static uint32_t s_key = 0;        // the plug it was learned on

static uint32_t plug_key(const Settings &c)
{
    uint32_t h = 5381 + c.plug_type;
    for (const char *p = c.plug_host; *p; p++) h = h * 33 + (uint8_t) *p;
    return h;
}

static void learn(float wall_w)
{
    static float last_pin = 0;
    const float pin = g_state.pin;
    const bool steady = board::is_powered() && g_state.status == SysStatus::Mining && pin > 5 && fabsf(pin - last_pin) < pin * 0.03f;
    last_pin = pin;
    if (!steady) return;
    const float r = wall_w / pin;
    if (r < 0.8f || r > 2.0f) return;  // something else is on that plug, or it isn't this miner's
    s_ratio = s_ratio > 0 ? s_ratio + (r - s_ratio) * 0.05f : r;
    if (s_samples < 10000) s_samples++;
}

static void plug_task(void *)
{
    int misses = 0;
    http::Session hs;
    char last_url[160] = "";
    s_ratio = settings::get().plug_ratio;
    s_key = plug_key(settings::get());
    while (true) {
        const Settings &c = settings::get();
        if (plug_key(c) != s_key) {  // another plug: learn again
            s_key = plug_key(c);
            s_ratio = 0;
            s_samples = 0;
        }
        if (!c.plug_on || !c.plug_host[0]) {
            hs.reset();
            last_url[0] = 0;
            s_w = NAN;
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
        char url[160];
        const char *path;
        where(c, url, sizeof(url), &path);
        if (strcmp(url, last_url) != 0) {
            hs.reset();
            snprintf(last_url, sizeof(last_url), "%s", url);
        }
        char *body = hs.get(url, BODY_MAX, 5000, true);
        const bool answered = body != nullptr;
        if (!body) {
            snprintf(s_err, sizeof(s_err), "The plug didn't answer");
        } else {
            cJSON *j = json_parse(body);
            free(body);
            float v = json_number(json_walk(j, path));
            cJSON_Delete(j);
            if (isnan(v) || v < 0 || v > 20000) {
                snprintf(s_err, sizeof(s_err), "No watts at \"%.40s\"", path);
            } else {
                s_w = v;
                learn(v);
                s_read_s = g_state.uptime_s;
                s_err[0] = 0;
            }
        }
        if (s_err[0]) ESP_LOGD(TAG, "%s", s_err);
        misses = answered ? 0 : misses + 1;
        const int wait_s = misses >= OFFLINE_MISSES ? OFFLINE_POLL_S : POLL_S;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_s * 1000));
    }
}

namespace plug {

void start()
{
    // PSRAM stack: HTTP only, no flash writes
    xTaskCreatePinnedToCoreWithCaps(plug_task, "plug", 8192, NULL, 2, &s_task, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}

void refresh_now()
{
    if (s_task) xTaskNotifyGive(s_task);
}

float watts()
{
    if (!settings::get().plug_on || !s_read_s || g_state.uptime_s - s_read_s > STALE_S) return NAN;
    return s_w;
}

float wall(bool *measured)
{
    const float w = watts();
    if (measured) *measured = !isnan(w);
    if (!isnan(w)) return w;
    if (!settings::get().plug_on || s_ratio <= 0 || !board::is_powered() || isnan(g_state.pin)) return NAN;
    return g_state.pin * s_ratio;
}

void tick_minute()
{
    Settings &c = settings::get();
    if (!c.plug_on || s_samples < 60) return;  // ten minutes of steady readings
    static uint32_t saved_s = 0;
    if (saved_s && g_state.uptime_s - saved_s < 6 * 3600) return;
    if (fabsf(s_ratio - c.plug_ratio) < 0.01f) return;
    saved_s = g_state.uptime_s;
    c.plug_ratio = s_ratio;
    settings::save_later();
}

cJSON *json()
{
    const Settings &c = settings::get();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "on", c.plug_on);
    cJSON_AddNumberToObject(r, "type", c.plug_type);
    float w = watts();
    if (!isnan(w)) cJSON_AddNumberToObject(r, "watts", roundf(w * 10) / 10);
    const float est = wall();
    if (!isnan(est)) cJSON_AddNumberToObject(r, "wall", roundf(est * 10) / 10);
    // the share of the wall power that reaches the miner, by its own meter
    if (c.plug_on && s_ratio > 0) cJSON_AddNumberToObject(r, "efficiency", roundf(fminf(100, 100 / s_ratio) * 10) / 10);
    cJSON_AddNumberToObject(r, "age", s_read_s ? (double) (g_state.uptime_s - s_read_s) : -1.0);
    cJSON_AddStringToObject(r, "error", s_err);
    return r;
}

}
