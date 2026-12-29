#include "pools.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_transport.h"
#include "esp_transport_ssl.h"
#include "esp_transport_tcp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <time.h>

// Part of tcp_transport, but only declared in its private header in IDF 5.3.
extern "C" int esp_transport_get_socket(esp_transport_handle_t t);

extern "C" {
#include "libbase58.h"
#include "sv2_noise.h"
#include "sv2_protocol.h"
}

#include "asic/bm13xx.h"
#include "core/settings.h"
#include "core/incidents.h"
#include "core/state.h"
#include "mining/miner.h"
#include "mining/work.h"
#include "net/wifi.h"
#include "core/json_util.h"  // depth-limited parse for untrusted JSON

static const char *TAG = "pools";

// Extranonce sizes are the pool's to choose, within what the coinbase builder
// handles: extranonce2 1..16 bytes, extranonce1 up to 32 bytes of hex.
#define EN2_MIN 1
#define EN2_MAX 16

static bool valid_en1(const char *s)
{
    size_t n = strlen(s);
    if (n % 2 || n > 64) return false;
    for (size_t i = 0; i < n; i++)
        if (!isxdigit((unsigned char) s[i])) return false;
    return true;
}

// Difficulty as shown in the UI and API: whole, rounded up.
static uint32_t shown_diff(double d) { return d >= 4294967295.0 ? UINT32_MAX : (uint32_t) ceil(d); }

// A pool that pays its miners in the coinbase sends one output for each: at
// thousands of them a job is hundreds of kB. V1 starts small and grows with the
// lines that come; SV2's buffer holds the largest job the protocol can carry
// (two 64 kB coinbase halves, 255 branches). Both live in PSRAM.
#define V1_RX_BUF 8192
#define V1_RX_MAX (1024 * 1024)
#define SV2_RX_BUF (32 + 255 * 32 + 2 * (2 + 65535))
#define ID_CONFIGURE 1
#define ID_SUBSCRIBE 2
#define ID_AUTHORIZE 3
#define ID_SUGGEST 4
#define ID_EXTRANONCE 5
#define ID_CHIP_AUTH_BASE 10  // + chip; more than any board has chips, below the submit ids
#define ID_SUBMIT_BASE 100
#define SUGGEST_DIFF 1024
#define DEFAULT_VERSION_MASK 0x1fffe000
// Pools send new work every 30-60 s, so three silent minutes means the pool has
// stopped serving us; pools tend to write a silent miner off not long after.
#define IDLE_RECONNECT_S 180
// The socket can stay open while the pool has stopped serving this miner in two
// ways the idle timer can't see, because something still arrives: shares sent
// but never answered, or (Stratum V1, where pools send work every 30-60 s) no
// new work. Either for this long reconnects, as a restart would.
#define UNANSWERED_S 300
#define NO_WORK_S 600
#define HASHRATE_WINDOW_S 600

struct Pool {
    int idx = 0;
    TaskHandle_t task = nullptr;
    volatile bool restart = false;
    SemaphoreHandle_t lock = nullptr;     // job template
    SemaphoreHandle_t io = nullptr;       // transport writes (and V1 reads)
    esp_transport_handle_t t = nullptr;
    sv2_noise_ctx_t *noise = nullptr;
    PoolProto proto = PoolProto::V1;

    StratumJob job;
    bool have_job = false;
    uint32_t gen = 0;
    bool clean = false;
    char en1[67] = "";
    int en2_len = 4;
    bool subscribed = false;
    uint32_t version_mask = DEFAULT_VERSION_MASK;
    double diff = SUGGEST_DIFF;  // pools may send fractional difficulties
    uint32_t submit_id = ID_SUBMIT_BASE;
    uint32_t chip_ok = 0;        // chips whose own worker the pool accepted
    int64_t submit_t_us = 0;
    volatile uint32_t work_s = 0;        // uptime of the last new job
    volatile uint32_t unanswered_s = 0;  // uptime of the oldest share not yet answered, 0: none

    // SV2 channel
    uint32_t channel_id = 0;
    uint32_t group_id = 0;
    bool bad_subscribe = false;  // the pool's extranonce reply was invalid: disconnect
    bool channel_closed = false;  // pool sent CloseChannel: reconnect
    uint32_t seq = 0;
    uint8_t ext_prefix[32] = {};
    uint8_t ext_prefix_len = 0;
    uint8_t ext_size = 0;
    uint8_t prev_hash[32] = {};
    uint8_t lag_prev[32] = {};   // last previous-block hash seen from this pool
    bool lag_have = false;
    uint32_t prev_nbits = 0;
    bool has_prev = false;
    sv2_ext_job_t *pending[SV2_PENDING_JOBS_SIZE] = {};
    // The pool can't fit its coinbase in an extended job: use a standard channel,
    // where it sends only the merkle root. Kept until the pools are changed.
    volatile bool standard = false;
    sv2_pending_job_t pending_std[SV2_PENDING_JOBS_SIZE] = {};

    // hashrate estimate from accepted work
    double work_window = 0;
    int64_t window_start_us = 0;
};

static EXT_RAM_BSS_ATTR Pool s_pools[AF_MAX_POOLS];

static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = (char *) heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!d) d = (char *) malloc(n);
    if (!d) return nullptr;
    memcpy(d, s, n);
    return d;
}

static void swap_words(const uint8_t *in, uint8_t *out)
{
    for (int i = 0; i < 32; i += 4) {
        out[i] = in[i + 3];
        out[i + 1] = in[i + 2];
        out[i + 2] = in[i + 1];
        out[i + 3] = in[i];
    }
}

static void set_status(Pool &p, const char *fmt, const char *arg = "")
{
    snprintf(g_state.pools[p.idx].status, sizeof(g_state.pools[p.idx].status), fmt, arg);
}

// New-block lag: when a pool's previous-block hash changes, how long after the
// first pool it came. Work on the old block is wasted, so this is the number that
// tells a slow pool from a good one. It takes two pools to measure.
#define LAG_MAX_MS 30000  // longer than this it wasn't lag: the pool was down
static portMUX_TYPE s_lag_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_tip[32], s_old_tip[32];
static int64_t s_tip_us;

static void note_new_block(Pool &p, const uint8_t prev[32])
{
    if (p.lag_have && !memcmp(p.lag_prev, prev, 32)) return;
    bool first_job = !p.lag_have;  // just connected: it says nothing about lag
    memcpy(p.lag_prev, prev, 32);
    p.lag_have = true;

    int64_t now = esp_timer_get_time();
    uint32_t lag = 0;
    bool stale = false;
    portENTER_CRITICAL(&s_lag_mux);
    if (!memcmp(prev, s_tip, 32)) {
        lag = (uint32_t) ((now - s_tip_us) / 1000);
    } else if (!memcmp(prev, s_old_tip, 32)) {
        stale = true;
    } else {
        memcpy(s_old_tip, s_tip, 32);
        memcpy(s_tip, prev, 32);
        s_tip_us = now;
    }
    portEXIT_CRITICAL(&s_lag_mux);
    if (first_job || stale || lag > LAG_MAX_MS) return;

    PoolState &ps = g_state.pools[p.idx];
    ps.lag_ms = ps.lag_blocks ? (ps.lag_ms * 7 + lag) / 8 : lag;
    ps.lag_blocks++;
    if (!lag) ps.lag_first++;
}

// Publishes a new template and wakes the job task on clean jobs.
static void publish(Pool &p, StratumJob &j, const char *coinb1_hex, const char *coinb2_hex)
{
    char *c1 = dup_str(coinb1_hex);
    char *c2 = dup_str(coinb2_hex);
    if ((coinb1_hex && !c1) || (coinb2_hex && !c2)) {
        free(c1);
        free(c2);
        return;
    }
    p.work_s = g_state.uptime_s;
    note_new_block(p, j.prev_hash_raw);
    xSemaphoreTake(p.lock, portMAX_DELAY);
    free(p.job.coinb1);
    free(p.job.coinb2);
    p.job = j;
    p.job.coinb1 = c1;
    p.job.coinb2 = c2;
    p.have_job = p.job.coinb1 && p.job.coinb2;  // no memory for it: wait for the next one
    p.gen++;
    if (j.clean) p.clean = true;
    xSemaphoreGive(p.lock);
    g_state.pools[p.idx].diff = shown_diff(p.diff);
    if (j.clean) miner::kick();
}

// What is wrong with a pool that still talks to us, or null (see UNANSWERED_S).
static const char *pool_stuck(Pool &p)
{
    const uint32_t now = g_state.uptime_s, u = p.unanswered_s, w = p.work_s;
    if (u && now - u > UNANSWERED_S) return "shares unanswered for 5 min";
    if (p.proto != PoolProto::V2 && w && now - w > NO_WORK_S) return "no new work for 10 min";
    return nullptr;
}

static bool watchdog_reconnect(Pool &p)
{
    const char *why = pool_stuck(p);
    if (!why) return false;
    ESP_LOGW(TAG, "pool %d: watchdog: %s, reconnecting", p.idx + 1, why);
    snprintf(g_state.wd_last, sizeof(g_state.wd_last), "pool %d: %s", p.idx + 1, why);
    g_state.wd_pool++;
    incidents::add(incidents::Pool, "Pool %d reconnected: %s", p.idx + 1, why);
    set_status(p, "Watchdog: %s, reconnecting", why);
    return true;
}

static void on_share_result(Pool &p, bool ok, const char *err)
{
    p.unanswered_s = 0;
    PoolState &ps = g_state.pools[p.idx];
    if (ps.q_reset) {
        ps.q_bits = 0;
        ps.q_n = ps.q_rej_pct = ps.answer_n = 0;
        ps.answer_ms = 0;
        ps.q_reset = false;
    }
    if (p.submit_t_us) {
        ps.ping_ms = (uint32_t) ((esp_timer_get_time() - p.submit_t_us) / 1000);
        ps.answer_ms = ps.answer_n ? (ps.answer_ms * 7 + ps.ping_ms) / 8 : ps.ping_ms;
        if (ps.answer_n < 255) ps.answer_n++;
    }
    ps.q_bits = ((ps.q_bits << 1) | (ok ? 0 : 1)) & ((1ULL << 50) - 1);
    if (ps.q_n < 50) ps.q_n++;
    ps.q_rej_pct = (uint8_t) (__builtin_popcountll(ps.q_bits) * 100 / ps.q_n);
    if (ok) {
        ps.consec_rej = 0;
        ps.demote_until_s = 0;
        ps.accepted++;
        g_state.shares_accepted++;
        static uint32_t s_last_share_log_s = 0;
        if (!settings::get().quiet_shares || g_state.uptime_s - s_last_share_log_s >= 30) {
            s_last_share_log_s = g_state.uptime_s;
            ESP_LOGI(TAG, "[%d] share accepted", p.idx);
        }
        ps.last_share_s = g_state.uptime_s;
        ps.accepted_work += p.diff;
        int64_t now = esp_timer_get_time();
        if (!p.window_start_us) p.window_start_us = now;
        p.work_window += p.diff;
        double secs = (now - p.window_start_us) / 1e6;
        if (secs > 30) ps.ghs = (float) (p.work_window * 4294967296.0 / secs / 1e9);
        if (secs > HASHRATE_WINDOW_S) {  // slide: keep half the history
            p.work_window /= 2;
            p.window_start_us = now - (int64_t) (secs / 2 * 1e6);
        }
    } else {
        ps.rejected++;
        g_state.shares_rejected++;
        if (err) {
            if (strcasestr(err, "stale") || strcasestr(err, "job")) {
                ps.stale++;
                g_state.shares_stale++;
            } else if (strcasestr(err, "dup")) {
                ps.dup++;
                g_state.shares_dup++;
            }
        }
        if (ps.consec_rej < 255) ps.consec_rej++;
        if (ps.consec_rej >= 5 || ps.ping_ms >= 2000) {
            ps.demote_until_s = g_state.uptime_s + 120;
            ESP_LOGW(TAG, "pool %d: demoting 120s (consec_rej=%u, ping=%lums)",
                     p.idx + 1, ps.consec_rej, (unsigned long) ps.ping_ms);
        }
        ESP_LOGW(TAG, "pool %d: share rejected: %s", p.idx + 1, err ? err : "?");
    }
}

// ------------------------------------------------------------------ transport
static bool transport_connect(Pool &p, const PoolCfg &cfg)
{
    p.t = (cfg.proto == PoolProto::V1Tls) ? esp_transport_ssl_init() : esp_transport_tcp_init();
    if (cfg.proto == PoolProto::V1Tls) esp_transport_ssl_crt_bundle_attach(p.t, esp_crt_bundle_attach);
    if (esp_transport_connect(p.t, cfg.url, cfg.port, 10000) < 0) {
        set_status(p, "Can't connect to %s", cfg.url);
        ESP_LOGE(TAG, "pool %d: connect %s:%u failed", p.idx + 1, cfg.url, cfg.port);
        esp_transport_destroy(p.t);
        p.t = nullptr;
        return false;
    }
    // Shares are small writes; with Nagle on they can sit waiting for the pool's
    // delayed ACK (tens of ms). Covers V1 as well as SV2.
    int fd = esp_transport_get_socket(p.t);
    int one = 1;
    if (fd < 0 || setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0)
        ESP_LOGW(TAG, "pool %d: could not set TCP_NODELAY", p.idx + 1);
    if (fd >= 0) {
        int idle = 30, intvl = 10, cnt = 3;
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    }
    return true;
}

static void transport_close(Pool &p)
{
    xSemaphoreTake(p.io, portMAX_DELAY);
    if (p.noise) {
        sv2_noise_destroy(p.noise);
        p.noise = nullptr;
    }
    if (p.t) {
        esp_transport_close(p.t);
        esp_transport_destroy(p.t);
        p.t = nullptr;
    }
    xSemaphoreGive(p.io);
    for (auto &j : p.pending) {
        if (j) sv2_ext_job_free(j);
        j = nullptr;
    }
    for (auto &j : p.pending_std) j.valid = false;
    p.has_prev = false;
}

// "address.rig" -> "address.rig-chip2", "address" -> "address.chip2"
static void chip_worker(const char *user, int chip, char *out, size_t len)
{
    snprintf(out, len, "%s%schip%d", user, strchr(user, '.') ? "-" : ".", chip + 1);
}

static bool send_line(Pool &p, const char *line)
{
    xSemaphoreTake(p.io, portMAX_DELAY);
    bool ok = p.t && esp_transport_write(p.t, line, strlen(line), 5000) == (int) strlen(line);
    xSemaphoreGive(p.io);
    return ok;
}

static bool send_frame(Pool &p, const uint8_t *frame, int len)
{
    xSemaphoreTake(p.io, portMAX_DELAY);
    bool ok = p.noise && p.t && sv2_noise_send(p.noise, p.t, frame, len) == 0;
    xSemaphoreGive(p.io);
    return ok;
}

// ------------------------------------------------------------------ Stratum V1
static void v1_notify(Pool &p, cJSON *params)
{
    if (!cJSON_IsArray(params) || cJSON_GetArraySize(params) < 9) return;
    const char *f[8];
    for (int i = 0; i < 8; i++) {
        if (i == 4) continue;
        cJSON *it = cJSON_GetArrayItem(params, i);
        if (!cJSON_IsString(it)) return;
        f[i] = it->valuestring;
    }
    cJSON *branches = cJSON_GetArrayItem(params, 4);
    if (!cJSON_IsArray(branches)) return;

    StratumJob j;
    strncpy(j.job_id, f[0], sizeof(j.job_id) - 1);
    work::hex2bin(f[1], j.prev_hash_raw, 32);
    j.n_merkle = cJSON_GetArraySize(branches);
    if (j.n_merkle > MAX_MERKLE_BRANCHES) return;
    for (int i = 0; i < j.n_merkle; i++) {
        cJSON *b = cJSON_GetArrayItem(branches, i);
        if (!cJSON_IsString(b)) return;
        work::hex2bin(b->valuestring, j.merkle[i], 32);
    }
    j.version = strtoul(f[5], NULL, 16);
    j.nbits = strtoul(f[6], NULL, 16);
    j.ntime = strtoul(f[7], NULL, 16);
    j.clean = cJSON_IsTrue(cJSON_GetArrayItem(params, 8));
    publish(p, j, f[2], f[3]);
    ESP_LOGI(TAG, "pool %d: job %s clean=%d", p.idx + 1, j.job_id, j.clean);
}

static void v1_message(Pool &p, const char *line)
{
    cJSON *root = json_parse(line);
    if (!root) return;
    cJSON *method = cJSON_GetObjectItem(root, "method");
    cJSON *params = cJSON_GetObjectItem(root, "params");
    cJSON *id = cJSON_GetObjectItem(root, "id");
    cJSON *result = cJSON_GetObjectItem(root, "result");

    if (cJSON_IsString(method)) {
        const char *m = method->valuestring;
        if (!strcmp(m, "mining.notify")) {
            v1_notify(p, params);
        } else if (!strcmp(m, "mining.set_difficulty")) {
            cJSON *d = cJSON_GetArrayItem(params, 0);
            if (cJSON_IsNumber(d)) {
                // keep the fraction: truncating 1500.7 to 1500 submits shares the pool rejects
                p.diff = d->valuedouble < 1 ? 1 : d->valuedouble;
                g_state.pools[p.idx].diff = shown_diff(p.diff);
            }
        } else if (!strcmp(m, "mining.set_version_mask")) {
            cJSON *v = cJSON_GetArrayItem(params, 0);
            if (cJSON_IsString(v)) p.version_mask = strtoul(v->valuestring, NULL, 16);
        } else if (!strcmp(m, "mining.set_extranonce")) {
            cJSON *en1 = cJSON_GetArrayItem(params, 0);
            cJSON *en2 = cJSON_GetArrayItem(params, 1);
            if (cJSON_IsString(en1) && cJSON_IsNumber(en2) && valid_en1(en1->valuestring) &&
                en2->valuedouble >= EN2_MIN && en2->valuedouble <= EN2_MAX) {
                xSemaphoreTake(p.lock, portMAX_DELAY);
                snprintf(p.en1, sizeof(p.en1), "%s", en1->valuestring);
                p.en2_len = en2->valueint;
                p.clean = true;
                xSemaphoreGive(p.lock);
                ESP_LOGI(TAG, "[%d] extranonce updated (len=%d)", p.idx, p.en2_len);
            }
        }
    } else if (cJSON_IsNumber(id)) {
        int rid = id->valueint;
        if (rid == ID_CONFIGURE && cJSON_IsObject(result)) {
            cJSON *mask = cJSON_GetObjectItem(result, "version-rolling.mask");
            if (cJSON_IsString(mask)) p.version_mask = strtoul(mask->valuestring, NULL, 16);
        } else if (rid == ID_SUBSCRIBE && cJSON_IsArray(result) && !p.subscribed) {
            // once per connection: a later "reply" would swap extranonce1 under work in flight
            cJSON *en1 = cJSON_GetArrayItem(result, 1);
            cJSON *en2 = cJSON_GetArrayItem(result, 2);
            // a negative or oversized extranonce2 would make the coinbase builder
            // write outside its buffers: refuse the pool rather than mine for it
            if (cJSON_IsString(en1) && cJSON_IsNumber(en2) && valid_en1(en1->valuestring) &&
                en2->valuedouble >= EN2_MIN && en2->valuedouble <= EN2_MAX) {
                xSemaphoreTake(p.lock, portMAX_DELAY);
                snprintf(p.en1, sizeof(p.en1), "%s", en1->valuestring);
                p.en2_len = en2->valueint;
                p.subscribed = true;
                xSemaphoreGive(p.lock);
            } else {
                ESP_LOGE(TAG, "pool %d: pool sent an invalid extranonce (extranonce2 size must be %d-%d bytes)", p.idx + 1,
                         EN2_MIN, EN2_MAX);
                set_status(p, "Pool sent an invalid extranonce");
                p.bad_subscribe = true;  // the V1 loop drops the connection
            }
        } else if (rid == ID_AUTHORIZE) {
            if (!cJSON_IsTrue(result)) set_status(p, "Worker rejected - check address");
        } else if (rid >= ID_CHIP_AUTH_BASE && rid < ID_CHIP_AUTH_BASE + AF_NUM_ASICS) {
            // a refused chip keeps submitting under the normal worker
            if (cJSON_IsTrue(result)) {
                p.chip_ok |= 1u << (rid - ID_CHIP_AUTH_BASE);
                g_state.pools[p.idx].chip_workers++;
            } else {
                ESP_LOGW(TAG, "pool %d: pool refused the worker for chip %d", p.idx + 1, rid - ID_CHIP_AUTH_BASE + 1);
            }
        } else if (rid >= ID_SUBMIT_BASE) {
            char *err = cJSON_IsTrue(result) ? nullptr : cJSON_PrintUnformatted(cJSON_GetObjectItem(root, "error"));
            on_share_result(p, cJSON_IsTrue(result), err);
            free(err);
        }
    }
    cJSON_Delete(root);
}

static void run_v1(Pool &p, const PoolCfg &cfg)
{
    char line[512];
    const esp_app_desc_t *app = esp_app_get_description();
    // a new connection's subscribe reply sets these; nothing from the last one carries over
    xSemaphoreTake(p.lock, portMAX_DELAY);
    p.en1[0] = 0;
    p.en2_len = 4;
    p.subscribed = false;
    xSemaphoreGive(p.lock);
    snprintf(line, sizeof(line),
             "{\"id\":%d,\"method\":\"mining.configure\",\"params\":[[\"version-rolling\"],"
             "{\"version-rolling.mask\":\"ffffffff\"}]}\n"
             "{\"id\":%d,\"method\":\"mining.subscribe\",\"params\":[\"AxeForge/%s\"]}\n"
             "{\"id\":%d,\"method\":\"mining.extranonce.subscribe\",\"params\":[]}\n",
             ID_CONFIGURE, ID_SUBSCRIBE, app->version, ID_EXTRANONCE);
    send_line(p, line);
    char eff_user[sizeof(PoolCfg::user)];
    settings::pool_user(p.idx, eff_user, sizeof(eff_user));
    char u_esc[192], p_esc[128];
    json_escape(eff_user, u_esc, sizeof(u_esc));
    json_escape(cfg.pass, p_esc, sizeof(p_esc));
    uint32_t sdiff = cfg.suggest_diff ? cfg.suggest_diff : SUGGEST_DIFF;
    snprintf(line, sizeof(line),
             "{\"id\":%d,\"method\":\"mining.authorize\",\"params\":[\"%s\",\"%s\"]}\n"
             "{\"id\":%d,\"method\":\"mining.suggest_difficulty\",\"params\":[%lu]}\n",
             ID_AUTHORIZE, u_esc, p_esc, ID_SUGGEST, (unsigned long) sdiff);
    send_line(p, line);
    p.chip_ok = 0;
    g_state.pools[p.idx].chip_workers = 0;
    if (settings::get().chip_workers && AF_NUM_ASICS > 1) {
        for (int c = 0; c < AF_NUM_ASICS; c++) {
            char worker[112], w_esc[192];
            chip_worker(eff_user, c, worker, sizeof(worker));
            json_escape(worker, w_esc, sizeof(w_esc));
            snprintf(line, sizeof(line), "{\"id\":%d,\"method\":\"mining.authorize\",\"params\":[\"%s\",\"%s\"]}\n",
                     ID_CHIP_AUTH_BASE + c, w_esc, p_esc);
            send_line(p, line);
        }
    }
    g_state.pools[p.idx].connected = true;
    p.lag_have = false;
    p.work_s = g_state.uptime_s;
    p.unanswered_s = 0;
    set_status(p, cfg.proto == PoolProto::V1Tls ? "Connected (TLS)" : "Connected");

    int cap = V1_RX_BUF, fill = 0, tls_zero = 0;
    char *buf = (char *) heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = (char *) malloc(cap);
    int64_t last_rx = esp_timer_get_time();
    p.bad_subscribe = false;
    while (buf && !p.restart && !p.bad_subscribe) {
        if (watchdog_reconnect(p)) break;
        // poll without the lock so submits are never blocked behind a read
        int ready = esp_transport_poll_read(p.t, 1000);
        if (ready < 0) break;
        if (ready == 0) {
            if (esp_timer_get_time() - last_rx > IDLE_RECONNECT_S * 1000000LL) {
                ESP_LOGW(TAG, "pool %d: idle too long, reconnecting", p.idx + 1);
                break;
            }
            continue;
        }
        xSemaphoreTake(p.io, portMAX_DELAY);
        int n = esp_transport_read(p.t, buf + fill, cap - 1 - fill, 100);
        xSemaphoreGive(p.io);
        if (n < 0 || (n == 0 && ready > 0 && (cfg.proto == PoolProto::V1 || ++tls_zero >= 3))) {
            set_status(p, "Connection closed");
            break;
        }
        if (n == 0) continue;
        tls_zero = 0;
        last_rx = esp_timer_get_time();
        char *start = buf, *from = buf + fill, *nl;  // what was there before has no line end
        fill += n;
        buf[fill] = 0;
        while ((nl = strchr(from, '\n')) != NULL) {
            *nl = 0;
            if (nl > start) v1_message(p, start);
            start = from = nl + 1;
        }
        fill = strlen(start);
        memmove(buf, start, fill + 1);
        if (fill >= cap - 1) {
            char *more = nullptr;
            if (cap < V1_RX_MAX) {
                more = (char *) heap_caps_realloc(buf, cap * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!more) more = (char *) realloc(buf, cap * 2);
            }
            if (!more) {
                ESP_LOGE(TAG, "pool %d: a message over %d kB", p.idx + 1, cap / 1024);
                set_status(p, "Pool's job is too large");
                break;
            }
            buf = more;
            cap *= 2;
        }
    }
    free(buf);
}

// ------------------------------------------------------------------ Stratum V2
static bool decode_authority_key(const char *b58, uint8_t out[32])
{
    uint8_t decoded[64];
    size_t len = sizeof(decoded);
    if (!b58tobin(decoded, &len, b58, 0) || len != 38) return false;
    uint8_t *d = decoded + (sizeof(decoded) - len);  // b58tobin right-aligns
    if (d[0] != 0x01 || d[1] != 0x00) return false;
    uint8_t chk[32];
    work::dsha256(d, 34, chk);
    if (memcmp(chk, d + 34, 4) != 0) return false;
    memcpy(out, d + 2, 32);
    return true;
}

static void v2_publish_ext(Pool &p, sv2_ext_job_t *ej)
{
    StratumJob j;
    snprintf(j.job_id, sizeof(j.job_id), "%lu", (unsigned long) ej->job_id);
    swap_words(ej->prev_hash, j.prev_hash_raw);  // template expects the V1 wire order
    j.n_merkle = ej->merkle_path_count > MAX_MERKLE_BRANCHES ? MAX_MERKLE_BRANCHES : ej->merkle_path_count;
    memcpy(j.merkle, ej->merkle_path, j.n_merkle * 32);
    j.version = ej->version;
    j.nbits = ej->nbits;
    j.ntime = ej->ntime;
    j.clean = ej->clean_jobs;

    // coinb1 = prefix + extranonce prefix; the miner rolls ext_size bytes after it
    size_t l1 = ej->coinbase_prefix_len + ej->extranonce_prefix_len;
    char *h1 = (char *) heap_caps_malloc(l1 * 2 + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!h1) h1 = (char *) malloc(l1 * 2 + 1);
    char *h2 = (char *) heap_caps_malloc(ej->coinbase_suffix_len * 2 + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!h2) h2 = (char *) malloc(ej->coinbase_suffix_len * 2 + 1);
    if (!h1 || !h2) {
        free(h1);
        free(h2);
        return;
    }
    work::bin2hex(ej->coinbase_prefix, ej->coinbase_prefix_len, h1);
    work::bin2hex(ej->extranonce_prefix, ej->extranonce_prefix_len, h1 + ej->coinbase_prefix_len * 2);
    work::bin2hex(ej->coinbase_suffix, ej->coinbase_suffix_len, h2);
    xSemaphoreTake(p.lock, portMAX_DELAY);
    p.en1[0] = 0;
    p.en2_len = p.ext_size;
    xSemaphoreGive(p.lock);
    publish(p, j, h1, h2);
    free(h1);
    free(h2);
    ESP_LOGI(TAG, "pool %d: SV2 job %lu", p.idx + 1, (unsigned long) ej->job_id);
}

// A standard channel's job: the merkle root is all there is.
static void v2_publish_std(Pool &p, uint32_t job_id, uint32_t version, const uint8_t root[32], uint32_t ntime)
{
    StratumJob j;
    snprintf(j.job_id, sizeof(j.job_id), "%lu", (unsigned long) job_id);
    swap_words(p.prev_hash, j.prev_hash_raw);
    j.version = version;
    j.nbits = p.prev_nbits;
    j.ntime = ntime;
    j.clean = true;
    j.fixed_root = true;
    memcpy(j.root, root, 32);
    j.t_us = esp_timer_get_time();
    xSemaphoreTake(p.lock, portMAX_DELAY);
    p.en1[0] = 0;
    p.en2_len = 0;
    xSemaphoreGive(p.lock);
    publish(p, j, "", "");
    ESP_LOGI(TAG, "pool %d: SV2 job %lu (standard)", p.idx + 1, (unsigned long) job_id);
}

// The pool refused or closed the extended channel. True when its coinbase is the
// reason and a standard channel can take over: the next connection opens one.
static bool v2_wants_standard(Pool &p, const char *reason)
{
    if (p.standard || !strstr(reason, "coinbase")) return false;
    if (settings::get().payout_mode == 1) {
        // without a coinbase there is nothing for the payout check to look at
        ESP_LOGW(TAG, "pool %d: no standard channel while the payout check is enforced", p.idx + 1);
        return false;
    }
    ESP_LOGW(TAG, "pool %d: %s: a standard channel instead", p.idx + 1, reason);
    p.standard = true;
    return true;
}

static void v2_activate(Pool &p, sv2_ext_job_t *ej)
{
    memcpy(ej->prev_hash, p.prev_hash, 32);
    ej->nbits = p.prev_nbits;
    ej->clean_jobs = true;
    v2_publish_ext(p, ej);
    sv2_ext_job_free(ej);
}

static void v2_message(Pool &p, uint8_t type, const uint8_t *pl, int len)
{
    uint32_t channel;
    switch (type) {
    case SV2_MSG_NEW_MINING_JOB: {
        uint32_t job_id, ntime, version;
        bool now;
        uint8_t root[32];
        if (!p.standard || sv2_parse_new_mining_job(pl, len, &channel, &job_id, &now, &ntime, &version, root) != 0) return;
        if (channel != p.channel_id) return;
        if (now && p.has_prev) {
            v2_publish_std(p, job_id, version, root, ntime);
        } else {  // future job
            sv2_pending_job_t &f = p.pending_std[job_id % SV2_PENDING_JOBS_SIZE];
            f.job_id = job_id;
            f.version = version;
            memcpy(f.merkle_root, root, 32);
            f.valid = true;
        }
        break;
    }
    case SV2_MSG_NEW_EXTENDED_MINING_JOB: {
        if (p.standard) return;  // for a group we don't take part in
        sv2_ext_job_t *ej = sv2_parse_new_extended_mining_job(pl, len, &channel);
        if (!ej) return;
        if (!ej->version_rolling_allowed) {
            set_status(p, "Pool forbids version rolling");
            sv2_ext_job_free(ej);
            p.channel_closed = true;  // reconnect with exponential backoff
            return;
        }
        ej->extranonce_prefix_len = p.ext_prefix_len;
        memcpy(ej->extranonce_prefix, p.ext_prefix, p.ext_prefix_len);
        if (ej->ntime > 0 && p.has_prev) {
            v2_activate(p, ej);  // active now
        } else {
            int slot = ej->job_id % SV2_PENDING_JOBS_SIZE;  // future job
            if (p.pending[slot]) sv2_ext_job_free(p.pending[slot]);
            p.pending[slot] = ej;
        }
        break;
    }
    case SV2_MSG_SET_NEW_PREV_HASH: {
        uint32_t job_id, ntime, nbits;
        uint8_t prev[32];
        if (sv2_parse_set_new_prev_hash(pl, len, &channel, &job_id, prev, &ntime, &nbits) != 0) return;
        memcpy(p.prev_hash, prev, 32);
        p.prev_nbits = nbits;
        p.has_prev = true;
        int slot = job_id % SV2_PENDING_JOBS_SIZE;
        sv2_pending_job_t &f = p.pending_std[slot];
        if (p.standard) {
            if (f.valid && f.job_id == job_id) v2_publish_std(p, job_id, f.version, f.merkle_root, ntime);
            f.valid = false;
            break;
        }
        sv2_ext_job_t *ej = p.pending[slot];
        if (ej && ej->job_id == job_id) {
            p.pending[slot] = nullptr;
            ej->ntime = ntime;
            v2_activate(p, ej);
        }
        break;
    }
    case SV2_MSG_SET_EXTRANONCE_PREFIX: {
        uint8_t pfx[32], plen;
        if (sv2_parse_set_extranonce_prefix(pl, len, &channel, pfx, &plen) == 0) {
            // Spec 5.3.10: a prefix addressed to a group channel MUST be ignored.
            if (channel != p.channel_id) {
                ESP_LOGW(TAG, "pool %d: ignoring extranonce prefix for channel %lu (ours is %lu)", p.idx + 1,
                         (unsigned long) channel, (unsigned long) p.channel_id);
                break;
            }
            // prefix + rolled bytes must still fit the 32-byte extranonce
            if (plen + p.ext_size > 32) {
                ESP_LOGE(TAG, "pool %d: pool sent a %u-byte extranonce prefix, too long", p.idx + 1, plen);
                set_status(p, "Pool sent an invalid extranonce");
                p.bad_subscribe = true;  // the SV2 loop drops the connection
                break;
            }
            memcpy(p.ext_prefix, pfx, plen);
            p.ext_prefix_len = plen;
        }
        break;
    }
    case SV2_MSG_SET_TARGET: {
        uint8_t target[32];
        if (sv2_parse_set_target(pl, len, &channel, target) == 0) {
            p.diff = sv2_target_to_diff(target);
            g_state.pools[p.idx].diff = shown_diff(p.diff);
        }
        break;
    }
    case SV2_MSG_SUBMIT_SHARES_SUCCESS: {
        uint32_t count = 0;
        if (sv2_parse_submit_shares_success(pl, len, &channel, &count) == 0) {
            if (count > 1000) count = 1000;
            for (uint32_t i = 0; i < count; i++) on_share_result(p, true, nullptr);
        }
        break;
    }
    case SV2_MSG_SUBMIT_SHARES_ERROR: {
        uint32_t seq;
        char code[64] = "";
        sv2_parse_submit_shares_error(pl, len, &channel, &seq, code, sizeof(code));
        on_share_result(p, false, code);
        break;
    }
    case SV2_MSG_CLOSE_CHANNEL: {
        // The pool can end the channel and keep the connection open; without a
        // channel there is no new work, so treat it as a disconnect.
        char reason[64] = "";
        if (sv2_parse_close_channel(pl, len, &channel, reason, sizeof(reason)) != 0) break;
        if (channel != p.channel_id && (p.group_id == 0 || channel != p.group_id)) break;
        ESP_LOGW(TAG, "pool %d: pool closed SV2 channel %lu: %s", p.idx + 1, (unsigned long) channel, reason);
        if (v2_wants_standard(p, reason)) set_status(p, "Switching to a standard channel");
        else set_status(p, "Channel closed by pool: %s", reason);
        p.channel_closed = true;
        break;
    }
    default:
        break;
    }
}

// Hashrate announced in OpenExtendedMiningChannel; pools size the starting
// difficulty from it. Before the first power-up there is no measured figure,
// so work it out from the frequency the chips will be started at.
static float nominal_hashrate()
{
    float ghs = g_state.expected_ghs;
    if (ghs <= 0) {
        const Settings &s = settings::get();
        float mhz = s.tuned_freq ? s.tuned_freq : s.freq_mhz;
        ghs = mhz * (float) asic::SMALL_CORES * AF_NUM_ASICS / 1000.0f;
    }
    return ghs * 1e9f;
}

static bool v2_recv(Pool &p, uint8_t *hdr, uint8_t *buf, int *len)
{
    return sv2_noise_recv(p.noise, p.t, hdr, buf, SV2_RX_BUF, len) == 0;
}

static void run_v2(Pool &p, const PoolCfg &cfg)
{
    uint8_t key[32];
    bool have_key = cfg.sv2_key[0] && decode_authority_key(cfg.sv2_key, key);
    if (cfg.sv2_key[0] && !have_key) {
        set_status(p, "Invalid SV2 authority key");
        vTaskDelay(pdMS_TO_TICKS(30000));
        return;
    }
    p.noise = sv2_noise_create();
    if (!p.noise || sv2_noise_handshake(p.noise, p.t, have_key ? key : nullptr) != 0) {
        set_status(p, "SV2 handshake failed");
        return;
    }

    uint8_t *buf = (uint8_t *) heap_caps_malloc(SV2_RX_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = (uint8_t *) malloc(SV2_RX_BUF);
    if (!buf) {
        set_status(p, "Out of memory");
        return;
    }
    const bool standard = p.standard;
    uint8_t hdr[6];
    int len = 0;
    sv2_frame_header_t fh;
    const esp_app_desc_t *app = esp_app_get_description();

    int n = sv2_build_setup_connection(buf, SV2_RX_BUF, cfg.url, cfg.port, "AxeForge", asic::MODEL, app->version, "",
                                       SV2_SETUP_FLAGS_REQUIRES_VERSION_ROLLING |
                                           (standard ? SV2_SETUP_FLAGS_REQUIRES_STANDARD_JOBS : 0));
    if (n < 0 || !send_frame(p, buf, n) || !v2_recv(p, hdr, buf, &len)) goto out;
    sv2_parse_frame_header(hdr, &fh);
    if (fh.msg_type == SV2_MSG_SETUP_CONNECTION_ERROR) {
        uint32_t eflags = 0;
        char code[64] = "";
        sv2_parse_setup_connection_error(buf, len, &eflags, code, sizeof(code));
        ESP_LOGW(TAG, "pool %d: SV2 setup refused: %s (flags 0x%lx)", p.idx + 1, code, (unsigned long) eflags);
        set_status(p, code[0] ? "SV2 setup refused: %s" : "SV2 setup refused", code);
        goto out;
    }
    if (fh.msg_type != SV2_MSG_SETUP_CONNECTION_SUCCESS) {
        set_status(p, "SV2 setup refused");
        goto out;
    }
    {
        // We offered version 2 only, and we roll version bits, so a pool that
        // picks another version or forbids rolling cannot be mined correctly.
        uint16_t ver = 0;
        uint32_t sflags = 0;
        if (sv2_parse_setup_connection_success(buf, len, &ver, &sflags) != 0) {
            ESP_LOGE(TAG, "pool %d: SV2 setup reply too short (%d bytes)", p.idx + 1, len);
            set_status(p, "SV2 setup reply unreadable");
            goto out;
        }
        if (ver != 2) {
            ESP_LOGE(TAG, "pool %d: pool chose SV2 version %u, we offered 2", p.idx + 1, ver);
            set_status(p, "Pool chose an unsupported SV2 version");
            goto out;
        }
        if (sflags & SV2_SETUP_SUCCESS_FLAGS_REQUIRES_FIXED_VERSION) {
            ESP_LOGE(TAG, "pool %d: pool requires a fixed version (flags 0x%lx), we roll version bits", p.idx + 1,
                     (unsigned long) sflags);
            set_status(p, "Pool forbids version rolling");
            goto out;
        }
    }

    {
        float hs = nominal_hashrate();
        char eff_user[sizeof(PoolCfg::user)];
        settings::pool_user(p.idx, eff_user, sizeof(eff_user));
        ESP_LOGI(TAG, "pool %d: SV2 nominal hashrate %.0f GH/s", p.idx + 1, hs / 1e9f);
        n = standard ? sv2_build_open_standard_mining_channel(buf, SV2_RX_BUF, 1, eff_user, hs)
                     : sv2_build_open_extended_mining_channel(buf, SV2_RX_BUF, 1, eff_user, hs, 6);
    }
    if (n < 0 || !send_frame(p, buf, n) || !v2_recv(p, hdr, buf, &len)) goto out;
    sv2_parse_frame_header(hdr, &fh);
    if (fh.msg_type != (standard ? SV2_MSG_OPEN_STANDARD_MINING_CHANNEL_SUCCESS
                                 : SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL_SUCCESS)) {
        uint32_t req;
        char code[64] = "";  // request id and reason: laid out as CloseChannel
        if (fh.msg_type == SV2_MSG_OPEN_MINING_CHANNEL_ERROR &&
            sv2_parse_close_channel(buf, len, &req, code, sizeof(code)) == 0 && v2_wants_standard(p, code))
            set_status(p, "Switching to a standard channel");
        else
            set_status(p, code[0] ? "SV2 channel refused: %s" : "SV2 channel refused - check worker", code);
        goto out;
    }
    if (standard) {
        uint32_t req, group;
        uint8_t target[32];
        if (sv2_parse_open_channel_success(buf, len, &req, &p.channel_id, target, p.ext_prefix, &p.ext_prefix_len,
                                           &group) != 0)
            goto out;
        p.ext_size = 0;
        p.diff = sv2_target_to_diff(target);
        p.seq = 0;
        p.group_id = group;
        p.channel_closed = false;
        p.bad_subscribe = false;
    } else {
        uint32_t req, group;
        uint16_t ext_size;
        uint8_t target[32];
        if (sv2_parse_open_extended_channel_success(buf, len, &req, &p.channel_id, target, &ext_size, p.ext_prefix,
                                                    &p.ext_prefix_len, &group) != 0)
            goto out;
        // the miner rolls ext_size bytes after the prefix: 1..16, and both within 32
        if (ext_size < EN2_MIN || ext_size > EN2_MAX || p.ext_prefix_len + ext_size > 32) {
            ESP_LOGE(TAG, "pool %d: pool sent an invalid extranonce size %u (prefix %u)", p.idx + 1, ext_size,
                     p.ext_prefix_len);
            set_status(p, "Pool sent an invalid extranonce");
            goto out;
        }
        p.ext_size = (uint8_t) ext_size;
        p.diff = sv2_target_to_diff(target);
        p.seq = 0;
        p.group_id = group;
        p.channel_closed = false;
        p.bad_subscribe = false;
    }
    p.version_mask = DEFAULT_VERSION_MASK;
    g_state.pools[p.idx].connected = true;
    p.lag_have = false;
    g_state.pools[p.idx].diff = shown_diff(p.diff);
    set_status(p, have_key ? "Connected (SV2, verified)" : "Connected (SV2, encrypted)");
    ESP_LOGI(TAG, "pool %d: SV2 %s channel %lu open, diff %.2f", p.idx + 1, standard ? "standard" : "extended",
             (unsigned long) p.channel_id, p.diff);

    {
        // Same rule as V1: a pool that has sent nothing for this long has stopped
        // giving us work, even if the socket still looks open.
        int64_t last_rx = esp_timer_get_time();
        p.work_s = g_state.uptime_s;
        p.unanswered_s = 0;
        while (!p.restart && !p.channel_closed && !p.bad_subscribe) {
            if (watchdog_reconnect(p)) break;
            int ready = esp_transport_poll_read(p.t, 1000);
            if (ready < 0) break;
            if (ready == 0) {
                if (esp_timer_get_time() - last_rx > IDLE_RECONNECT_S * 1000000LL) {
                    ESP_LOGW(TAG, "pool %d: idle too long, reconnecting", p.idx + 1);
                    set_status(p, "Pool silent, reconnecting");
                    break;
                }
                continue;
            }
            if (!v2_recv(p, hdr, buf, &len)) {
                set_status(p, "Connection closed");
                break;
            }
            last_rx = esp_timer_get_time();
            sv2_parse_frame_header(hdr, &fh);
            // A message from a protocol extension reuses mining message types,
            // so it must not be read as one. Pools only send them after
            // RequestExtensions, which we never send: skip them.
            if ((fh.extension_type & ~SV2_CHANNEL_MSG_FLAG) != 0) continue;
            v2_message(p, fh.msg_type, buf, len);
        }
    }
out:
    free(buf);
}

// ------------------------------------------------------------------ task
static void pool_task(void *arg)
{
    Pool &p = *(Pool *) arg;
    PoolState &ps = g_state.pools[p.idx];
    int backoff_s = 2;

    while (true) {
        p.restart = false;
        PoolCfg cfg = settings::get().pools[p.idx];  // copy: settings may change under us
        ps.enabled = cfg.enabled && cfg.url[0] && cfg.user[0];
        ps.proto = (uint8_t) cfg.proto;
        strncpy(ps.host, cfg.url, sizeof(ps.host) - 1);
        if (!ps.enabled) {
            set_status(p, cfg.enabled ? "Missing host or worker" : "Disabled");
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);  // woken by reconfigure()
            continue;
        }
        if (!wifi::connected()) {
            set_status(p, "Waiting for Wi-Fi");
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        // With certificate date checks on, TLS cannot succeed before the clock is set
        if (cfg.proto == PoolProto::V1Tls && time(NULL) < 1704067200) {
            set_status(p, "Waiting for the clock (NTP) to check the pool certificate");
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        set_status(p, "Connecting...");
        p.proto = cfg.proto;
        p.diff = cfg.suggest_diff ? cfg.suggest_diff : SUGGEST_DIFF;
        p.version_mask = DEFAULT_VERSION_MASK;
        if (transport_connect(p, cfg)) {
            backoff_s = 2;
            if (cfg.proto == PoolProto::V2) run_v2(p, cfg);
            else run_v1(p, cfg);
        }
        ps.connected = false;
        xSemaphoreTake(p.lock, portMAX_DELAY);
        p.have_job = false;
        xSemaphoreGive(p.lock);
        // results for this connection's jobs would be stale (or carry the old
        // extranonce) on the next one
        miner::forget_pool(p.idx);
        transport_close(p);
        if (!p.restart) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(backoff_s * 1000));
            if (backoff_s < 60) backoff_s *= 2;
        }
    }
}

static void spawn_pool(Pool &p)
{
    if (p.task) return;
    char name[12];
    snprintf(name, sizeof(name), "pool%d", p.idx);
    // SV2 handshake (secp256k1) needs a deep stack; keep it in PSRAM so
    // internal RAM stays free for DMA. Pool tasks never touch flash.
    xTaskCreatePinnedToCoreWithCaps(pool_task, name, 12288, &p, 5, &p.task, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}

namespace pools {

void start()
{
    const Settings &s = settings::get();
    for (int i = 0; i < AF_MAX_POOLS; i++) {
        Pool &p = s_pools[i];
        p.idx = i;
        p.lock = xSemaphoreCreateMutex();
        p.io = xSemaphoreCreateMutex();
        const PoolCfg &cfg = s.pools[i];
        g_state.pools[i].enabled = cfg.enabled && cfg.url[0] && cfg.user[0];
        g_state.pools[i].proto = (uint8_t) cfg.proto;
        strncpy(g_state.pools[i].host, cfg.url, sizeof(g_state.pools[i].host) - 1);
        if (cfg.enabled && cfg.url[0]) {
            spawn_pool(p);
        } else {
            set_status(p, cfg.enabled ? "Missing host or worker" : "Disabled");
        }
    }
}

void reconfigure()
{
    const Settings &s = settings::get();
    for (auto &p : s_pools) {
        p.standard = false;
        p.restart = true;
        const PoolCfg &cfg = s.pools[p.idx];
        if (!p.task && cfg.enabled && cfg.url[0]) {
            spawn_pool(p);
        } else if (!p.task) {
            g_state.pools[p.idx].enabled = false;
            g_state.pools[p.idx].proto = (uint8_t) cfg.proto;
            strncpy(g_state.pools[p.idx].host, cfg.url, sizeof(g_state.pools[p.idx].host) - 1);
            set_status(p, cfg.enabled ? "Missing host or worker" : "Disabled");
        } else {
            xTaskNotifyGive(p.task);
        }
    }
}

bool ready(int i)
{
    Pool &p = s_pools[i];
    return g_state.pools[i].connected && p.have_job && (p.proto == PoolProto::V2 || p.subscribed);
}

bool fetch_job(int i, StratumJob &out, JobInfo &info, uint32_t *gen)
{
    Pool &p = s_pools[i];
    bool got = false;
    xSemaphoreTake(p.lock, portMAX_DELAY);
    if (p.have_job && p.gen != *gen) {
        out = p.job;
        out.coinb1 = dup_str(p.job.coinb1);
        out.coinb2 = dup_str(p.job.coinb2);
        if (!out.coinb1 || !out.coinb2) {
            free(out.coinb1);
            free(out.coinb2);
            xSemaphoreGive(p.lock);
            return false;
        }
        strcpy(info.en1, p.en1);
        info.en2_len = p.en2_len;
        info.version_mask = p.version_mask;
        info.difficulty = p.diff;
        *gen = p.gen;
        got = true;
    }
    xSemaphoreGive(p.lock);
    return got;
}

uint32_t generation(int i) { return s_pools[i].gen; }

bool take_clean_flag(int i)
{
    Pool &p = s_pools[i];
    xSemaphoreTake(p.lock, portMAX_DELAY);
    bool c = p.clean;
    p.clean = false;
    xSemaphoreGive(p.lock);
    return c;
}

void submit(int i, const Work &w, uint32_t nonce, uint32_t version, int chip)
{
    Pool &p = s_pools[i];
    if (!g_state.pools[i].connected) return;
    p.submit_t_us = esp_timer_get_time();
    if (!p.unanswered_s) p.unanswered_s = g_state.uptime_s ? g_state.uptime_s : 1;
    if (p.proto == PoolProto::V2) {
        uint8_t en2[32];
        size_t en2_len = work::hex2bin(w.extranonce2, en2, sizeof(en2));
        uint8_t frame[128];
        xSemaphoreTake(p.lock, portMAX_DELAY);
        uint32_t seq = p.seq++;
        xSemaphoreGive(p.lock);
        if (p.standard) {
            int n = sv2_build_submit_shares_standard(frame, sizeof(frame), p.channel_id, seq,
                                                     strtoul(w.job_id, NULL, 10), nonce, w.ntime, version);
            if (n > 0) send_frame(p, frame, n);
            return;
        }
        int n = sv2_build_submit_shares_extended(frame, sizeof(frame), p.channel_id, seq,
                                                 strtoul(w.job_id, NULL, 10), nonce, w.ntime, version, en2,
                                                 (uint8_t) en2_len);
        if (n > 0) send_frame(p, frame, n);
        return;
    }
    char line[384], worker[112], u_esc[192], eff_user[sizeof(PoolCfg::user)];
    settings::pool_user(i, eff_user, sizeof(eff_user));
    const char *user = eff_user;
    if (chip >= 0 && chip < AF_NUM_ASICS && (p.chip_ok & (1u << chip))) {
        chip_worker(eff_user, chip, worker, sizeof(worker));
        user = worker;
    }
    json_escape(user, u_esc, sizeof(u_esc));
    xSemaphoreTake(p.lock, portMAX_DELAY);
    uint32_t sid = p.submit_id++;
    xSemaphoreGive(p.lock);
    snprintf(line, sizeof(line),
             "{\"id\":%lu,\"method\":\"mining.submit\",\"params\":[\"%s\",\"%s\",\"%s\",\"%08lx\",\"%08lx\",\"%08lx\"]}\n",
             (unsigned long) sid, u_esc, w.job_id, w.extranonce2,
             (unsigned long) w.ntime, (unsigned long) nonce, (unsigned long) (version & w.version_mask));
    send_line(p, line);
}

int active_pool()
{
    for (int i = 0; i < AF_MAX_POOLS; i++)
        if (ready(i)) return i;
    return -1;
}

bool submit_raw(int i, const char *job_id, const char *en2_hex, const char *ntime_hex,
                const char *nonce_hex, const char *version_hex)
{
    if (i < 0 || i >= AF_MAX_POOLS || !g_state.pools[i].connected) return false;
    Pool &p = s_pools[i];
    xSemaphoreTake(p.lock, portMAX_DELAY);
    PoolProto proto = p.proto;
    uint32_t chan = p.channel_id;
    uint32_t seq = p.seq++;
    uint32_t sid = p.submit_id++;
    uint32_t jver = p.job.version;
    uint32_t vmask = p.version_mask ? p.version_mask : 0x1fffe000u;
    xSemaphoreGive(p.lock);
    p.submit_t_us = esp_timer_get_time();
    if (!p.unanswered_s) p.unanswered_s = g_state.uptime_s ? g_state.uptime_s : 1;
    if (proto == PoolProto::V2) {
        uint8_t en2[32];
        size_t en2_len = work::hex2bin(en2_hex, en2, sizeof(en2));
        uint8_t frame[128];
        uint32_t ntime = (uint32_t) strtoul(ntime_hex, NULL, 16);
        uint32_t nonce = (uint32_t) strtoul(nonce_hex, NULL, 16);
        uint32_t ver = (version_hex && version_hex[0]) ? ((jver & ~vmask) | ((uint32_t) strtoul(version_hex, NULL, 16) & vmask)) : jver;
        int n = sv2_build_submit_shares_extended(frame, sizeof(frame), chan, seq,
                                                 strtoul(job_id, NULL, 10), nonce, ntime, ver, en2, (uint8_t) en2_len);
        return n > 0 && send_frame(p, frame, n);
    }
    auto is_hex = [](const char *s, size_t max_len) {
        if (!s || !s[0]) return false;
        size_t n = 0;
        for (; s[n]; n++) {
            char c = s[n];
            if (n >= max_len || !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
                return false;
        }
        return true;
    };
    if (!is_hex(en2_hex, 64) || !is_hex(ntime_hex, 8) || !is_hex(nonce_hex, 8)) return false;
    char line[384], u_esc[192], j_esc[80], eff_user[sizeof(PoolCfg::user)];
    settings::pool_user(i, eff_user, sizeof(eff_user));
    json_escape(eff_user, u_esc, sizeof(u_esc));
    json_escape(job_id, j_esc, sizeof(j_esc));
    if (version_hex && version_hex[0]) {
        uint32_t ver = (uint32_t) strtoul(version_hex, NULL, 16) & vmask;
        snprintf(line, sizeof(line),
                 "{\"id\":%lu,\"method\":\"mining.submit\",\"params\":[\"%s\",\"%s\",\"%s\",\"%s\",\"%s\",\"%08lx\"]}\n",
                 (unsigned long) sid, u_esc, j_esc, en2_hex, ntime_hex, nonce_hex, (unsigned long) ver);
    } else {
        snprintf(line, sizeof(line),
                 "{\"id\":%lu,\"method\":\"mining.submit\",\"params\":[\"%s\",\"%s\",\"%s\",\"%s\",\"%s\"]}\n",
                 (unsigned long) sid, u_esc, j_esc, en2_hex, ntime_hex, nonce_hex);
    }
    return send_line(p, line);
}

bool test_connect(const char *host, uint16_t port, uint8_t proto, int *ms)
{
    if (!host || !host[0] || !port) return false;
    esp_transport_handle_t t = (proto == (uint8_t) PoolProto::V1Tls) ? esp_transport_ssl_init() : esp_transport_tcp_init();
    if (!t) return false;
    if (proto == (uint8_t) PoolProto::V1Tls) esp_transport_ssl_crt_bundle_attach(t, esp_crt_bundle_attach);
    int64_t t0 = esp_timer_get_time();
    bool ok = esp_transport_connect(t, host, port, 3000) >= 0;
    if (ms) *ms = (int) ((esp_timer_get_time() - t0) / 1000);
    esp_transport_close(t);
    esp_transport_destroy(t);
    return ok;
}

} // namespace pools
