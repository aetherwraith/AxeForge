#include "proxy.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "core/events.h"
#include "core/json_util.h"
#include "core/settings.h"
#include "core/state.h"
#include "net/wifi.h"
#include "stratum/pools.h"

static const char *TAG = "proxy";
#define PROXY_PORT 3334
#define MAX_CLIENTS 4
#define RX_BUF_SZ 512

struct ProxyClient {
    int fd = -1;
    bool subscribed = false;
    bool authorized = false;
    bool discard_line = false;
    uint8_t idx = 0;
    uint16_t fill = 0;
    char buf[RX_BUF_SZ];
    double sent_diff = 0;
};

static EXT_RAM_BSS_ATTR ProxyClient s_clients[MAX_CLIENTS];
static uint32_t s_shares = 0;

static void close_client(ProxyClient &c)
{
    if (c.fd >= 0) {
        close(c.fd);
        c.fd = -1;
    }
    c.subscribed = c.authorized = c.discard_line = false;
    c.fill = 0;
    c.sent_diff = 0;
}

static bool send_str(int fd, const char *s)
{
    size_t len = strlen(s), off = 0;
    int retries = 0;
    while (off < len) {
        int w = send(fd, s + off, len - off, 0);
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && ++retries <= 5) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (w <= 0) return false;
        off += (size_t) w;
        retries = 0;
    }
    return true;
}

static char *build_notify(const StratumJob &j, bool clean)
{
    if (j.fixed_root) return nullptr;  // SV2 standard channels have no coinbase to forward over SV1
    char prev_hex[65];
    work::bin2hex(j.prev_hash_raw, 32, prev_hex);
    const char *cb1 = j.coinb1 ? j.coinb1 : "";
    const char *cb2 = j.coinb2 ? j.coinb2 : "";
    const size_t cap = strlen(j.job_id) + strlen(cb1) + strlen(cb2) + (size_t) j.n_merkle * 68 + 256;
    char *msg = (char *) heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!msg) msg = (char *) malloc(cap);
    if (!msg) return nullptr;
    size_t n = 0;
    buf_printf(msg, cap, n, "{\"id\":null,\"method\":\"mining.notify\",\"params\":[\"%s\",\"%s\",\"%s\",\"%s\",[",
               j.job_id, prev_hex, cb1, cb2);
    for (int i = 0; i < j.n_merkle && n + 72 < cap - 64; i++) {
        char hx[65];
        work::bin2hex(j.merkle[i], 32, hx);
        buf_printf(msg, cap, n, "%s\"%s\"", i ? "," : "", hx);
    }
    buf_printf(msg, cap, n, "],\"%08lx\",\"%08lx\",\"%08lx\",%s]}\n",
               (unsigned long) j.version, (unsigned long) j.nbits, (unsigned long) j.ntime,
               clean ? "true" : "false");
    return msg;
}

static void send_job(ProxyClient &c, const char *notify_msg, const pools::JobInfo &info)
{
    if (!c.authorized || c.fd < 0 || !notify_msg) return;
    if (c.sent_diff != info.difficulty && info.difficulty > 0) {
        char dmsg[96];
        snprintf(dmsg, sizeof(dmsg), "{\"id\":null,\"method\":\"mining.set_difficulty\",\"params\":[%g]}\n", info.difficulty);
        if (!send_str(c.fd, dmsg)) {
            close_client(c);
            return;
        }
        c.sent_diff = info.difficulty;
    }
    if (!send_str(c.fd, notify_msg)) close_client(c);
}

static void handle_line(ProxyClient &c, const char *line, int up_pool, const StratumJob &job, const pools::JobInfo &info, bool have_job)
{
    cJSON *j = json_parse(line);
    if (!j) return;
    cJSON *id = cJSON_GetObjectItem(j, "id");
    long id_val = cJSON_IsNumber(id) ? id->valueint : 0;
    const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(j, "method"));
    cJSON *params = cJSON_GetObjectItem(j, "params");
    char resp[256];
    if (method && !strcmp(method, "mining.subscribe")) {
        if (!have_job || job.fixed_root || info.en2_len < 2) {
            snprintf(resp, sizeof(resp), "{\"id\":%ld,\"result\":null,\"error\":[20,\"upstream not ready\",null]}\n", id_val);
            send_str(c.fd, resp);
            cJSON_Delete(j);
            return;
        }
        c.subscribed = true;
        int en2_len = info.en2_len - 1;
        char en1[72];
        snprintf(en1, sizeof(en1), "%sa%x", info.en1, (unsigned) (c.idx & 0x0f));
        snprintf(resp, sizeof(resp),
                 "{\"id\":%ld,\"result\":[[[\"mining.set_difficulty\",\"1\"],[\"mining.notify\",\"1\"]],\"%s\",%d],\"error\":null}\n",
                 id_val, en1, en2_len);
        send_str(c.fd, resp);
    } else if (method && !strcmp(method, "mining.authorize")) {
        c.authorized = true;
        snprintf(resp, sizeof(resp), "{\"id\":%ld,\"result\":true,\"error\":null}\n", id_val);
        send_str(c.fd, resp);
        if (have_job) {
            char *notify_msg = build_notify(job, true);
            send_job(c, notify_msg, info);
            free(notify_msg);
        }
    } else if (method && !strcmp(method, "mining.configure")) {
        snprintf(resp, sizeof(resp), "{\"id\":%ld,\"result\":{\"version-rolling\":true,\"version-rolling.mask\":\"%08lx\"},\"error\":null}\n",
                 id_val, (unsigned long) (info.version_mask ? info.version_mask : 0x1fffe000));
        send_str(c.fd, resp);
    } else if (method && !strcmp(method, "mining.submit") && c.subscribed && c.authorized &&
               cJSON_IsArray(params) && cJSON_GetArraySize(params) >= 5) {
        const char *job_id = cJSON_GetStringValue(cJSON_GetArrayItem(params, 1));
        const char *en2 = cJSON_GetStringValue(cJSON_GetArrayItem(params, 2));
        const char *ntime = cJSON_GetStringValue(cJSON_GetArrayItem(params, 3));
        const char *nonce = cJSON_GetStringValue(cJSON_GetArrayItem(params, 4));
        const char *ver = cJSON_GetArraySize(params) >= 6 ? cJSON_GetStringValue(cJSON_GetArrayItem(params, 5)) : nullptr;
        bool ok = false;
        const size_t want_en2_hex = info.en2_len >= 2 ? (size_t) (info.en2_len - 1) * 2 : 0;
        if (job_id && en2 && ntime && nonce && up_pool >= 0 && want_en2_hex && strlen(en2) == want_en2_hex) {
            char full_en2[68];
            snprintf(full_en2, sizeof(full_en2), "a%x%s", (unsigned) (c.idx & 0x0f), en2);
            ok = pools::submit_raw(up_pool, job_id, full_en2, ntime, nonce, ver);
        }
        if (ok) s_shares++;
        snprintf(resp, sizeof(resp), "{\"id\":%ld,\"result\":%s,\"error\":null}\n", id_val, ok ? "true" : "false");
        send_str(c.fd, resp);
    }
    cJSON_Delete(j);
}

static void proxy_task(void *)
{
    int lfd = -1;
    int cur_pool = -1;
    uint32_t cur_gen = 0;
    StratumJob cur_job = {};
    pools::JobInfo cur_info = {};
    bool have_job = false;

    while (true) {
        if (!settings::get().stratum_proxy || !wifi::connected()) {
            for (auto &c : s_clients) close_client(c);
            if (lfd >= 0) {
                close(lfd);
                lfd = -1;
            }
            if (have_job) {
                free(cur_job.coinb1);
                free(cur_job.coinb2);
                cur_job = {};
                cur_pool = -1;
                cur_gen = 0;
                have_job = false;
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (lfd < 0) {
            lfd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
            if (lfd >= 0) {
                int one = 1;
                setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
                fcntl(lfd, F_SETFL, fcntl(lfd, F_GETFL, 0) | O_NONBLOCK);
                struct sockaddr_in sa = {};
                sa.sin_family = AF_INET;
                sa.sin_port = htons(PROXY_PORT);
                sa.sin_addr.s_addr = htonl(INADDR_ANY);
                if (bind(lfd, (struct sockaddr *) &sa, sizeof(sa)) != 0 || listen(lfd, MAX_CLIENTS) != 0) {
                    close(lfd);
                    lfd = -1;
                    vTaskDelay(pdMS_TO_TICKS(2000));
                    continue;
                }
                ESP_LOGI(TAG, "Stratum LAN proxy listening on :%d", PROXY_PORT);
            }
        }
        // Check upstream job updates
        int p = pools::active_pool();
        if (p < 0 && have_job) {
            free(cur_job.coinb1);
            free(cur_job.coinb2);
            cur_job = {};
            cur_pool = -1;
            cur_gen = 0;
            have_job = false;
        }
        if (p >= 0 && (p != cur_pool || pools::generation(p) != cur_gen)) {
            uint32_t gen = (p == cur_pool) ? cur_gen : 0;
            StratumJob next_job = {};
            pools::JobInfo next_info = {};
            if (pools::fetch_job(p, next_job, next_info, &gen)) {
                bool en_changed = have_job && (p != cur_pool || strcmp(cur_info.en1, next_info.en1) != 0 ||
                                               cur_info.en2_len != next_info.en2_len);
                free(cur_job.coinb1);
                free(cur_job.coinb2);
                cur_job = next_job;
                cur_info = next_info;
                cur_pool = p;
                cur_gen = gen;
                have_job = true;
                if (en_changed) {
                    // Upstream extranonce changed (reconnect/failover): drop clients so they re-subscribe cleanly.
                    for (auto &c : s_clients) close_client(c);
                } else {
                    bool any_auth = false;
                    for (auto &c : s_clients)
                        if (c.fd >= 0 && c.authorized) { any_auth = true; break; }
                    if (any_auth) {
                        char *notify_msg = build_notify(cur_job, cur_job.clean);
                        for (auto &c : s_clients) send_job(c, notify_msg, cur_info);
                        free(notify_msg);
                    }
                }
            }
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        int maxfd = lfd;
        if (lfd >= 0) FD_SET(lfd, &rfds);
        for (auto &c : s_clients) {
            if (c.fd >= 0) {
                FD_SET(c.fd, &rfds);
                if (c.fd > maxfd) maxfd = c.fd;
            }
        }
        struct timeval tv = {0, 250000};
        if (select(maxfd + 1, &rfds, nullptr, nullptr, &tv) > 0) {
            if (lfd >= 0 && FD_ISSET(lfd, &rfds)) {
                int cfd = accept(lfd, nullptr, nullptr);
                if (cfd >= 0) {
                    int slot = -1;
                    for (int i = 0; i < MAX_CLIENTS; i++)
                        if (s_clients[i].fd < 0) { slot = i; break; }
                    if (slot >= 0) {
                        int one = 1;
                        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                        setsockopt(cfd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
                        fcntl(cfd, F_SETFL, fcntl(cfd, F_GETFL, 0) | O_NONBLOCK);
                        s_clients[slot].fd = cfd;
                        s_clients[slot].idx = (uint8_t) slot;
                        s_clients[slot].fill = 0;
                        s_clients[slot].subscribed = s_clients[slot].authorized = false;
                        s_clients[slot].sent_diff = 0;
                    } else {
                        close(cfd);
                    }
                }
            }
            for (auto &c : s_clients) {
                if (c.fd < 0 || !FD_ISSET(c.fd, &rfds)) continue;
                int r = recv(c.fd, c.buf + c.fill, RX_BUF_SZ - 1 - c.fill, 0);
                if (r <= 0) {
                    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                    close_client(c);
                    continue;
                }
                c.fill += (uint16_t) r;
                c.buf[c.fill] = 0;
                char *start = c.buf, *nl;
                while (c.fd >= 0 && (nl = strchr(start, '\n')) != nullptr) {
                    *nl = 0;
                    if (c.discard_line) {
                        c.discard_line = false;
                    } else if (nl > start) {
                        handle_line(c, start, cur_pool, cur_job, cur_info, have_job);
                    }
                    start = nl + 1;
                }
                if (c.fd < 0) continue;
                size_t rem = strlen(start);
                if (start != c.buf) memmove(c.buf, start, rem + 1);
                if (rem >= RX_BUF_SZ - 1) {
                    rem = 0;
                    c.discard_line = true;
                }
                c.fill = (uint16_t) rem;
            }
        }
    }
}

static TaskHandle_t s_task = nullptr;

static void ensure_task()
{
    if (s_task) return;
    xTaskCreatePinnedToCoreWithCaps(proxy_task, "sproxy", 6144, NULL, 3, &s_task, 0, MALLOC_CAP_SPIRAM);
}

namespace proxy {

void start()
{
    events::on_settings(events::DOM_PROXY, [](uint32_t) {
        if (settings::get().stratum_proxy) ensure_task();
    });
    if (settings::get().stratum_proxy) ensure_task();
}

uint8_t client_count()
{
    uint8_t n = 0;
    for (const auto &c : s_clients)
        if (c.fd >= 0) n++;
    return n;
}

uint32_t shares_forwarded() { return s_shares; }

} // namespace proxy
