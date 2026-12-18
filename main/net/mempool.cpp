#include "mempool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "core/settings.h"
#include "core/state.h"
#include "net/http_util.h"
#include "net/notify.h"
#include "net/wifi.h"
#include "core/json_util.h"  // depth-limited parse for untrusted JSON

static const char *TAG = "mempool";

#define POLL_S 60
#define BLOCKS_MAX (48 * 1024)

static TaskHandle_t s_task;

static inline double num(cJSON *o, const char *k) { return json_num(o, k); }

static bool fetch_blocks(http::Session &hs, const char *base, MempoolState &m)
{
    char url[128];
    snprintf(url, sizeof(url), "%s/api/v1/blocks", base);
    char *body = hs.get(url, BLOCKS_MAX);
    if (!body) return false;
    cJSON *a = json_parse(body);
    free(body);
    if (!cJSON_IsArray(a)) {
        cJSON_Delete(a);
        return false;
    }
    for (int i = 0; i < 6; i++) {
        cJSON *b = cJSON_GetArrayItem(a, i);
        MempoolBlock &mb = m.mined[i];
        mb = MempoolBlock();
        if (!b) continue;
        mb.height = (uint32_t) num(b, "height");
        mb.txs = (uint32_t) num(b, "tx_count");
        mb.size_mb = (float) (num(b, "size") / 1e6);
        mb.time = (uint32_t) num(b, "timestamp");
        cJSON *ex = cJSON_GetObjectItem(b, "extras");
        if (ex) {
            mb.median_fee = (float) num(ex, "medianFee");
            mb.fees_btc = (float) (num(ex, "totalFees") / 1e8);
            cJSON *pool = cJSON_GetObjectItem(ex, "pool");
            cJSON *name = pool ? cJSON_GetObjectItem(pool, "name") : NULL;
            if (cJSON_IsString(name)) strncpy(mb.pool, name->valuestring, sizeof(mb.pool) - 1);
        }
    }
    cJSON_Delete(a);
    return true;
}

static bool fetch_projected(http::Session &hs, const char *base, MempoolState &m)
{
    char url[128];
    snprintf(url, sizeof(url), "%s/api/v1/fees/mempool-blocks", base);
    char *body = hs.get(url, 16 * 1024);
    if (!body) return false;
    cJSON *a = json_parse(body);
    free(body);
    if (!cJSON_IsArray(a)) {
        cJSON_Delete(a);
        return false;
    }
    for (int i = 0; i < 3; i++) {
        cJSON *b = cJSON_GetArrayItem(a, i);
        MempoolNext &n = m.next[i];
        n = MempoolNext();
        if (!b) continue;
        n.txs = (uint32_t) num(b, "nTx");
        n.vsize_mb = (float) (num(b, "blockVSize") / 1e6);
        n.median_fee = (float) num(b, "medianFee");
        cJSON *r = cJSON_GetObjectItem(b, "feeRange");
        int rn = cJSON_GetArraySize(r);
        if (rn > 0) {
            cJSON *r0 = cJSON_GetArrayItem(r, 0), *r1 = cJSON_GetArrayItem(r, rn - 1);
            if (cJSON_IsNumber(r0)) n.min_fee = (float) r0->valuedouble;
            if (cJSON_IsNumber(r1)) n.max_fee = (float) r1->valuedouble;
        }
    }
    cJSON_Delete(a);

    snprintf(url, sizeof(url), "%s/api/v1/fees/recommended", base);
    body = hs.get(url, 1024);
    if (body) {
        cJSON *f = json_parse(body);
        free(body);
        if (f) {
            m.fee_fast = (float) num(f, "fastestFee");
            m.fee_hour = (float) num(f, "hourFee");
            m.fee_eco = (float) num(f, "economyFee");
            cJSON_Delete(f);
        }
    }
    return true;
}

// The currency symbol of the power bill card, as a mempool.space price key
static const char *fiat_code(const char *sym)
{
    static const struct {
        const char *sym, *code;
    } map[] = {{"€", "EUR"}, {"EUR", "EUR"}, {"£", "GBP"}, {"GBP", "GBP"}, {"¥", "JPY"}, {"JPY", "JPY"},
               {"CHF", "CHF"}, {"C$", "CAD"}, {"CAD", "CAD"}, {"A$", "AUD"}, {"AUD", "AUD"}};
    for (auto &m : map)
        if (!strcmp(sym, m.sym)) return m.code;
    return "USD";
}

static void fetch_price(http::Session &hs, const char *base, MempoolState &m)
{
    char url[128];
    snprintf(url, sizeof(url), "%s/api/v1/prices", base);
    char *body = hs.get(url, 1024, 8000, true);
    if (!body) return;
    cJSON *j = json_parse(body);
    free(body);
    const char *code = fiat_code(settings::get().currency);
    double p = num(j, code);
    cJSON_Delete(j);
    if (p <= 0) return;
    const bool new_fiat = strcmp(m.fiat, code) != 0;
    snprintf(m.fiat, sizeof(m.fiat), "%s", code);
    if (new_fiat) memset(m.price_hist, 0, sizeof(m.price_hist));
    // one point per 30 minutes for the screen's 24 h line
    static uint32_t last_point_s = 0;
    if (new_fiat || !last_point_s || g_state.uptime_s - last_point_s >= 1800) {
        last_point_s = g_state.uptime_s ? g_state.uptime_s : 1;
        memmove(m.price_hist, m.price_hist + 1, sizeof(m.price_hist) - sizeof(float));
        m.price_hist[47] = (float) p;
    }
    m.price = (float) p;
    m.price_s = g_state.uptime_s;
}

static void mempool_task(void *)
{
    // Work on a copy so the UI never sees a half-updated set.
    static EXT_RAM_BSS_ATTR MempoolState next;
    // HTTPS checks the certificate's dates: wait for the clock (the weather task
    // syncs it) rather than failing the first fetch on a 1970 clock
    for (int i = 0; i < 30 && time(nullptr) < 1700000000; i++) vTaskDelay(pdMS_TO_TICKS(1000));
    while (true) {
        const Settings &cfg = settings::get();
        uint32_t wait = POLL_S;
        if (!cfg.mempool_on) {
            g_state.mempool.valid = false;
            snprintf(g_state.mempool.error, sizeof(g_state.mempool.error), "Mempool feed disabled");
            wait = 3600;
        } else if (wifi::connected()) {
            http::Session hs;
            next = g_state.mempool;
            bool ok = fetch_blocks(hs, cfg.mempool_url, next);
            ok = fetch_projected(hs, cfg.mempool_url, next) && ok;
            if (!next.price_s || g_state.uptime_s - next.price_s >= 600) fetch_price(hs, cfg.mempool_url, next);
            if (ok) {
                next.valid = true;
                next.updated_s = g_state.uptime_s;
                next.error[0] = 0;
                g_state.mempool = next;
                ESP_LOGI(TAG, "tip %lu, next block ~%.1f sat/vB", (unsigned long) next.mined[0].height, next.next[0].median_fee);
                static bool s_fee_alerted = false;
                if (cfg.mempool_fee_alert > 0 && next.fee_fast > 0) {
                    if (!s_fee_alerted && next.fee_fast <= cfg.mempool_fee_alert) {
                        notify::post(NOTIFY_MEMPOOL, "Mempool fast fee dropped to %.1f sat/vB (<= %u)",
                                     next.fee_fast, cfg.mempool_fee_alert);
                        s_fee_alerted = true;
                    } else if (s_fee_alerted && next.fee_fast > cfg.mempool_fee_alert * 1.25f + 2.0f) {
                        s_fee_alerted = false;
                    }
                } else {
                    s_fee_alerted = false;
                }
                static uint32_t s_last_pool_h = 0;
                if (next.mined[0].height > 0) {
                    if (s_last_pool_h == 0) {
                        s_last_pool_h = next.mined[0].height;
                    } else if (next.mined[0].height > s_last_pool_h) {
                        s_last_pool_h = next.mined[0].height;
                        if (cfg.mempool_pool_alert[0] && strcasestr(next.mined[0].pool, cfg.mempool_pool_alert)) {
                            notify::post(NOTIFY_MEMPOOL, "Block #%lu mined by %s (%.2f BTC fees)",
                                         (unsigned long) next.mined[0].height, next.mined[0].pool, next.mined[0].fees_btc);
                        }
                    }
                }
            } else {
                snprintf(g_state.mempool.error, sizeof(g_state.mempool.error), "Can't reach %.30s", cfg.mempool_url);
                wait = 20;
            }
        } else {
            wait = 5;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait * 1000));
    }
}

namespace mempool {
void start()
{
    // PSRAM stack: this task only does HTTP, never flash writes
    xTaskCreatePinnedToCoreWithCaps(mempool_task, "mempool", 8192, NULL, 3, &s_task, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}
void refresh_now()
{
    if (s_task) xTaskNotifyGive(s_task);
}
}
