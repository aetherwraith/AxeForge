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

static bool fetch_val(const char *url, const char *path, bool invert, float *out_w, char *err, size_t err_len,
                      http::Session *hs = nullptr)
{
    char *body = hs ? hs->get(url, BODY_MAX, 8000, true) : http::get(url, BODY_MAX, 8000, true);
    if (!body) {
        snprintf(err, err_len, "The URL didn't answer");
        return false;
    }
    cJSON *j = json_parse(body);
    free(body);
    float v = json_number(json_walk(j, path));
    cJSON_Delete(j);
    if (isnan(v)) {
        snprintf(err, err_len, "No number at \"%.40s\"", path);
        return false;
    }
    *out_w = invert ? -v : v;
    return true;
}

static bool fetch(http::Session &hs, const char *url, const char *path, bool invert)
{
    return fetch_val(url, path, invert, &s_export, s_err, sizeof(s_err), &hs);
}

static void solar_task(void *)
{
    uint32_t switched_s = 0;
    http::Session hs;
    char last_url[128] = "";
    while (true) {
        const Settings &c = settings::get();
        if (!c.solar_on || !c.solar_url[0]) {
            hs.reset();
            last_url[0] = 0;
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
        if (strcmp(c.solar_url, last_url) != 0) {
            hs.reset();
            snprintf(last_url, sizeof(last_url), "%s", c.solar_url);
        }
        const uint32_t up = g_state.uptime_s;
        if (fetch(hs, c.solar_url, c.solar_path, c.solar_invert)) {
            s_read_s = up;
            s_err[0] = 0;
        } else {
            ESP_LOGW(TAG, "%s", s_err);
        }
        const bool fresh = s_read_s && up - s_read_s < STALE_S;
        if (!fresh) s_export = NAN;
        // the meter already counts what the miner draws: add it back to get what
        // would be there for it
        const float draw = board::is_powered() && !isnan(g_state.pin) ? g_state.pin : 0;
        s_avail = fresh ? s_export + draw : NAN;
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
    xTaskCreatePinnedToCoreWithCaps(solar_task, "solar", 6144, NULL, 2, &s_task, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}

void refresh_now()
{
    if (s_task) xTaskNotifyGive(s_task);
}

uint8_t clock_pct()
{
    const Settings &c = settings::get();
    if (!c.solar_on || !s_low || !c.solar_low_pct) return 100;
    return c.solar_low_pct < 30 ? 30 : c.solar_low_pct > 100 ? 100 : c.solar_low_pct;
}

bool want_pause()
{
    const Settings &c = settings::get();
    return c.solar_on && s_low && !c.solar_low_pct;
}

float export_w() { return s_export; }

bool test(const char *url, const char *path, bool invert, float *out_w, char *err, size_t err_len)
{
    if (!url || !url[0]) {
        snprintf(err, err_len, "No solar URL provided");
        return false;
    }
    return fetch_val(url, path ? path : "", invert, out_w, err, err_len);
}

cJSON *json()
{
    const Settings &c = settings::get();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "on", c.solar_on);
    if (!isnan(s_export)) cJSON_AddNumberToObject(r, "export", roundf(s_export));
    if (!isnan(s_avail)) cJSON_AddNumberToObject(r, "available", roundf(s_avail));
    cJSON_AddNumberToObject(r, "full", roundf(full_w()));
    cJSON_AddStringToObject(r, "state", !c.solar_on ? "off" : !s_low ? "full" : c.solar_low_pct ? "reduced" : "paused");
    cJSON_AddNumberToObject(r, "age", s_read_s ? (double) (g_state.uptime_s - s_read_s) : -1.0);
    cJSON_AddStringToObject(r, "error", s_err);
    return r;
}

}
