#include "plug.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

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

static void plug_task(void *)
{
    int misses = 0;
    http::Session hs;
    char last_url[160] = "";
    while (true) {
        const Settings &c = settings::get();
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
    xTaskCreatePinnedToCoreWithCaps(plug_task, "plug", 6144, NULL, 2, &s_task, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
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

cJSON *json()
{
    const Settings &c = settings::get();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "on", c.plug_on);
    cJSON_AddNumberToObject(r, "type", c.plug_type);
    float w = watts();
    if (!isnan(w)) cJSON_AddNumberToObject(r, "watts", roundf(w * 10) / 10);
    cJSON_AddNumberToObject(r, "age", s_read_s ? (double) (g_state.uptime_s - s_read_s) : -1.0);
    cJSON_AddStringToObject(r, "error", s_err);
    return r;
}

}
