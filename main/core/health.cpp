#include "health.h"

#include <math.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "nvs.h"

#include "core/board_config.h"
#include "core/incidents.h"
#include "core/settings.h"
#include "core/state.h"
#include "core/voltfloor.h"
#include "net/notify.h"
#include <time.h>

static const char *TAG = "health";
#define NS "af_health"
#define LEARN_H 48        // hours of mining that make a chip's normal
#define HOURS 72          // hourly error rates kept for the web UI
#define WORSE_X 3.0f      // this many times the normal ...
#define WORSE_MIN 1.0f    // ... and at least this many percent
#define DROP_PCT 80
#define DROP_MIN 15
#define BACK_PCT 90
#define BACK_MIN 10

struct Base {
    uint8_t version;
    uint8_t chips;
    uint16_t hours;                // hours learned so far, up to LEARN_H
    float sum[AF_NUM_ASICS];       // sum of hourly error rates while learning
};

static Base s_base;
EXT_RAM_BSS_ATTR static float s_hourly[AF_NUM_ASICS][HOURS];
static int s_head = 0, s_n = 0;
static double s_min_sum[AF_NUM_ASICS];
static int s_min_n = 0;
static int s_since_check_h = 0;
static bool s_drop = false;
static int s_low_min = 0, s_ok_min = 0;

// When each chip last stopped hashing (unix time; uptime-based when the clock
// isn't set, flagged by the top bit), kept in flash for the weak-chip warning.
#define STOPS 6
#define WEAK_STOPS 2              // this many stops ...
#define WEAK_WINDOW_S (7 * 86400) // ... within a week
static struct {
    uint32_t magic;
    uint32_t t[AF_NUM_ASICS][STOPS];
} s_stops;
#define STOPS_MAGIC 0x53544f50

static uint32_t now_s()
{
    time_t t = time(NULL);
    return t > 1700000000 ? (uint32_t) t : 0;
}

static int stops_in_week(int i)
{
    const uint32_t now = now_s();
    int n = 0;
    for (uint32_t t : s_stops.t[i])
        if (t && (t == 1 || !now || now - t < WEAK_WINDOW_S)) n++;
    return n;
}

static float chip_err_pct(int i)
{
    const float ok = g_state.chip_ghs[i], bad = g_state.chip_err_ghs[i];
    return ok + bad > 1 ? 100.0f * bad / (ok + bad) : NAN;
}

static void save()
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "base", &s_base, sizeof(s_base));
    nvs_commit(h);
    nvs_close(h);
}

static float base_pct(int i) { return s_base.hours ? s_base.sum[i] / s_base.hours : NAN; }

static float day_pct(int i)
{
    double sum = 0;
    int n = 0;
    for (int k = 0; k < s_n && k < 24; k++) {
        float v = s_hourly[i][(s_head - 1 - k + HOURS) % HOURS];
        if (!isnan(v)) sum += v, n++;
    }
    return n >= 12 ? (float) (sum / n) : NAN;
}

static void hour_done()
{
    const int chips = g_state.chips_detected < AF_NUM_ASICS ? g_state.chips_detected : AF_NUM_ASICS;
    for (int i = 0; i < AF_NUM_ASICS; i++) {
        s_hourly[i][s_head] = i < chips && s_min_n >= 30 ? (float) (s_min_sum[i] / s_min_n) : NAN;
        s_min_sum[i] = 0;
    }
    s_head = (s_head + 1) % HOURS;
    if (s_n < HOURS) s_n++;
    const bool full_hour = s_min_n >= 50;  // mined most of the hour
    s_min_n = 0;
    if (!full_hour || chips < 1) return;

    if (s_base.hours < LEARN_H) {
        for (int i = 0; i < chips; i++) s_base.sum[i] += s_hourly[i][(s_head - 1 + HOURS) % HOURS];
        s_base.chips = (uint8_t) chips;
        if (++s_base.hours == LEARN_H || s_base.hours % 6 == 0) save();
        if (s_base.hours == LEARN_H) ESP_LOGI(TAG, "learned each chip's normal error rate");
        return;
    }
    if (++s_since_check_h < 24) return;
    s_since_check_h = 0;
    for (int i = 0; i < chips; i++) {
        const float base = base_pct(i), day = day_pct(i);
        if (isnan(base) || isnan(day) || day < WORSE_MIN || day < base * WORSE_X) continue;
        ESP_LOGW(TAG, "chip %d: %.2f%% errors over the last day, its normal is %.2f%%", i + 1, day, base);
        incidents::add(incidents::Fault, "Chip %d: %.1f%% errors a day, normal %.1f%%", i + 1, day, base);
        notify::post(NOTIFY_MAINTENANCE, "chip %d makes %.1f%% errors over the last day, its normal is %.1f%%. Check its heatsink and paste.",
                     i + 1, day, base);
    }
}

static void drop_check()
{
    const float exp = g_state.expected_ghs;
    const bool tuning = g_state.tuner.phase != TunerPhase::Locked && g_state.tuner.phase != TunerPhase::Off;
    if (g_state.status != SysStatus::Mining || exp < 1 || tuning || g_state.uptime_s < 20 * 60) {
        s_low_min = s_ok_min = 0;
        return;
    }
    const float pct = 100 * g_state.hashrate_ghs / exp;
    s_low_min = pct < DROP_PCT ? s_low_min + 1 : 0;
    s_ok_min = pct >= BACK_PCT ? s_ok_min + 1 : 0;
    if (!s_drop && s_low_min >= DROP_MIN) {
        s_drop = true;
        ESP_LOGW(TAG, "hashrate at %.0f%% of expected for %d min", pct, DROP_MIN);
        incidents::add(incidents::Watchdog, "Hashrate low: %.0f%% of expected for %d min", pct, DROP_MIN);
        notify::post(NOTIFY_FAULT, "hashrate is at %.0f%% of what the chips should do (%.0f of %.0f GH/s) for %d minutes",
                     pct, g_state.hashrate_ghs, exp, DROP_MIN);
    } else if (s_drop && s_ok_min >= BACK_MIN) {
        s_drop = false;
        incidents::add(incidents::Watchdog, "Hashrate back to %.0f%% of expected", pct);
    }
}

namespace health {

void load()
{
    nvs_handle_t h;
    bool ok = false, sok = false;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_base);
        ok = nvs_get_blob(h, "base", &s_base, &len) == ESP_OK && len == sizeof(s_base) && s_base.version == 1 &&
             s_base.hours <= LEARN_H;
        size_t sl = sizeof(s_stops);
        sok = nvs_get_blob(h, "stops", &s_stops, &sl) == ESP_OK && sl == sizeof(s_stops) && s_stops.magic == STOPS_MAGIC;
        nvs_close(h);
    }
    if (!ok) {
        memset(&s_base, 0, sizeof(s_base));
        s_base.version = 1;
    }
    for (auto &row : s_hourly)
        for (float &v : row) v = NAN;
    if (!sok) {
        memset(&s_stops, 0, sizeof(s_stops));
        s_stops.magic = STOPS_MAGIC;
    }
}

void chip_stopped(int i, uint16_t freq, uint16_t mv)
{
    if (i < 0 || i >= AF_NUM_ASICS) return;
    uint32_t *t = s_stops.t[i];
    memmove(t + 1, t, (STOPS - 1) * sizeof(*t));
    const uint32_t now = now_s();
    t[0] = now ? now : 1;  // no clock: still counts, just not by date
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "stops", &s_stops, sizeof(s_stops));
        nvs_commit(h);
        nvs_close(h);
    }
    const int n = stops_in_week(i);
    if (n < WEAK_STOPS) return;
    ESP_LOGW(TAG, "chip %d stopped %d times this week (last at %u MHz / %u mV): it may be getting weak", i + 1, n, freq, mv);
    incidents::add(incidents::Fault, "Chip %d stopped %d times this week: may be getting weak", i + 1, n);
    notify::post(NOTIFY_FAULT, "chip %d has stopped hashing %d times this week, the last at %u MHz / %u mV. It may be getting weak: a little more voltage or a lower clock keeps it going.",
                 i + 1, n, freq, mv);
}

void tick_minute()
{
    drop_check();
    if (g_state.status == SysStatus::Mining) {
        const int chips = g_state.chips_detected < AF_NUM_ASICS ? g_state.chips_detected : AF_NUM_ASICS;
        bool all = true;
        float e[AF_NUM_ASICS] = {};
        for (int i = 0; i < chips; i++)
            if (isnan(e[i] = chip_err_pct(i))) all = false;
        if (all && chips) {
            for (int i = 0; i < chips; i++) s_min_sum[i] += e[i];
            s_min_n++;
        }
    }
    if (g_state.uptime_s % 3600 < 60 && g_state.uptime_s >= 3600) hour_done();
}

void reset()
{
    memset(&s_base, 0, sizeof(s_base));
    memset(s_min_sum, 0, sizeof(s_min_sum));
    for (auto &row : s_hourly)
        for (float &v : row) v = NAN;
    s_head = s_n = s_ok_min = 0;
    s_min_n = 0;
    s_drop = 0;
    s_low_min = 0;
    s_base.version = 1;
    s_since_check_h = 0;
    memset(&s_stops, 0, sizeof(s_stops));
    s_stops.magic = STOPS_MAGIC;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "base", &s_base, sizeof(s_base));
        nvs_set_blob(h, "stops", &s_stops, sizeof(s_stops));
        nvs_commit(h);
        nvs_close(h);
    }
}

cJSON *json()
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "learning", s_base.hours < LEARN_H);
    cJSON_AddNumberToObject(r, "hours", s_base.hours);
    cJSON_AddNumberToObject(r, "learnHours", LEARN_H);
    cJSON_AddBoolToObject(r, "drop", s_drop);
    cJSON *a = cJSON_AddArrayToObject(r, "chips");
    const int chips = g_state.chips_detected < AF_NUM_ASICS ? g_state.chips_detected : AF_NUM_ASICS;
    auto num = [](float v) { return isnan(v) ? cJSON_CreateNull() : cJSON_CreateNumber(roundf(v * 100) / 100); };
    for (int i = 0; i < chips; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddItemToObject(o, "base", num(base_pct(i)));
        cJSON_AddItemToObject(o, "day", num(day_pct(i)));
        cJSON_AddItemToObject(o, "now", num(chip_err_pct(i)));
        const int st = stops_in_week(i);
        cJSON_AddNumberToObject(o, "stopsWeek", st);
        cJSON_AddBoolToObject(o, "weak", st >= WEAK_STOPS);
        cJSON *hs = cJSON_AddArrayToObject(o, "hours");
        for (int k = 0; k < s_n; k++) cJSON_AddItemToArray(hs, num(s_hourly[i][(s_head - s_n + k + HOURS) % HOURS]));
        cJSON_AddItemToArray(a, o);
    }
    cJSON_AddItemToObject(r, "vfloor", voltfloor::json());
    return r;
}

}
