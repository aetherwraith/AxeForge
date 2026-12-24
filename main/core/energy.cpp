#include "energy.h"

#include <math.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "core/board.h"
#include "core/settings.h"
#include "core/state.h"
#include "mining/work.h"
#include "net/plug.h"
#include "net/price.h"
#include "net/weather.h"

static const char *TAG = "energy";

#define NS "af_energy"
#define SAVE_EVERY_S 3600

static struct Totals {
    uint32_t magic;
    double kwh_total, cost_total;
    double kwh_today, cost_today;
    int32_t day;      // local day of the "today" figures (tm_yday + 1000 * year)
    uint32_t since;   // unix time the totals started
} s_tot;
#define MAGIC 0x454E5247

// this week (Monday first) and this calendar month, kept apart from the totals
// above so a 1.5 miner's saved totals still load
static struct Periods {
    uint32_t magic;
    double kwh_week, cost_week, kwh_month, cost_month;
    int32_t week, month;  // year * 100 + week / month
} s_per;
#define PMAGIC 0x454E5750
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static void save()
{
    Totals tot;
    Periods per;
    portENTER_CRITICAL(&s_mux);
    tot = s_tot;
    per = s_per;
    portEXIT_CRITICAL(&s_mux);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "tot", &tot, sizeof(tot));
    nvs_set_blob(h, "per", &per, sizeof(per));
    nvs_commit(h);
    nvs_close(h);
}

// The price per kWh in the user's money: their own setting, or else the market
// price from the price mode (ct/kWh, Energy-Charts). NAN when neither is known.
static double price_per_kwh(const char **source)
{
    const Settings &c = settings::get();
    if (c.energy_price > 0) {
        *source = "yours";
        return c.energy_price;
    }
    float ct = price::market_ct_kwh();
    if (!isnan(ct)) {
        *source = "market";
        return ct / 100.0;
    }
    *source = "none";
    return NAN;
}

namespace energy {

void load()
{
    nvs_handle_t h;
    size_t n = sizeof(s_tot);
    bool ok = false;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_blob(h, "tot", &s_tot, &n) == ESP_OK && n == sizeof(s_tot) && s_tot.magic == MAGIC;
        size_t pn = sizeof(s_per);
        if (nvs_get_blob(h, "per", &s_per, &pn) != ESP_OK || pn != sizeof(s_per) || s_per.magic != PMAGIC) {
            memset(&s_per, 0, sizeof(s_per));
            s_per.magic = PMAGIC;
        }
        nvs_close(h);
    }
    if (!ok) {
        memset(&s_tot, 0, sizeof(s_tot));
        s_tot.magic = MAGIC;
    }
}

void tick()
{
    static uint32_t since_save = 0;
    static bool dirty = false;
    struct tm tm;
    if (weather::local_time(&tm)) {
        int32_t day = tm.tm_yday + 1000 * tm.tm_year;
        const int32_t week = (tm.tm_year + 1900) * 100 + (tm.tm_yday + 7 - (tm.tm_wday + 6) % 7) / 7;
        const int32_t month = (tm.tm_year + 1900) * 100 + tm.tm_mon + 1;
        uint32_t now_u = (uint32_t) time(NULL);
        portENTER_CRITICAL(&s_mux);
        if (day != s_tot.day) {  // a new day (or the first one since the clock synced)
            s_tot.day = day;
            s_tot.kwh_today = s_tot.cost_today = 0;
            dirty = true;
        }
        if (!s_tot.since) {
            s_tot.since = now_u;
            dirty = true;
        }
        // ISO-ish week: Monday first, counted from the first Monday of the year
        if (week != s_per.week) { s_per.week = week, s_per.kwh_week = s_per.cost_week = 0; dirty = true; }
        if (month != s_per.month) { s_per.month = month, s_per.kwh_month = s_per.cost_month = 0; dirty = true; }
        portEXIT_CRITICAL(&s_mux);
    }
    // a plug at the wall measures the power supply too: when there is one, it counts
    const float wall = plug::wall();
    const float w = !isnan(wall) ? wall : board::is_powered() ? g_state.pin : 0;
    if (w > 0) {
        double kwh = w / 3600.0 / 1000.0;
        const char *src;
        double p = price_per_kwh(&src);
        portENTER_CRITICAL(&s_mux);
        s_tot.kwh_total += kwh;
        s_tot.kwh_today += kwh;
        s_per.kwh_week += kwh;
        s_per.kwh_month += kwh;
        if (!isnan(p)) {
            s_tot.cost_total += kwh * p;
            s_tot.cost_today += kwh * p;
            s_per.cost_week += kwh * p;
            s_per.cost_month += kwh * p;
        }
        portEXIT_CRITICAL(&s_mux);
        dirty = true;
    }
    if (++since_save >= SAVE_EVERY_S) {
        since_save = 0;
        if (dirty) {
            dirty = false;
            save();
        }
    }
}

void reset_totals()
{
    portENTER_CRITICAL(&s_mux);
    memset(&s_tot, 0, sizeof(s_tot));
    s_tot.magic = MAGIC;
    time_t now = time(NULL);
    s_tot.since = now > 1700000000 ? (uint32_t) now : 0;
    memset(&s_per, 0, sizeof(s_per));
    s_per.magic = PMAGIC;
    portEXIT_CRITICAL(&s_mux);
    save();
    ESP_LOGI(TAG, "energy totals reset");
}

cJSON *json()
{
    const Settings &c = settings::get();
    portENTER_CRITICAL(&s_mux);
    Totals tot = s_tot;
    Periods per = s_per;
    portEXIT_CRITICAL(&s_mux);
    cJSON *r = cJSON_CreateObject();
    const char *src;
    double p = price_per_kwh(&src);
    cJSON_AddStringToObject(r, "currency", c.currency);
    cJSON_AddStringToObject(r, "priceFrom", src);
    if (!isnan(p)) cJSON_AddNumberToObject(r, "price", round(p * 10000) / 10000);
    cJSON_AddNumberToObject(r, "kwhToday", round(tot.kwh_today * 1000) / 1000);
    cJSON_AddNumberToObject(r, "kwhTotal", round(tot.kwh_total * 1000) / 1000);
    cJSON_AddNumberToObject(r, "costToday", round(tot.cost_today * 100) / 100);
    cJSON_AddNumberToObject(r, "costTotal", round(tot.cost_total * 100) / 100);
    cJSON_AddNumberToObject(r, "kwhWeek", round(per.kwh_week * 1000) / 1000);
    cJSON_AddNumberToObject(r, "costWeek", round(per.cost_week * 100) / 100);
    cJSON_AddNumberToObject(r, "kwhMonth", round(per.kwh_month * 1000) / 1000);
    cJSON_AddNumberToObject(r, "costMonth", round(per.cost_month * 100) / 100);
    cJSON_AddNumberToObject(r, "since", tot.since);
    const float wall = plug::wall();
    cJSON_AddStringToObject(r, "measuredAt", isnan(wall) ? "miner" : "wall");
    double w = !isnan(wall) ? wall : board::is_powered() ? g_state.pin : 0;
    if (!isnan(p)) cJSON_AddNumberToObject(r, "costPerDay", round(w * 24 / 1000 * p * 100) / 100);

    // block odds at the current hashrate against the network difficulty
    double hps = g_state.hashrate_ghs * 1e9;
    double diff = g_state.network_nbits ? work::nbits_to_difficulty(g_state.network_nbits) : 0;
    if (hps > 0 && diff > 0) {
        double mean_s = diff * 4294967296.0 / hps;  // expected time to a block
        auto odds = [&](double s) { return -expm1(-s / mean_s); };
        cJSON_AddNumberToObject(r, "oddsDay", odds(86400));
        cJSON_AddNumberToObject(r, "oddsMonth", odds(86400 * 30.4));
        cJSON_AddNumberToObject(r, "oddsYear", odds(86400 * 365.25));
        cJSON_AddNumberToObject(r, "yearsPerBlock", mean_s / (86400 * 365.25));
        if (!isnan(p) && w > 0) cJSON_AddNumberToObject(r, "costPerBlock", round(w / 1000 * mean_s / 3600 * p));
    }
    return r;
}

}
