#include "swarm.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "nvs.h"

#include "core/board_config.h"
#include "core/incidents.h"
#include "core/settings.h"
#include "core/state.h"
#include "net/http_util.h"
#include "net/wifi.h"
#include "core/json_util.h"  // depth-limited parse for untrusted JSON

static const char *TAG = "swarm";

#define MAX_PEERS 24
#define POLL_S 15
#define HTTP_TIMEOUT_MS 2500
#define MAX_BODY 24576
// lwIP has 16 sockets in all (CONFIG_LWIP_MAX_SOCKETS), shared with the web
// server and pools; probing more at once starves them and the fetches below.
#define SCAN_BATCH 8
#define SCAN_CONNECT_MS 600
#define NVS_NS "af_swarm"

struct Peer {
    char ip[16];
    char name[33];
    char worker[33];    // pool worker name, the part after the address
    char kind[12];      // "AxeOS" (also NerdQAxe stock) or "AxeForge"
    char model[32];
    char version[24];
    float ghs, temp, power;
    uint32_t uptime_s;
    double best;
    uint32_t accepted, rejected;
    bool online;
    uint32_t seen_s;    // our uptime when it last answered
    uint8_t misses;     // polls in a row without an answer
    uint32_t next_s;    // after OFFLINE_MISSES misses: not polled again before this uptime
};

// A member that stopped answering is asked every OFFLINE_POLL_S instead of every
// POLL_S: each failed connect blocks the task and ESP-IDF logs it as an error.
#define OFFLINE_MISSES 3
#define OFFLINE_POLL_S 300

static EXT_RAM_BSS_ATTR Peer s_peers[MAX_PEERS];
static int s_count = 0;
static SemaphoreHandle_t s_lock;
static volatile bool s_scan = false, s_scanning = false;
// swarm control: the action asked for, and what each miner answered
static volatile int s_action = 0;  // index into ACTIONS + 1, 0 = none
static bool s_acting = false;
static char s_action_result[512] = "";
struct Action {
    const char *name, *path, *body, *done;
};
static const Action ACTIONS[] = {
    {"restart", "/api/restart", "", "restarting"},
    {"update", "/api/update", "", "updating"},
    {"quiet_on", "/api/settings", "{\"quieton\":true}", "quiet hours on"},
    {"quiet_off", "/api/settings", "{\"quieton\":false}", "quiet hours off"},
    {"identify", "/api/identify", "", "blinking"},
    {"preset_eco", "/api/settings", "{\"atune\":true,\"tgoal\":2,\"overclock\":false}", "eco preset"},
    {"preset_bal", "/api/settings", "{\"atune\":true,\"tgoal\":0,\"overclock\":false}", "balanced preset"},
    {"preset_max", "/api/settings", "{\"atune\":true,\"tgoal\":0,\"overclock\":true,\"confirm\":\"OVERCLOCK\"}", "max preset"},
    {"copy", "/api/settings", nullptr, "settings copied"},  // body from request_copy
    {"boost", "/api/boost", "{\"hours\":2}", "at full power for 2 h"},
    {"boost_off", "/api/boost", "{\"hours\":0}", "boost off"},
    {"rollout", nullptr, "", ""},  // run_rollout
};
static volatile bool s_stop = false;
static char *s_copy_body;  // PSRAM, set by request_copy
static TaskHandle_t s_task;

namespace {
struct Lock {
    Lock() { xSemaphoreTake(s_lock, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_lock); }
};
}

// Strict dotted quad. inet_aton also takes short and octal forms and ignores
// anything after a space, which then breaks the URL built from it.
static bool valid_ip(const char *ip)
{
    if (!ip || strlen(ip) > 15) return false;
    int parts = 0, val = -1;
    for (const char *p = ip;; p++) {
        if (*p >= '0' && *p <= '9') {
            if (val == 0) return false;  // leading zero: inet_aton would read it as octal
            val = (val < 0 ? 0 : val * 10) + (*p - '0');
            if (val > 255) return false;
        } else if (*p == '.' || *p == 0) {
            if (val < 0) return false;
            parts++;
            val = -1;
            if (*p == 0) break;
        } else {
            return false;
        }
    }
    in_addr a;
    return parts == 4 && inet_aton(ip, &a) && a.s_addr != 0;
}

// ------------------------------------------------------------------ storage
// add()/remove() run on the swarm task too, whose stack is in PSRAM and must not
// touch flash: they mark the list, and the monitor task writes it (flush()).
static volatile bool s_dirty = false;

static void save() { s_dirty = true; }

static void write_list()
{
    char buf[MAX_PEERS * 16 + 1] = "";
    {
        Lock l;
        for (int i = 0; i < s_count; i++) {
            if (i) strcat(buf, ",");
            strcat(buf, s_peers[i].ip);
        }
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "ips", buf);
    nvs_commit(h);
    nvs_close(h);
}

static void load()
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    char buf[MAX_PEERS * 16 + 1] = "";
    size_t len = sizeof(buf);
    if (nvs_get_str(h, "ips", buf, &len) == ESP_OK) {
        for (char *t = strtok(buf, ","); t && s_count < MAX_PEERS; t = strtok(NULL, ",")) {
            if (!valid_ip(t)) continue;
            memset(&s_peers[s_count], 0, sizeof(Peer));
            strcpy(s_peers[s_count].ip, t);
            s_count++;
        }
    }
    nvs_close(h);
}

// ------------------------------------------------------------------ polling
static double num(cJSON *o, const char *k)
{
    cJSON *v = cJSON_GetObjectItem(o, k);
    if (cJSON_IsNumber(v)) return v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring) {
        // older AxeOS reports best difficulty as "4.38G"
        char *end;
        double d = strtod(v->valuestring, &end);
        switch (*end) {
        case 'k': case 'K': d *= 1e3; break;
        case 'M': d *= 1e6; break;
        case 'G': d *= 1e9; break;
        case 'T': d *= 1e12; break;
        case 'P': d *= 1e15; break;
        }
        return d;
    }
    return 0;
}

static void str(cJSON *o, const char *k, char *dst, size_t len)
{
    cJSON *v = cJSON_GetObjectItem(o, k);
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) snprintf(dst, len, "%s", v->valuestring);
}

static http::Session &peer_sess(const char *ip)
{
    static struct {
        char ip[16];
        http::Session hs;
    } s_cache[6];
    static int s_rr = 0;
    for (auto &c : s_cache)
        if (strcmp(c.ip, ip) == 0) return c.hs;
    int idx = s_rr++ % 6;
    s_cache[idx].hs.reset();
    snprintf(s_cache[idx].ip, sizeof(s_cache[idx].ip), "%s", ip);
    return s_cache[idx].hs;
}

// AxeOS (Bitaxe, NerdQAxe stock) API. False if the device doesn't speak it.
static bool fetch_axeos(const char *ip, Peer &p, bool use_sess = true)
{
    char url[48];
    snprintf(url, sizeof(url), "http://%s/api/system/info", ip);
    char *body = use_sess ? peer_sess(ip).get(url, MAX_BODY, HTTP_TIMEOUT_MS, true)
                          : http::get(url, MAX_BODY, HTTP_TIMEOUT_MS, true);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    if (j && cJSON_GetObjectItem(j, "hashRate")) {
        strcpy(p.kind, "AxeOS");
        str(j, "hostname", p.name, sizeof(p.name));
        char user[96] = "";
        str(j, "stratumUser", user, sizeof(user));
        settings::worker_of(user, p.worker, sizeof(p.worker));
        str(j, "deviceModel", p.model, sizeof(p.model));
        if (!p.model[0]) {
            // stock Bitaxe AxeOS has no deviceModel here, but a board number and chip
            char board[8] = "", chip[12] = "";
            str(j, "boardVersion", board, sizeof(board));
            str(j, "ASICModel", chip, sizeof(chip));
            if (board[0]) snprintf(p.model, sizeof(p.model), "Bitaxe %s (%s)", board, chip);
            else snprintf(p.model, sizeof(p.model), "%s", chip);
        }
        str(j, "version", p.version, sizeof(p.version));
        p.ghs = num(j, "hashRate");
        p.temp = num(j, "temp");
        p.power = num(j, "power");
        p.uptime_s = (uint32_t) num(j, "uptimeSeconds");
        p.best = num(j, "bestDiff");
        p.accepted = (uint32_t) num(j, "sharesAccepted");
        p.rejected = (uint32_t) num(j, "sharesRejected");
        cJSON_Delete(j);
        return true;
    }
    cJSON_Delete(j);
    return false;
}

// AxeForge API. False if the device doesn't speak it.
static bool fetch_axeforge(const char *ip, Peer &p, bool use_sess = true)
{
    char url[48];
    snprintf(url, sizeof(url), "http://%s/api/status", ip);
    char *body = use_sess ? peer_sess(ip).get(url, MAX_BODY, HTTP_TIMEOUT_MS, true)
                          : http::get(url, MAX_BODY, HTTP_TIMEOUT_MS, true);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    if (j && cJSON_GetObjectItem(j, "hashrate") && cJSON_GetObjectItem(j, "board")) {
        strcpy(p.kind, "AxeForge");
        str(j, "hostname", p.name, sizeof(p.name));
        if (!p.name[0]) snprintf(p.name, sizeof(p.name), "axeforge-%s", strrchr(ip, '.') + 1);  // older AxeForge
        str(j, "worker", p.worker, sizeof(p.worker));
        str(j, "board", p.model, sizeof(p.model));
        str(j, "version", p.version, sizeof(p.version));
        p.ghs = num(j, "hashrate");
        p.temp = num(j, "chipTemp");
        p.power = num(j, "power");
        p.uptime_s = (uint32_t) num(j, "uptime");
        cJSON *pool = cJSON_GetObjectItem(j, "pool");
        if (pool) {
            p.best = num(pool, "bestDiff");
            p.accepted = (uint32_t) num(pool, "accepted");
            p.rejected = (uint32_t) num(pool, "rejected");
        }
        cJSON_Delete(j);
        return true;
    }
    cJSON_Delete(j);
    return false;
}

// Fills `p` from whichever API the device speaks. False if it isn't a miner.
// A peer already known as AxeForge is asked on its own API first: probing it with
// /api/system/info every poll left a 404 and two warnings in its log every 15 s.
static bool fetch(const char *ip, Peer &p, const char *known_kind = "", bool use_sess = true)
{
    if (!strcmp(known_kind, "AxeForge")) return fetch_axeforge(ip, p, use_sess) || fetch_axeos(ip, p, use_sess);
    return fetch_axeos(ip, p, use_sess) || fetch_axeforge(ip, p, use_sess);
}

static void poll_all()
{
    char ips[MAX_PEERS][16], kinds[MAX_PEERS][12];
    bool skip[MAX_PEERS];
    int n;
    {
        Lock l;
        n = s_count;
        for (int i = 0; i < n; i++) {
            strcpy(ips[i], s_peers[i].ip);
            strcpy(kinds[i], s_peers[i].kind);
            skip[i] = s_peers[i].next_s && g_state.uptime_s < s_peers[i].next_s;
        }
    }
    for (int i = 0; i < n; i++) {
        if (skip[i]) continue;
        Peer p = {};
        strcpy(p.ip, ips[i]);
        bool ok = fetch(ips[i], p, kinds[i]);
        Lock l;
        for (int k = 0; k < s_count; k++) {
            if (strcmp(s_peers[k].ip, ips[i]) != 0) continue;
            if (ok) {
                p.online = true;
                p.seen_s = g_state.uptime_s;
                s_peers[k] = p;
            } else {
                s_peers[k].online = false;  // keep the last known name/model
                if (s_peers[k].misses < 255) s_peers[k].misses++;
                if (s_peers[k].misses >= OFFLINE_MISSES) s_peers[k].next_s = g_state.uptime_s + OFFLINE_POLL_S;
            }
        }
    }
}

// ------------------------------------------------------------------ scanning
// Non-blocking connects to port 80 across the /24, a batch at a time; only
// hosts with a web server are then asked whether they are miners.
static void scan()
{
    in_addr self;
    if (!inet_aton(g_state.ip, &self)) return;
    uint32_t base = ntohl(self.s_addr) & 0xFFFFFF00u;
    int found = 0;
    // Fast path: mDNS discovery for _http._tcp peers before the /24 subnet scan.
    mdns_result_t *mres = nullptr;
    if (mdns_query_ptr("_http", "_tcp", 1500, MAX_PEERS, &mres) == ESP_OK && mres) {
        for (mdns_result_t *r = mres; r; r = r->next) {
            if (r->port && r->port != 80) continue;
            for (mdns_ip_addr_t *a = r->addr; a; a = a->next) {
                if (a->addr.type != ESP_IPADDR_TYPE_V4) continue;
                if (a->addr.u_addr.ip4.addr == self.s_addr) continue;
                char ip[16];
                in_addr ia;
                ia.s_addr = a->addr.u_addr.ip4.addr;
                snprintf(ip, sizeof(ip), "%s", inet_ntoa(ia));
                Peer p = {};
                strcpy(p.ip, ip);
                if (fetch(ip, p, "", false) && swarm::add(ip)) {
                    found++;
                    ESP_LOGI(TAG, "mDNS found %s %s at %s", p.kind, p.model, ip);
                }
                break;
            }
        }
        mdns_query_results_free(mres);
    }
    ESP_LOGI(TAG, "scanning %s/24", g_state.ip);
    int h = 1, stalls = 0;
    while (h < 255) {
        int fds[SCAN_BATCH];
        uint32_t hosts[SCAN_BATCH];
        int n = 0;
        for (; n < SCAN_BATCH && h < 255; h++) {
            uint32_t ip = base | h;
            if (htonl(ip) == self.s_addr) continue;
            int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (fd < 0) break;  // out of sockets: this host starts the next batch
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            sockaddr_in a = {};
            a.sin_family = AF_INET;
            a.sin_port = htons(80);
            a.sin_addr.s_addr = htonl(ip);
            connect(fd, (sockaddr *) &a, sizeof(a));
            fds[n] = fd;
            hosts[n] = ip;
            n++;
        }
        if (n == 0) {
            // nothing free right now; wait for the web server or a pool to let go
            if (++stalls > 10) {
                ESP_LOGW(TAG, "scan stopped at .%d: no free sockets", h);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(SCAN_CONNECT_MS));
            continue;
        }
        stalls = 0;
        vTaskDelay(pdMS_TO_TICKS(SCAN_CONNECT_MS));
        // close the whole batch before fetching, so the fetches have sockets
        bool open[SCAN_BATCH];
        for (int i = 0; i < n; i++) {
            fd_set w;
            FD_ZERO(&w);
            FD_SET(fds[i], &w);
            timeval tv = {0, 0};
            int err = 0;
            socklen_t el = sizeof(err);
            open[i] = select(fds[i] + 1, NULL, &w, NULL, &tv) > 0 &&
                      getsockopt(fds[i], SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0;
            close(fds[i]);
        }
        for (int i = 0; i < n; i++) {
            if (!open[i]) continue;
            char ip[16];
            in_addr ia;
            ia.s_addr = htonl(hosts[i]);
            snprintf(ip, sizeof(ip), "%s", inet_ntoa(ia));
            Peer p = {};
            strcpy(p.ip, ip);
            if (fetch(ip, p, "", false) && swarm::add(ip)) {
                found++;
                ESP_LOGI(TAG, "found %s %s at %s", p.kind, p.model, ip);
            }
        }
    }
    ESP_LOGI(TAG, "scan done, %d new miner(s)", found);
}

static volatile uint8_t s_sync_mask = 0;
static volatile bool s_bulk_rel = false;
static char *s_ota_buf = nullptr;
static size_t s_ota_len = 0;
static char s_bulk_msg[96] = "idle";

// Copy IPs of online AxeForge peers under s_lock so HTTP calls don't hold the mutex.
static int collect_af_peers(char ips[][16], int max_n)
{
    int n = 0;
    Lock l;
    for (int i = 0; i < s_count && n < max_n; i++) {
        if (s_peers[i].online && strcmp(s_peers[i].kind, "AxeForge") == 0 &&
            (!g_state.ip[0] || strcmp(s_peers[i].ip, g_state.ip) != 0))
            snprintf(ips[n++], 16, "%s", s_peers[i].ip);
    }
    return n;
}

static void run_sync(uint8_t mask)
{
    char ips[MAX_PEERS][16];
    int n = collect_af_peers(ips, MAX_PEERS);
    if (n == 0) {
        snprintf(s_bulk_msg, sizeof(s_bulk_msg), "sync: no online AxeForge peers");
        return;
    }
    char *pools_body = nullptr;
    if (mask & 1) {
        char *pj = settings::pools_to_json();
        cJSON *r = cJSON_CreateObject();
        cJSON_AddItemToObject(r, "pools", json_parse(pj));
        free(pj);
        cJSON_AddStringToObject(r, "mode", settings::get().pool_mode == PoolMode::Failover ? "failover" : "split");
        pools_body = cJSON_PrintUnformatted(r);
        cJSON_Delete(r);
    }
    char *disp_body = nullptr;
    if (mask & 2) {
        const Settings &s = settings::get();
        cJSON *r = cJSON_CreateObject();
        cJSON_AddNumberToObject(r, "theme", s.theme);
        cJSON_AddNumberToObject(r, "bright", s.brightness);
        cJSON_AddNumberToObject(r, "rotate", s.page_rotate_s);
        cJSON_AddBoolToObject(r, "rot180", s.rotate_180);
        cJSON_AddStringToObject(r, "pages", s.pages);
        cJSON_AddBoolToObject(r, "h24", s.clock_24h);
        cJSON_AddStringToObject(r, "currency", s.currency);
        disp_body = cJSON_PrintUnformatted(r);
        cJSON_Delete(r);
    }
    int ok = 0, fail = 0;
    for (int i = 0; i < n; i++) {
        snprintf(s_bulk_msg, sizeof(s_bulk_msg), "syncing %d/%d (%s)...", i + 1, n, ips[i]);
        bool peer_ok = true;
        char url[64];
        if (pools_body) {
            snprintf(url, sizeof(url), "http://%s/api/pools", ips[i]);
            if (http::post(url, pools_body, strlen(pools_body), "application/json", 5000) != 200) peer_ok = false;
        }
        if (disp_body) {
            snprintf(url, sizeof(url), "http://%s/api/settings", ips[i]);
            if (http::post(url, disp_body, strlen(disp_body), "application/json", 5000) != 200) peer_ok = false;
        }
        if (peer_ok) ok++;
        else fail++;
    }
    free(pools_body);
    free(disp_body);
    snprintf(s_bulk_msg, sizeof(s_bulk_msg), "sync done: %d ok, %d failed", ok, fail);
}

static void run_bulk_release()
{
    char ips[MAX_PEERS][16];
    int n = collect_af_peers(ips, MAX_PEERS);
    if (n == 0) {
        snprintf(s_bulk_msg, sizeof(s_bulk_msg), "update: no online AxeForge peers");
        return;
    }
    int ok = 0, fail = 0;
    for (int i = 0; i < n; i++) {
        snprintf(s_bulk_msg, sizeof(s_bulk_msg), "updating %d/%d (%s)...", i + 1, n, ips[i]);
        char url[64];
        snprintf(url, sizeof(url), "http://%s/api/update", ips[i]);
        if (http::post(url, "install", 7, "text/plain", 5000) == 200) ok++;
        else fail++;
    }
    snprintf(s_bulk_msg, sizeof(s_bulk_msg), "release update triggered: %d ok, %d failed", ok, fail);
}

static void run_bulk_ota()
{
    char *buf = nullptr;
    size_t len = 0;
    {
        Lock l;
        buf = s_ota_buf;
        len = s_ota_len;
    }
    if (!buf || !len) return;
    char ips[MAX_PEERS][16];
    int n = collect_af_peers(ips, MAX_PEERS);
    if (n == 0) {
        snprintf(s_bulk_msg, sizeof(s_bulk_msg), "OTA: no online AxeForge peers");
    } else {
        int ok = 0, fail = 0;
        for (int i = 0; i < n; i++) {
            snprintf(s_bulk_msg, sizeof(s_bulk_msg), "OTA %d/%d (%s)...", i + 1, n, ips[i]);
            char url[64];
            snprintf(url, sizeof(url), "http://%s/api/ota", ips[i]);
            if (http::post(url, buf, len, "application/octet-stream", 30000) == 200) ok++;
            else fail++;
        }
        snprintf(s_bulk_msg, sizeof(s_bulk_msg), "OTA done: %d ok, %d failed", ok, fail);
    }
    {
        Lock l;
        free(s_ota_buf);
        s_ota_buf = nullptr;
        s_ota_len = 0;
    }
}

struct Target {
    char ip[16], name[33];
};
static Target s_targets[MAX_PEERS];  // off the stack: only the swarm task uses it

// The other AxeForge miners that are online.
static int targets()
{
    int n = 0;
    Lock l;
    for (int i = 0; i < s_count; i++)
        if (s_peers[i].online && !strcmp(s_peers[i].kind, "AxeForge") && strcmp(s_peers[i].ip, g_state.ip)) {
            snprintf(s_targets[n].ip, sizeof(s_targets[n].ip), "%s", s_peers[i].ip);
            snprintf(s_targets[n].name, sizeof(s_targets[n].name), "%s", s_peers[i].name);
            n++;
        }
    return n;
}

// What a rollout watches on the miner it is updating.
struct UpdState {
    char version[24], latest[24], state[16], status[12];
    bool newer, pending;
    float ghs;
};

static bool fetch_update(const char *ip, UpdState &u)
{
    char url[48];
    snprintf(url, sizeof(url), "http://%s/api/status", ip);
    char *body = http::get(url, MAX_BODY, HTTP_TIMEOUT_MS, true);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    if (!j) return false;
    u = {};
    str(j, "version", u.version, sizeof(u.version));
    str(j, "status", u.status, sizeof(u.status));
    u.ghs = num(j, "hashrate");
    u.pending = cJSON_IsTrue(cJSON_GetObjectItem(j, "otaPending"));
    cJSON *o = cJSON_GetObjectItem(j, "update");
    str(o, "latest", u.latest, sizeof(u.latest));
    str(o, "state", u.state, sizeof(u.state));
    u.newer = cJSON_IsTrue(cJSON_GetObjectItem(o, "newer"));
    cJSON_Delete(j);
    return u.version[0] != 0;
}

#define ROLL_CHECK_S 60    // for the miner to look for a release
#define ROLL_BACK_S 1200   // for the download, the restart and two minutes of good mining
#define ROLL_POLL_MS 10000

// One miner. NULL when it is on the new version and mining (or already was, *done
// says which), else what went wrong.
static const char *update_one(const char *ip, const char **done)
{
    char url[64];
    snprintf(url, sizeof(url), "http://%s/api/update", ip);
    UpdState u, was;
    if (!fetch_update(ip, was)) return "no answer";
    int st = http::post_axeforge(url, "check");
    if (st == 401 || st == 403) {
        *done = "skipped, it needs its login";
        return nullptr;
    }
    if (st != 200) return "refused the update check";
    const uint32_t asked = g_state.uptime_s;
    bool known = false;
    while (!known && g_state.uptime_s - asked < ROLL_CHECK_S) {
        vTaskDelay(pdMS_TO_TICKS(3000));
        known = fetch_update(ip, u) && u.latest[0] && !strcmp(u.state, "idle") && g_state.uptime_s - asked >= 12;
    }
    if (!known) return "couldn't look for a release";
    if (!u.newer) {
        *done = "already up to date";
        return nullptr;
    }
    if (http::post_axeforge(url, "") != 200) return "refused the update";
    const uint32_t started = g_state.uptime_s;
    while (g_state.uptime_s - started < ROLL_BACK_S) {
        vTaskDelay(pdMS_TO_TICKS(ROLL_POLL_MS));
        poll_all();  // the page keeps showing live figures meanwhile
        if (!fetch_update(ip, u)) continue;  // restarting
        if (!strcmp(u.version, was.version)) {
            if (!strcmp(u.state, "failed")) return "the update failed";
            continue;
        }
        if (!strcmp(u.status, "fault") || !strcmp(u.status, "overheat")) continue;
        // paused on purpose (price, solar, schedule) counts as well
        if (!u.pending && (u.ghs > 0 || !strcmp(u.status, "paused"))) {
            *done = "updated";
            return nullptr;
        }
    }
    return "didn't come back mining on the new version";
}

static void run_rollout()
{
    const int n = targets();
    static char out[sizeof(s_action_result)];
    out[0] = 0;
    if (!n) snprintf(out, sizeof(out), "No other AxeForge miner online in the Swarm.");
    for (int i = 0; i < n; i++) {
        const char *who = s_targets[i].name[0] ? s_targets[i].name : s_targets[i].ip;
        size_t used = strlen(out);
        if (s_stop) {
            snprintf(out + used, sizeof(out) - used, "%sstopped, %d left as they were", used ? ", " : "", n - i);
            break;
        }
        snprintf(s_action_result, sizeof(s_action_result), "%.400s%sNow %d of %d: %s", out, used ? ". " : "", i + 1, n, who);
        const char *done = "";
        const char *bad = update_one(s_targets[i].ip, &done);
        snprintf(out + used, sizeof(out) - used, "%s%s: %s", used ? ", " : "", who, bad ? bad : done);
        ESP_LOGW(TAG, "rollout: %s: %s", s_targets[i].ip, bad ? bad : done);
        if (bad) {
            used = strlen(out);
            if (i + 1 < n) snprintf(out + used, sizeof(out) - used, ". Stopped there, %d not touched", n - i - 1);
            incidents::add(incidents::Fault, "Swarm update stopped at %.20s", who);
            break;
        }
    }
    snprintf(s_action_result, sizeof(s_action_result), "%s", out);
}

// One action to every online AxeForge miner in the list; the answers go to
// s_action_result for the web UI ("192.168.1.20 restarting, .21 needs login").
static void run_action(const Action &a)
{
    const int n = targets();
    Target *const t = s_targets;
    static char out[sizeof(s_action_result)];
    out[0] = 0;
    int ok = 0;
    for (int i = 0; i < n; i++) {
        char url[64];
        snprintf(url, sizeof(url), "http://%s%s", t[i].ip, a.path);
        const int st = http::post_axeforge(url, a.body ? a.body : s_copy_body ? s_copy_body : "");
        const char *what = st == 200 ? a.done : st == 401 || st == 403 ? "needs its login" : st == 400 ? "nothing to do"
                                                                         : st < 0 ? "no answer" : "refused";
        if (st == 200) ok++;
        size_t used = strlen(out);
        snprintf(out + used, sizeof(out) - used, "%s%s: %s", used ? ", " : "", t[i].name[0] ? t[i].name : t[i].ip, what);
        ESP_LOGI(TAG, "%s -> %s: HTTP %d", a.name, t[i].ip, st);
    }
    if (!n) snprintf(out, sizeof(out), "No other AxeForge miner online in the Swarm.");
    snprintf(s_action_result, sizeof(s_action_result), "%s", out);
    ESP_LOGI(TAG, "%s sent to %d miner(s), %d took it", a.name, n, ok);
}

static void swarm_task(void *)
{
    while (true) {
        if (wifi::connected() && g_state.ip[0]) {
            if (s_scan) {
                s_scan = false;
                s_scanning = true;
                scan();
                s_scanning = false;
            }
            if (s_sync_mask) {
                uint8_t m = s_sync_mask;
                s_sync_mask = 0;
                run_sync(m);
            }
            if (s_bulk_rel) {
                s_bulk_rel = false;
                run_bulk_release();
            }
            if (s_ota_buf) run_bulk_ota();
            int act = s_action;
            if (act > 0) {
                s_acting = true;
                if (ACTIONS[act - 1].path) run_action(ACTIONS[act - 1]);
                else run_rollout();
                s_action = 0;
                s_acting = false;
            }
            poll_all();
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(POLL_S * 1000));
    }
}

// ------------------------------------------------------------------ API
static void add_peer_json(cJSON *arr, const Peer &p, bool self)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ip", p.ip);
    cJSON_AddStringToObject(o, "name", p.name);
    cJSON_AddStringToObject(o, "worker", p.worker);
    cJSON_AddStringToObject(o, "kind", p.kind);
    cJSON_AddStringToObject(o, "model", p.model);
    cJSON_AddStringToObject(o, "version", p.version);
    cJSON_AddBoolToObject(o, "online", p.online);
    cJSON_AddBoolToObject(o, "self", self);
    cJSON_AddNumberToObject(o, "hashrate", p.ghs);
    cJSON_AddNumberToObject(o, "temp", p.temp);
    cJSON_AddNumberToObject(o, "power", p.power);
    cJSON_AddNumberToObject(o, "uptime", p.uptime_s);
    cJSON_AddNumberToObject(o, "best", p.best);
    cJSON_AddNumberToObject(o, "accepted", p.accepted);
    cJSON_AddNumberToObject(o, "rejected", p.rejected);
    // seconds since it last answered; -1 = not seen since this miner booted
    double ago = p.online ? 0 : p.seen_s ? (double) (g_state.uptime_s - p.seen_s) : -1.0;
    cJSON_AddNumberToObject(o, "ago", ago);
    cJSON_AddItemToArray(arr, o);
}

namespace swarm {

void start()
{
    s_lock = xSemaphoreCreateMutex();
    load();
    xTaskCreatePinnedToCoreWithCaps(swarm_task, "swarm", 6144, NULL, 2, &s_task, 0, MALLOC_CAP_SPIRAM);
}

char *to_json()
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "scanning", s_scanning || s_scan);
    cJSON_AddStringToObject(r, "bulk", s_bulk_msg);
    cJSON_AddBoolToObject(r, "acting", s_acting || s_action);
    cJSON_AddStringToObject(r, "actionResult", s_action_result);
    cJSON *arr = cJSON_AddArrayToObject(r, "miners");

    const MinerState &s = g_state;
    Peer me = {};
    snprintf(me.ip, sizeof(me.ip), "%s", s.ip);
    strcpy(me.name, "this miner");
    settings::own_worker(me.worker, sizeof(me.worker));
    strcpy(me.kind, "AxeForge");
    snprintf(me.model, sizeof(me.model), "%s", AF_BOARD_NAME);
    me.online = true;
    me.ghs = s.hashrate_ghs;
    me.temp = s.chip_temp_max;
    me.power = s.pin;
    me.uptime_s = s.uptime_s;
    me.best = s.best_diff;
    me.accepted = s.shares_accepted;
    me.rejected = s.shares_rejected;
    add_peer_json(arr, me, true);
    {
        Lock l;
        for (int i = 0; i < s_count; i++)
            if (strcmp(s_peers[i].ip, g_state.ip)) add_peer_json(arr, s_peers[i], false);  // an entry from before this miner moved to its address
    }
    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

uint8_t fleet_clock_pct()
{
    const Settings &c = settings::get();
    if ((!c.fleet_budget_w && !c.fleet_temp_c) || !s_lock) return 100;
    float total_w = g_state.pin > 0 ? g_state.pin : 0;
    float max_t = g_state.chip_temp_max;
    const float self_jth = g_state.hashrate_ghs > 1 ? g_state.pin / (g_state.hashrate_ghs / 1000.0f) : 0.0f;
    int worse = 0, peers_online = 0;
    {
        Lock l;
        for (int i = 0; i < s_count; i++) {
            const Peer &p = s_peers[i];
            if (!p.online || strcmp(p.ip, g_state.ip) == 0) continue;
            peers_online++;
            if (p.power > 0) total_w += p.power;
            if (p.temp > max_t) max_t = p.temp;
            float pj = p.ghs > 1 && p.power > 0 ? p.power / (p.ghs / 1000.0f) : 0.0f;
            if (pj > 0 && self_jth > 0 && (self_jth > pj || (self_jth - pj > -0.05f && self_jth - pj < 0.05f && strcmp(g_state.ip, p.ip) > 0)))
                worse++;
        }
    }
    uint8_t cap = 100;
    static bool s_fleet_hot = false;
    static bool s_fleet_budget = false;
    if (c.fleet_temp_c > 0) {
        if (max_t >= c.fleet_temp_c) s_fleet_hot = true;
        else if (max_t <= c.fleet_temp_c - 2.0f) s_fleet_hot = false;
        if (s_fleet_hot && g_state.chip_temp_max >= max_t - 1.0f) cap = 70;
    } else {
        s_fleet_hot = false;
    }
    if (c.fleet_budget_w > 0) {
        if (total_w > c.fleet_budget_w) s_fleet_budget = true;
        else if (total_w <= c.fleet_budget_w * 0.92f) s_fleet_budget = false;
        if (s_fleet_budget && (!peers_online || worse >= (peers_online + 1) / 2)) {
            uint8_t p = (uint8_t) (100.0f * c.fleet_budget_w / (total_w > 1 ? total_w : 1));
            if (p < 50) p = 50;
            if (p > 90) p = 90;
            if (p < cap) cap = p;
        }
    } else {
        s_fleet_budget = false;
    }
    return cap;
}

bool add(const char *ip)
{
    if (!valid_ip(ip) || strcmp(ip, g_state.ip) == 0) return false;
    {
        Lock l;
        for (int i = 0; i < s_count; i++)
            if (strcmp(s_peers[i].ip, ip) == 0) return false;
        if (s_count >= MAX_PEERS) return false;
        memset(&s_peers[s_count], 0, sizeof(Peer));
        strcpy(s_peers[s_count].ip, ip);
        s_count++;
    }
    save();
    if (s_task && !s_scanning) xTaskNotifyGive(s_task);  // poll the newcomer right away
    return true;
}

bool remove(const char *ip)
{
    bool hit = false;
    {
        Lock l;
        for (int i = 0; i < s_count; i++) {
            if (strcmp(s_peers[i].ip, ip) != 0) continue;
            memmove(&s_peers[i], &s_peers[i + 1], sizeof(Peer) * (s_count - i - 1));
            s_count--;
            hit = true;
            break;
        }
    }
    if (hit) save();
    return hit;
}

void flush()
{
    if (!s_dirty) return;
    s_dirty = false;
    write_list();
}

bool request_copy(const char *json)
{
    if (s_action || s_acting || !json) return false;
    const size_t n = strlen(json) + 1;
    char *b = (char *) heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (!b) return false;
    memcpy(b, json, n);
    free(s_copy_body);
    s_copy_body = b;
    for (int i = 0; i < (int) (sizeof(ACTIONS) / sizeof(ACTIONS[0])); i++)
        if (!ACTIONS[i].body) {
            s_action_result[0] = 0;
            s_action = i + 1;
            if (s_task) xTaskNotifyGive(s_task);
            return true;
        }
    return false;
}

bool request_action(const char *action)
{
    if (!strcmp(action, "stop")) {
        s_stop = true;
        return s_action || s_acting;
    }
    if (s_action || s_acting) return false;
    s_stop = false;
    if (!strcmp(action, "copy")) return false;  // needs its body: request_copy
    for (int i = 0; i < (int) (sizeof(ACTIONS) / sizeof(ACTIONS[0])); i++)
        if (!strcmp(action, ACTIONS[i].name)) {
            s_action_result[0] = 0;
            s_action = i + 1;
            if (s_task) xTaskNotifyGive(s_task);
            return true;
        }
    return false;
}

void request_scan()
{
    s_scan = true;
    if (s_task) xTaskNotifyGive(s_task);
}

void request_sync(uint8_t mask)
{
    s_sync_mask |= mask;
    snprintf(s_bulk_msg, sizeof(s_bulk_msg), "sync queued...");
    if (s_task) xTaskNotifyGive(s_task);
}

void request_bulk_update()
{
    s_bulk_rel = true;
    snprintf(s_bulk_msg, sizeof(s_bulk_msg), "release update queued...");
    if (s_task) xTaskNotifyGive(s_task);
}

bool start_bulk_ota(char *psram_bin, size_t len)
{
    Lock l;
    if (s_ota_buf) return false;
    s_ota_buf = psram_bin;
    s_ota_len = len;
    snprintf(s_bulk_msg, sizeof(s_bulk_msg), "OTA queued (%u KB)...", (unsigned) (len / 1024));
    if (s_task) xTaskNotifyGive(s_task);
    return true;
}

size_t metrics_prom(char *out, size_t cap)
{
    size_t n = 0;
#define MADD(...) buf_printf(out, cap, n, __VA_ARGS__)
    const MinerState &s = g_state;
    auto emit = [&](const char *ip, const char *name, const char *kind, bool online,
                    float ghs, float temp, float power, uint32_t acc, uint32_t rej, double best, uint32_t up) {
        MADD("axeforge_swarm_online{ip=\"%s\",name=\"%s\",kind=\"%s\"} %d\n", ip, name, kind, online ? 1 : 0);
        if (!online) return;
        MADD("axeforge_swarm_hashrate_ghs{ip=\"%s\",name=\"%s\"} %.1f\n", ip, name, ghs);
        MADD("axeforge_swarm_temp_celsius{ip=\"%s\",name=\"%s\"} %.1f\n", ip, name, temp);
        MADD("axeforge_swarm_power_watts{ip=\"%s\",name=\"%s\"} %.2f\n", ip, name, power);
        MADD("axeforge_swarm_shares_accepted_total{ip=\"%s\",name=\"%s\"} %lu\n", ip, name, (unsigned long) acc);
        MADD("axeforge_swarm_shares_rejected_total{ip=\"%s\",name=\"%s\"} %lu\n", ip, name, (unsigned long) rej);
        MADD("axeforge_swarm_best_difficulty{ip=\"%s\",name=\"%s\"} %.0f\n", ip, name, best);
        MADD("axeforge_swarm_uptime_seconds{ip=\"%s\",name=\"%s\"} %lu\n", ip, name, (unsigned long) up);
    };
    emit(s.ip, s.hostname[0] ? s.hostname : "this_miner", "AxeForge", true,
         s.hashrate_ghs, s.chip_temp_max, s.pin, s.shares_accepted, s.shares_rejected, s.best_diff, s.uptime_s);
    Lock l;
    for (int i = 0; i < s_count; i++) {
        const Peer &p = s_peers[i];
        emit(p.ip, p.name[0] ? p.name : p.ip, p.kind, p.online,
             p.ghs, p.temp, p.power, p.accepted, p.rejected, p.best, p.uptime_s);
    }
#undef MADD
    return n < cap ? n : (cap ? cap - 1 : 0);
}

} // namespace swarm
