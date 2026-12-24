#include "voltfloor.h"

#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "voltfloor";

#define NS "af_vfloor"
#define MAX_POINTS 8
#define MARGIN_MV 25  // the floor sits this far above the voltage that failed

struct Point {
    uint16_t freq, mv;
    uint32_t when;  // unix time, 0 if the clock wasn't set
};
static struct Store {
    uint32_t magic;
    Point p[MAX_POINTS];
} s_f;
#define MAGIC 0x56464c31
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_evict_rr = 0;

static void save()
{
    Store copy;
    portENTER_CRITICAL(&s_mux);
    copy = s_f;
    portEXIT_CRITICAL(&s_mux);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "pts", &copy, sizeof(copy));
    nvs_commit(h);
    nvs_close(h);
}

namespace voltfloor {

void load()
{
    nvs_handle_t h;
    size_t n = sizeof(s_f);
    bool ok = false;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_blob(h, "pts", &s_f, &n) == ESP_OK && n == sizeof(s_f) && s_f.magic == MAGIC;
        nvs_close(h);
    }
    if (!ok) {
        memset(&s_f, 0, sizeof(s_f));
        s_f.magic = MAGIC;
    }
    for (const Point &p : s_f.p)
        if (p.freq) ESP_LOGI(TAG, "a chip stopped at %u MHz / %u mV: at least %u mV from %u MHz up", p.freq, p.mv,
                             p.mv + MARGIN_MV, p.freq);
}

void note_failure(uint16_t freq, uint16_t mv)
{
    if (!freq || !mv) return;
    portENTER_CRITICAL(&s_mux);
    // a failure at this clock or lower with at least this voltage already covers it
    for (const Point &p : s_f.p)
        if (p.freq && p.freq <= freq && p.mv >= mv) {
            portEXIT_CRITICAL(&s_mux);
            return;
        }
    // drop what this one covers (higher clock, lower voltage), then keep it
    for (Point &p : s_f.p)
        if (p.freq >= freq && p.mv <= mv) p = Point{};
    int slot = -1;
    for (int i = 0; i < MAX_POINTS; i++) {
        if (!s_f.p[i].freq) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        slot = s_evict_rr;
        bool any_ts = false;
        for (int i = 0; i < MAX_POINTS; i++)
            if (s_f.p[i].when) any_ts = true;
        if (any_ts) {
            slot = 0;
            for (int i = 1; i < MAX_POINTS; i++)
                if (s_f.p[i].when < s_f.p[slot].when) slot = i;
        } else {
            s_evict_rr = (s_evict_rr + 1) % MAX_POINTS;
        }
    }
    time_t now = time(NULL);
    s_f.p[slot] = Point{freq, mv, now > 1700000000 ? (uint32_t) now : 0};
    portEXIT_CRITICAL(&s_mux);
    save();
    ESP_LOGW(TAG, "a chip stopped at %u MHz / %u mV: from now on at least %u mV from %u MHz up", freq, mv,
             mv + MARGIN_MV, freq);
}

uint16_t floor_mv(uint16_t freq)
{
    portENTER_CRITICAL(&s_mux);
    uint16_t f = 0;
    for (const Point &p : s_f.p)
        if (p.freq && p.freq <= freq && p.mv + MARGIN_MV > f) f = p.mv + MARGIN_MV;
    portEXIT_CRITICAL(&s_mux);
    return f;
}

uint16_t lift(uint16_t freq, uint16_t mv)
{
    const uint16_t f = floor_mv(freq);
    return mv < f ? f : mv;
}

void clear()
{
    portENTER_CRITICAL(&s_mux);
    memset(&s_f, 0, sizeof(s_f));
    s_f.magic = MAGIC;
    portEXIT_CRITICAL(&s_mux);
    save();
    ESP_LOGI(TAG, "voltage floors cleared");
}

cJSON *json()
{
    Store copy;
    portENTER_CRITICAL(&s_mux);
    copy = s_f;
    portEXIT_CRITICAL(&s_mux);
    cJSON *r = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(r, "points");
    for (const Point &p : copy.p) {
        if (!p.freq) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "freq", p.freq);
        cJSON_AddNumberToObject(o, "mv", p.mv);
        cJSON_AddNumberToObject(o, "floor", p.mv + MARGIN_MV);
        cJSON_AddNumberToObject(o, "when", p.when);
        cJSON_AddItemToArray(a, o);
    }
    cJSON_AddNumberToObject(r, "margin", MARGIN_MV);
    return r;
}

}
