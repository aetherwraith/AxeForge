#include "stats.h"

#include <math.h>
#include <string.h>
#include <sys/time.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"

#include "core/state.h"
#include "net/weather.h"

static const char *TAG = "stats";

// ------------------------------------------------------------------ best shares
static stats::TopShare s_top[AF_TOP_SHARES];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_dirty = false;

// ------------------------------------------------------------------ 24 h series
// One point per 5 minutes: the average of the one-minute samples in it.
#define DAY_STEP_S 300
#define DAY_POINTS (24 * 3600 / DAY_STEP_S)
static EXT_RAM_BSS_ATTR float s_hr[DAY_POINTS], s_temp[DAY_POINTS], s_power[DAY_POINTS];  // PSRAM
static int s_head = 0, s_count = 0;
static float s_acc_hr = 0, s_acc_temp = 0, s_acc_power = 0;
static int s_acc_n = 0;

// ------------------------------------------------------------------ best of each day
#define BEST_DAYS 60
struct DayBest {
    uint16_t day;   // days since 1970-01-01, local time; 0 = empty
    uint16_t pad;
    float diff;
};
static DayBest s_days[BEST_DAYS];  // a ring by day % BEST_DAYS
static float s_day_best = 0;       // since the last tick; only the job task raises it
static bool s_days_dirty = false;
static int s_days_age = 0;         // minutes since they were last written

namespace stats {

void load()
{
    nvs_handle_t h;
    if (nvs_open("axeforge", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_top);
    if (nvs_get_blob(h, "top", s_top, &len) != ESP_OK || len != sizeof(s_top)) memset(s_top, 0, sizeof(s_top));
    len = sizeof(s_days);
    if (nvs_get_blob(h, "daybest", s_days, &len) != ESP_OK || len != sizeof(s_days)) memset(s_days, 0, sizeof(s_days));
    nvs_close(h);
    if (s_top[0].diff > g_state.best_diff) g_state.best_diff = s_top[0].diff;
}

void offer(double diff, int pool, int chip)
{
    portENTER_CRITICAL(&s_mux);
    if (diff > s_day_best) s_day_best = (float) diff;
    portEXIT_CRITICAL(&s_mux);
    if (diff <= s_top[AF_TOP_SHARES - 1].diff) return;  // the usual case, no lock needed
    time_t now = time(NULL);
    TopShare t;
    t.diff = diff;
    t.time = g_state.time_synced ? (uint32_t) now : 0;
    t.uptime = g_state.uptime_s;
    t.pool = (int8_t) pool;
    t.chip = (int8_t) chip;
    portENTER_CRITICAL(&s_mux);
    if (diff <= s_top[AF_TOP_SHARES - 1].diff) {  // lost a race with reset() or another offer
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    int i = AF_TOP_SHARES - 1;
    while (i > 0 && s_top[i - 1].diff < diff) {
        s_top[i] = s_top[i - 1];
        i--;
    }
    s_top[i] = t;
    s_dirty = true;
    portEXIT_CRITICAL(&s_mux);
}

void reset()
{
    portENTER_CRITICAL(&s_mux);
    memset(s_top, 0, sizeof(s_top));
    memset(s_days, 0, sizeof(s_days));
    s_day_best = 0;
    s_days_dirty = true;
    s_dirty = true;
    portEXIT_CRITICAL(&s_mux);
    g_state.best_diff = g_state.session_best = 0;
    ESP_LOGW(TAG, "best shares cleared");
}

cJSON *scoreboard_json()
{
    TopShare copy[AF_TOP_SHARES];
    portENTER_CRITICAL(&s_mux);
    memcpy(copy, s_top, sizeof(copy));
    portEXIT_CRITICAL(&s_mux);
    cJSON *a = cJSON_CreateArray();
    for (const TopShare &t : copy) {
        if (t.diff <= 0) break;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "diff", t.diff);
        cJSON_AddNumberToObject(o, "time", t.time);
        cJSON_AddNumberToObject(o, "uptime", t.uptime);
        cJSON_AddNumberToObject(o, "pool", t.pool);
        cJSON_AddNumberToObject(o, "chip", t.chip);
        cJSON_AddItemToArray(a, o);
    }
    return a;
}

void tick()
{
    s_acc_hr += g_state.hashrate_ghs;
    s_acc_temp += g_state.chip_temp_max;
    if (!isnan(g_state.pin) && g_state.pin >= 0) s_acc_power += g_state.pin;
    if (++s_acc_n * 60 >= DAY_STEP_S) {
        portENTER_CRITICAL(&s_mux);
        s_hr[s_head] = s_acc_hr / s_acc_n;
        s_temp[s_head] = s_acc_temp / s_acc_n;
        s_power[s_head] = s_acc_power / s_acc_n;
        s_head = (s_head + 1) % DAY_POINTS;
        if (s_count < DAY_POINTS) s_count++;
        portEXIT_CRITICAL(&s_mux);
        s_acc_hr = s_acc_temp = s_acc_power = 0;
        s_acc_n = 0;
    }

    // the best share of the day; flash at most once an hour, and at a new day
    struct tm tm;
    bool new_day = false;
    float day_best = 0;
    portENTER_CRITICAL(&s_mux);
    if (s_day_best > 0 && weather::local_time(&tm)) {
        day_best = s_day_best;
        s_day_best = 0;
    }
    portEXIT_CRITICAL(&s_mux);
    if (day_best > 0) {
        const uint16_t today = (uint16_t) ((time(NULL) + g_state.weather.utc_offset_s) / 86400);
        portENTER_CRITICAL(&s_mux);
        DayBest &d = s_days[today % BEST_DAYS];
        new_day = d.day != today;
        if (new_day) d = {today, 0, 0};
        if (day_best > d.diff) {
            d.diff = day_best;
            s_days_dirty = true;
        }
        portEXIT_CRITICAL(&s_mux);
    }
    if (s_days_dirty && (++s_days_age >= 60 || new_day || s_dirty)) {
        DayBest copy[BEST_DAYS];
        portENTER_CRITICAL(&s_mux);
        memcpy(copy, s_days, sizeof(copy));
        s_days_dirty = false;
        portEXIT_CRITICAL(&s_mux);
        nvs_handle_t h;
        if (nvs_open("axeforge", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_blob(h, "daybest", copy, sizeof(copy));
            nvs_commit(h);
            nvs_close(h);
        }
        s_days_age = 0;
    }

    if (!s_dirty) return;
    TopShare copy[AF_TOP_SHARES];
    portENTER_CRITICAL(&s_mux);
    memcpy(copy, s_top, sizeof(copy));
    s_dirty = false;
    portEXIT_CRITICAL(&s_mux);
    nvs_handle_t h;
    if (nvs_open("axeforge", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "top", copy, sizeof(copy));
    nvs_commit(h);
    nvs_close(h);
}

cJSON *days_json()
{
    DayBest copy[BEST_DAYS];
    portENTER_CRITICAL(&s_mux);
    memcpy(copy, s_days, sizeof(copy));
    portEXIT_CRITICAL(&s_mux);
    cJSON *a = cJSON_CreateArray();
    uint16_t last = 0;
    for (const DayBest &d : copy)
        if (d.day > last) last = d.day;
    for (int k = BEST_DAYS - 1; last && k >= 0; k--) {
        const DayBest &d = copy[(last - k) % BEST_DAYS];
        if (d.day != last - k) continue;
        const time_t t = (time_t) d.day * 86400;
        struct tm tm;
        gmtime_r(&t, &tm);
        char day[16];
        strftime(day, sizeof(day), "%Y-%m-%d", &tm);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "day", day);
        cJSON_AddNumberToObject(o, "diff", d.diff);
        cJSON_AddItemToArray(a, o);
    }
    return a;
}

cJSON *day_json()
{
    portENTER_CRITICAL(&s_mux);
    int head = s_head, count = s_count;
    portEXIT_CRITICAL(&s_mux);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "step", DAY_STEP_S);
    cJSON *hr = cJSON_AddArrayToObject(r, "hashrate");
    cJSON *tp = cJSON_AddArrayToObject(r, "temp");
    cJSON *pw = cJSON_AddArrayToObject(r, "power");
    int start = (head - count + DAY_POINTS) % DAY_POINTS;
    for (int i = 0; i < count; i++) {
        int k = (start + i) % DAY_POINTS;
        cJSON_AddItemToArray(hr, cJSON_CreateNumber((int) s_hr[k]));
        cJSON_AddItemToArray(tp, cJSON_CreateNumber((int) (s_temp[k] * 10) / 10.0));
        cJSON_AddItemToArray(pw, cJSON_CreateNumber((int) (s_power[k] * 10) / 10.0));
    }
    return r;
}

}
