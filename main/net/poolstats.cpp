#include "poolstats.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "core/json_util.h"
#include "core/settings.h"
#include "core/state.h"
#include "net/http_util.h"
#include "net/wifi.h"

static const char *TAG = "poolstats";

#define KEEP_S 600
#define BODY_MAX (48 * 1024)

struct Row {
    int pool;
    const char *site;
    char link[128];
    char api[128];                   // for the browser to read, when the miner can't
    double ghs, best, unpaid, next;  // NAN = the pool doesn't say
    int workers;                     // -1 likewise
    char error[56];
};
static EXT_RAM_BSS_ATTR Row s_rows[AF_MAX_POOLS];
static int s_n = 0;
static uint32_t s_read_s = 0;
static volatile bool s_busy = false;

// "5.46T" (hashes per second, CKPool) or a plain number, as GH/s
static double hashrate_ghs(cJSON *v)
{
    if (cJSON_IsNumber(v)) return v->valuedouble / 1e9;
    if (!cJSON_IsString(v)) return NAN;
    char *end;
    double d = strtod(v->valuestring, &end);
    if (end == v->valuestring) return NAN;
    const char *u = "KMGTPE", *at = *end ? strchr(u, *end >= 'a' ? *end - 32 : *end) : nullptr;
    if (at) d *= pow(1000, at - u + 1);
    return d / 1e9;
}

static double number(cJSON *v)
{
    if (cJSON_IsNumber(v)) return v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring[0]) return strtod(v->valuestring, nullptr);
    return NAN;
}

static cJSON *read(const char *url, Row &r)
{
    char *body = http::get(url, BODY_MAX, 10000, true);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    if (!j) snprintf(r.error, sizeof(r.error), "No answer, or the pool doesn't know this address yet");
    return j;
}

static void ask(Row &r, const char *host, const char *addr)
{
    char url[176];
    cJSON *j;
    if (strstr(host, "ocean.xyz")) {
        r.site = "OCEAN";
        snprintf(r.link, sizeof(r.link), "https://ocean.xyz/stats/%s", addr);
        snprintf(url, sizeof(url), "https://api.ocean.xyz/v1/statsnap/%s", addr);
        if (!(j = read(url, r))) return;
        cJSON *o = cJSON_GetObjectItem(j, "result");
        r.ghs = hashrate_ghs(cJSON_GetObjectItem(o, "hashrate_300s"));
        r.unpaid = number(cJSON_GetObjectItem(o, "unpaid"));
        r.next = number(cJSON_GetObjectItem(o, "estimated_earn_next_block"));
    } else if (strstr(host, "ckpool.org")) {
        r.site = "CKPool";
        // solo.ckpool.org sends this page on to its statistics host
        const bool main_site = !strcmp(host, "solo.ckpool.org");
        snprintf(url, sizeof(url), "https://%s/users/%s", main_site ? "raw.stats.ckpool.org" : host, addr);
        snprintf(r.link, sizeof(r.link), "%.127s", url);
        if (!(j = read(url, r))) return;
        r.ghs = hashrate_ghs(cJSON_GetObjectItem(j, "hashrate1hr"));
        r.workers = (int) json_number(cJSON_GetObjectItem(j, "workers"));
        r.best = number(cJSON_GetObjectItem(j, "bestever"));
        if (isnan(r.best)) r.best = number(cJSON_GetObjectItem(j, "bestshare"));
    } else if (strstr(host, "public-pool.io")) {
        r.site = "Public Pool";
        snprintf(r.link, sizeof(r.link), "https://web.public-pool.io/#/app/%s", addr);
        // its API speaks TLS 1.3 only, which this firmware's TLS doesn't; it lets any
        // page read it, so the web UI fetches this one itself
        snprintf(r.api, sizeof(r.api), "https://public-pool.io:40557/api/client/%s", addr);
        return;
    } else {
        snprintf(r.error, sizeof(r.error), "This pool has no public statistics AxeForge can read");
        return;
    }
    cJSON_Delete(j);
}

static void task(void *)
{
    int n = 0;
    const Settings &c = settings::get();
    for (int i = 0; i < AF_MAX_POOLS; i++) {
        if (!c.pools[i].enabled || !c.pools[i].url[0]) continue;
        char user[96], host[64];
        settings::pool_user(i, user, sizeof(user));
        snprintf(host, sizeof(host), "%s", c.pools[i].url);
        user[strcspn(user, ".")] = 0;  // the address, without the worker
        Row r = {};
        r.pool = i;
        r.site = "";
        r.ghs = r.best = r.unpaid = r.next = NAN;
        r.workers = -1;
        bool ok = strlen(user) >= 26;
        for (const char *p = user; *p && ok; p++) ok = isalnum((unsigned char) *p);
        if (ok) ask(r, host, user);
        else snprintf(r.error, sizeof(r.error), "The username isn't a Bitcoin address");
        s_rows[n++] = r;
        s_n = n;
    }
    s_n = n;
    s_read_s = g_state.uptime_s ? g_state.uptime_s : 1;
    s_busy = false;
    vTaskDeleteWithCaps(NULL);
}

namespace poolstats {

cJSON *json()
{
    if (!s_busy && wifi::connected() && (!s_read_s || g_state.uptime_s - s_read_s >= KEEP_S)) {
        s_busy = true;
        // PSRAM stack: HTTPS only, no flash writes
        if (xTaskCreateWithCaps(task, "poolstats", 8192, NULL, 2, NULL, MALLOC_CAP_SPIRAM) != pdPASS) {
            s_busy = false;
            ESP_LOGW(TAG, "no memory for the task");
        }
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "loading", s_busy);
    cJSON_AddNumberToObject(r, "age", s_read_s ? (double) (g_state.uptime_s - s_read_s) : -1.0);
    cJSON *a = cJSON_AddArrayToObject(r, "pools");
    for (int i = 0; i < s_n; i++) {
        const Row &w = s_rows[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "pool", w.pool);
        cJSON_AddStringToObject(o, "site", w.site);
        if (!isnan(w.ghs)) cJSON_AddNumberToObject(o, "hashrate", w.ghs);
        if (w.workers >= 0) cJSON_AddNumberToObject(o, "workers", w.workers);
        if (!isnan(w.best)) cJSON_AddNumberToObject(o, "best", w.best);
        if (!isnan(w.unpaid)) cJSON_AddNumberToObject(o, "unpaid", w.unpaid);
        if (!isnan(w.next)) cJSON_AddNumberToObject(o, "nextBlock", w.next);
        cJSON_AddStringToObject(o, "link", w.link);
        if (w.api[0]) cJSON_AddStringToObject(o, "api", w.api);
        cJSON_AddStringToObject(o, "error", w.error);
        cJSON_AddItemToArray(a, o);
    }
    return r;
}

}
