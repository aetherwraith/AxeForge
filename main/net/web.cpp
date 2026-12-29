#include "web.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "sdkconfig.h"

#include "asic/bm13xx.h"
#include "core/identify.h"
#include "core/incidents.h"
#include "core/health.h"
#include "core/throttle.h"
#include "net/mqtt.h"
#include "net/solar.h"
#include "core/board.h"
#include "core/boost.h"
#include "core/crashlog.h"
#include "core/events.h"
#include "core/logbuf.h"
#include "core/monitor.h"
#include "core/gates.h"
#include "core/fancurve.h"
#include "core/sched.h"
#include "net/plug.h"
#include "net/poolstats.h"
#include "net/staticip.h"
#include "core/dust.h"
#include "core/energy.h"
#include "core/ota_guard.h"
#include "net/fwupdate.h"
#include "core/psu.h"
#include "core/settings.h"
#include "core/state.h"
#include "core/tuner.h"
#include "hw/purifier.h"
#include "mining/miner.h"
#include "mining/work.h"
#include "net/mempool.h"
#include "net/weather.h"
#include "net/swarm.h"
#include "net/wifi.h"
#include "stratum/pools.h"
#include "stratum/proxy.h"
#include "ui/layout_store.h"
#include "ui/ui.h"
#include "ui/display.h"
#include "esp_attr.h"
#include "lwip/sockets.h"
#include "core/json_util.h"  // depth-limited parse for untrusted JSON
#include "core/selftest.h"
#include "mining/proofs.h"
#include "mining/stats.h"
#include "net/ble_setup.h"
#include "core/voltfloor.h"
#include "net/eth.h"
#include "net/notify.h"
#include "net/otp.h"
#include "net/price.h"
#include "src/extra/libs/qrcode/qrcodegen.h"

static const char *TAG = "web";

// what this board's build has, for the settings page
#if AF_ASIC_BM1366 || AF_ASIC_BM1368 || AF_ASIC_BM1373 || AF_ASIC_BM1397
static const bool VR_SPEED_SETTING = false;  // register 0x10 is the nonce space there
#else
static const bool VR_SPEED_SETTING = true;
#endif
#if (AF_BITAXE_FAMILY || AF_HEX_FAMILY) && !AF_COLOR_BOARD
static const bool HAS_BAP = true;
#else
static const bool HAS_BAP = false;
#endif
#if AF_NQ_FAMILY
static const bool HAS_ETH = true;
#else
static const bool HAS_ETH = false;
#endif

extern const char index_gz_start[] asm("_binary_index_html_gz_start");
extern const char index_gz_end[] asm("_binary_index_html_gz_end");

static bool via_setup_ap(httpd_req_t *req);

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *out = root ? cJSON_PrintUnformatted(root) : nullptr;
    cJSON_Delete(root);
    if (!out) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, out);
    free(out);
    return err;
}

// Reads the full request body (NUL terminated, heap). NULL if empty/too big.
static char *recv_body(httpd_req_t *req, size_t max)
{
    if (req->content_len <= 0 || req->content_len >= max) return nullptr;
    char *b = (char *) malloc(req->content_len + 1);
    if (!b) return nullptr;
    int got = 0, timeouts = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, b + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts <= 3) continue;
            free(b);
            return nullptr;
        }
        if (n <= 0) {
            free(b);
            return nullptr;
        }
        timeouts = 0;
        got += n;
    }
    b[got] = 0;
    return b;
}

// The UI is built into the firmware gzipped (see main/CMakeLists.txt). Its ETag is
// the firmware's own hash, so a browser revalidates every load (no-cache) and gets
// a 304 until a firmware update changes the UI.
static esp_err_t index_get(httpd_req_t *req)
{
    static char etag[24] = "";
    if (!etag[0]) {
        const uint8_t *sha = esp_app_get_description()->app_elf_sha256;
        snprintf(etag, sizeof(etag), "\"%02x%02x%02x%02x%02x%02x%02x%02x\"", sha[0], sha[1], sha[2], sha[3], sha[4],
                 sha[5], sha[6], sha[7]);
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "ETag", etag);
    char inm[24];
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof(inm)) == ESP_OK && !strcmp(inm, etag)) {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, index_gz_start, index_gz_end - index_gz_start);
}

static const char *phase_name(TunerPhase p)
{
    switch (p) {
    case TunerPhase::Off: return "manual";
    case TunerPhase::WarmUp: return "warmup";
    case TunerPhase::Measuring: return "testing";
    case TunerPhase::StepUp: return "stepping";
    case TunerPhase::Locked: return "locked";
    case TunerPhase::Backoff: return "backoff";
    }
    return "";
}

static const char *wall_name(TunerWall w)
{
    switch (w) {
    case TunerWall::None: return "";
    case TunerWall::Gate: return "gate";
    case TunerWall::MvGate: return "mvgate";
    case TunerWall::Thermal: return "thermal";
    case TunerWall::Power: return "power";
    case TunerWall::Errors: return "errors";
    case TunerWall::Hold: return "hold";
    case TunerWall::Peak: return "peak";
    }
    return "";
}

static const char *status_name(SysStatus s)
{
    switch (s) {
    case SysStatus::Booting: return "booting";
    case SysStatus::NoWifi: return "no wifi";
    case SysStatus::SetupAP: return "setup";
    case SysStatus::Connecting: return "connecting";
    case SysStatus::Mining: return "mining";
    case SysStatus::Fault: return "fault";
    case SysStatus::Overheat: return "overheat";
    case SysStatus::Paused: return "paused";
    }
    return "";
}

// tiny SVG icon so browsers stop asking (and filling the log with 404s)
static esp_err_t favicon_get(httpd_req_t *req)
{
    static const char svg[] = "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 32 32'><rect width='32' height='32' rx='7' fill='#070a10'/>"
                              "<path d='M8 24L16 6l8 18h-5l-3-7-3 7z' fill='#00e5ff'/><circle cx='24' cy='9' r='3' fill='#ff2bd6'/></svg>";
    httpd_resp_set_type(req, "image/svg+xml");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");
    return httpd_resp_send(req, svg, sizeof(svg) - 1);
}

static cJSON *status_json()
{
    const MinerState &s = g_state;
    wifi_ap_record_t ap;
    int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", status_name(s.status));
    cJSON_AddStringToObject(r, "fault", s.fault);
    cJSON_AddNumberToObject(r, "identify", identify::remaining_s());  // seconds Find has left
#if CONFIG_AF_BOARD_BITAIR
    cJSON_AddStringToObject(r, "purifier", purifier::mode_name());  // the panel's fan mode
#endif
    cJSON_AddNumberToObject(r, "hashrate", s.hashrate_ghs);
    cJSON_AddNumberToObject(r, "expected", s.expected_ghs);
    cJSON_AddNumberToObject(r, "errorPct", s.error_pct);
    cJSON_AddNumberToObject(r, "chipTemp", s.chip_temp_max);
    cJSON_AddNumberToObject(r, "vrTemp", s.vr_temp);
    cJSON_AddBoolToObject(r, "vrSensor", AF_HAS_VR_SENSOR);
    cJSON_AddBoolToObject(r, "tempOk", s.temp_ok && s.vr_temp_ok);
#if CONFIG_AF_BOARD_NERDQAXE
    cJSON_AddStringToObject(r, "board", s.board_rev7 ? AF_BOARD_NAME " rev7 (TPS546)" : AF_BOARD_NAME " rev5.1/6 (TPS53647)");
#else
    cJSON_AddStringToObject(r, "board", AF_BOARD_NAME);
#endif
    cJSON_AddStringToObject(r, "asicModel", asic::MODEL);
    cJSON_AddNumberToObject(r, "asicCount", AF_NUM_ASICS);
    cJSON_AddNumberToObject(r, "smallCores", asic::SMALL_CORES);
    cJSON_AddNumberToObject(r, "power", s.pin);
    cJSON_AddNumberToObject(r, "vin", s.vin);
    cJSON_AddNumberToObject(r, "vout", s.vout);
    cJSON_AddNumberToObject(r, "iout", s.iout);
    cJSON_AddNumberToObject(r, "vrmEff", roundf(s.vrm_eff_pct * 10) / 10);
    cJSON_AddNumberToObject(r, "vrmLossW", roundf(s.vrm_loss_w * 100) / 100);
    cJSON_AddNumberToObject(r, "rthCw", roundf(s.rth_cw * 100) / 100);
    cJSON_AddNumberToObject(r, "freq", s.freq_mhz);
    cJSON_AddNumberToObject(r, "coreMv", s.core_mv);
    cJSON_AddNumberToObject(r, "fanPct", s.fan_pct);
    cJSON_AddNumberToObject(r, "fanRpm", s.fan_rpm[0]);
    cJSON_AddNumberToObject(r, "fan2Rpm", s.fan_rpm[1]);
    {
        // same shape as the AxeOS / NerdQAxe "fans" list, so swarm tools can read it
        const Settings &c = settings::get();
        cJSON *fans = cJSON_AddArrayToObject(r, "fans");
        int count = 0;
        for (int i = 0; i < 2; i++) {
            cJSON *f = cJSON_CreateObject();
            char label[12];
            snprintf(label, sizeof(label), "Fan %d", i + 1);
            cJSON_AddStringToObject(f, "label", label);
            cJSON_AddBoolToObject(f, "connected", s.fan_present[i]);
            cJSON_AddNumberToObject(f, "rpm", s.fan_rpm[i]);
            cJSON_AddNumberToObject(f, "speedPerc", s.fan_duty[i]);
            cJSON_AddNumberToObject(f, "mode", c.fan_mode[i]);
            cJSON_AddNumberToObject(f, "manualSpeed", c.fan_manual[i]);
            cJSON_AddItemToArray(fans, f);
            count += s.fan_present[i];
        }
        cJSON_AddNumberToObject(r, "fanCount", count);
    }
    cJSON_AddNumberToObject(r, "uptime", s.uptime_s);
    cJSON_AddStringToObject(r, "resetReason", s.reset_reason);
    cJSON *rc = cJSON_AddObjectToObject(r, "resetCounts");
    cJSON_AddNumberToObject(rc, "poweron", s.reset_counts.poweron);
    cJSON_AddNumberToObject(rc, "brownout", s.reset_counts.brownout);
    cJSON_AddNumberToObject(rc, "wdt", s.reset_counts.wdt);
    cJSON_AddNumberToObject(rc, "panic", s.reset_counts.panic);
    cJSON_AddStringToObject(r, "restartedBy", web::previous_restart());
    cJSON_AddStringToObject(r, "lastEmergency", monitor::last_emergency());
    cJSON_AddNumberToObject(r, "emergencies", monitor::emergency_count());
#if AF_HAS_LCD
    cJSON_AddStringToObject(r, "screen", display::small() ? "tdisplay" : "big");
#else
    cJSON_AddStringToObject(r, "screen", "oled");
#endif
    cJSON_AddNumberToObject(r, "rssi", rssi);
    int pmf = wifi::pmf();
    if (pmf >= 0) cJSON_AddBoolToObject(r, "pmf", pmf);  // left out off Wi-Fi or when unknown
    cJSON_AddStringToObject(r, "ip", s.ip);
    cJSON_AddStringToObject(r, "ssid", s.ssid);
    cJSON_AddStringToObject(r, "hostname", s.hostname);
    char worker[33];
    settings::own_worker(worker, sizeof(worker));
    cJSON_AddStringToObject(r, "worker", worker);
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON_AddStringToObject(r, "version", app->version);
    cJSON_AddStringToObject(r, "gitSha", AF_GIT_SHA);
    char btime[40];
    snprintf(btime, sizeof(btime), "%s %s", app->date, app->time);
    cJSON_AddStringToObject(r, "buildTime", btime);
    cJSON_AddBoolToObject(r, "safeMode", crashlog::safe_mode());
    cJSON_AddItemToObject(r, "crash", crashlog::json());  // the last one on record
    cJSON_AddNumberToObject(r, "boost", boost::remaining_s());  // seconds left
    cJSON_AddBoolToObject(r, "otaPending", ota_guard::pending());
    {
        const fwupdate::Info u = fwupdate::info();
        cJSON *uj = cJSON_AddObjectToObject(r, "update");
        cJSON_AddStringToObject(uj, "latest", u.latest);
        cJSON_AddBoolToObject(uj, "newer", u.newer);
        cJSON_AddStringToObject(uj, "state", fwupdate::state_name(u.state));
        cJSON_AddNumberToObject(uj, "pct", u.pct);
        cJSON_AddStringToObject(uj, "msg", u.msg);
        cJSON_AddStringToObject(uj, "source", fwupdate::source());
        cJSON_AddBoolToObject(uj, "auto", settings::get().auto_update);
    }
    {
        cJSON *wd = cJSON_AddObjectToObject(r, "watchdog");
        cJSON_AddNumberToObject(wd, "chain", g_state.wd_chain);
        cJSON_AddNumberToObject(wd, "pool", g_state.wd_pool);
        cJSON_AddStringToObject(wd, "last", g_state.wd_last);
    }
    cJSON_AddBoolToObject(r, "quiet", g_state.quiet);
    {
        const psu::State &p = psu::state();
        cJSON *po = cJSON_AddObjectToObject(r, "psu");
        cJSON_AddStringToObject(po, "level", psu::level_name(p.level));
        cJSON_AddNumberToObject(po, "nominal", p.nominal);
        cJSON_AddNumberToObject(po, "idle", p.idle_v);
        cJSON_AddNumberToObject(po, "load", p.load_v);
        cJSON_AddNumberToObject(po, "min", p.min_v);
        cJSON_AddNumberToObject(po, "watts", p.load_w);
        cJSON_AddNumberToObject(po, "sag", p.sag_pct);
        cJSON_AddNumberToObject(po, "mohm", p.ohms * 1000);
    }
    cJSON_AddItemToObject(r, "price", price::json());
    cJSON_AddItemToObject(r, "solar", solar::json());
    {
        cJSON *pj = plug::json();
        const float ww = plug::wall();
        // J/TH at the wall: what the miner really costs, power supply included
        if (!isnan(ww) && s.hashrate_ghs > 1) cJSON_AddNumberToObject(pj, "jth", roundf(ww / (s.hashrate_ghs / 1000) * 10) / 10);
        cJSON_AddItemToObject(r, "plug", pj);
    }
    cJSON_AddStringToObject(r, "sched", sched::now() == 'e' ? "eco" : sched::now() == 'o' ? "off" : "normal");
    cJSON_AddItemToObject(r, "mqtt", mqtt::json());
    {
        const uint8_t tp = throttle::pct();
        cJSON *th = cJSON_AddObjectToObject(r, "throttle");
        cJSON_AddNumberToObject(th, "pct", tp);
        cJSON_AddStringToObject(th, "why", tp < 100 ? throttle::why() : "");
        cJSON_AddNumberToObject(th, "heater", throttle::heater_pct());
    }
    cJSON_AddNumberToObject(r, "poolAuto", g_state.pool_auto);
    cJSON_AddItemToObject(r, "dust", dust::json());
    cJSON_AddBoolToObject(r, "overclocked", gates::active());
    cJSON_AddItemToObject(r, "energy", energy::json());
    cJSON_AddNumberToObject(r, "freeHeap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(r, "freeInternal", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(r, "freeDma", heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
    cJSON_AddNumberToObject(r, "chipsDetected", s.chips_detected);
    cJSON *net = cJSON_AddObjectToObject(r, "eth");
    cJSON_AddBoolToObject(net, "present", eth::present());
    cJSON_AddBoolToObject(net, "up", eth::up());
    cJSON_AddStringToObject(net, "ip", eth::ip());
    cJSON_AddBoolToObject(net, "fixed", staticip::in_use(staticip::Ethernet));
    cJSON_AddBoolToObject(r, "wifiFixed", staticip::in_use(staticip::Wifi));
    cJSON_AddBoolToObject(r, "wifiTrial", settings::get().wifi_trial);
    cJSON_AddStringToObject(r, "bleSetup", ble_setup::name());
    cJSON *ping = cJSON_AddObjectToObject(r, "net");
    cJSON_AddStringToObject(ping, "target", s.net_target);
    cJSON_AddNumberToObject(ping, "rttMs", s.net_rtt_ms);
    cJSON_AddNumberToObject(ping, "lossPct", s.net_loss_pct);

    cJSON *pool = cJSON_AddObjectToObject(r, "pool");
    cJSON_AddBoolToObject(pool, "connected", s.pool_connected);
    cJSON_AddStringToObject(pool, "host", s.tmpl.valid ? s.pools[s.tmpl.pool < 0 ? 0 : s.tmpl.pool].host : "");
    cJSON_AddNumberToObject(pool, "diff", s.pool_diff);
    cJSON_AddNumberToObject(pool, "accepted", s.shares_accepted);
    cJSON_AddNumberToObject(pool, "rejected", s.shares_rejected);
    cJSON_AddNumberToObject(pool, "stale", s.shares_stale);
    cJSON_AddNumberToObject(pool, "dup", s.shares_dup);
    cJSON_AddNumberToObject(pool, "hwErrors", s.hw_errors);
    cJSON_AddNumberToObject(pool, "bestDiff", s.best_diff);
    cJSON_AddNumberToObject(pool, "sessionBest", s.session_best);
    cJSON_AddNumberToObject(pool, "height", s.block_height);
    cJSON_AddNumberToObject(pool, "networkDiff", work::nbits_to_difficulty(s.network_nbits));
    cJSON_AddNumberToObject(pool, "blocks", s.blocks_found);
    cJSON_AddNumberToObject(pool, "lastBlockHeight", s.last_block_height);
    cJSON_AddStringToObject(pool, "mode", settings::get().pool_mode == PoolMode::Failover ? "failover" : "split");

    cJSON *pl = cJSON_AddArrayToObject(r, "pools");
    for (int i = 0; i < AF_POOLS; i++) {
        const PoolState &ps = s.pools[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "enabled", ps.enabled);
        cJSON_AddBoolToObject(o, "connected", ps.connected);
        cJSON_AddNumberToObject(o, "proto", ps.proto);
        cJSON_AddStringToObject(o, "host", ps.host);
        cJSON_AddNumberToObject(o, "diff", ps.diff);
        cJSON_AddNumberToObject(o, "accepted", ps.accepted);
        cJSON_AddNumberToObject(o, "rejected", ps.rejected);
        cJSON_AddNumberToObject(o, "stale", ps.stale);
        cJSON_AddNumberToObject(o, "dup", ps.dup);
        cJSON_AddNumberToObject(o, "best", ps.best);
        cJSON_AddNumberToObject(o, "ghs", ps.ghs);
        cJSON_AddNumberToObject(o, "workPct", ps.work_pct);
        cJSON_AddNumberToObject(o, "jobs", ps.jobs);
        cJSON_AddNumberToObject(o, "pingMs", ps.ping_ms);
        cJSON_AddNumberToObject(o, "rejRecentPct", ps.q_rej_pct);
        cJSON_AddNumberToObject(o, "answerMs", ps.answer_ms);
        cJSON_AddNumberToObject(o, "avoidS", ps.avoid_until_s > g_state.uptime_s ? ps.avoid_until_s - g_state.uptime_s : 0);
        cJSON_AddNumberToObject(o, "chipWorkers", ps.chip_workers);
        cJSON_AddNumberToObject(o, "lagMs", ps.lag_ms);
        cJSON_AddNumberToObject(o, "lagBlocks", ps.lag_blocks);
        cJSON_AddNumberToObject(o, "lagFirst", ps.lag_first);
        cJSON_AddNumberToObject(o, "payout", ps.payout);
        cJSON_AddNumberToObject(o, "payoutPct", ps.payout_pct);
        cJSON_AddBoolToObject(o, "payoutBlocked", ps.payout_blocked);
        cJSON_AddBoolToObject(o, "demoted", ps.demote_until_s > s.uptime_s);
        cJSON_AddStringToObject(o, "status", ps.status);
        cJSON_AddItemToArray(pl, o);
    }

    const BlockTemplate &bt = s.tmpl;
    cJSON *tm = cJSON_AddObjectToObject(r, "template");
    cJSON_AddBoolToObject(tm, "valid", bt.valid);
    cJSON_AddNumberToObject(tm, "pool", bt.pool);
    cJSON_AddNumberToObject(tm, "height", bt.height);
    cJSON_AddStringToObject(tm, "prevHash", bt.prev_hash);
    cJSON_AddNumberToObject(tm, "reward", bt.reward_btc);
    cJSON_AddNumberToObject(tm, "branches", bt.branches);
    cJSON_AddStringToObject(tm, "tag", bt.tag);
    cJSON_AddStringToObject(tm, "scriptSig", bt.script_sig);
    cJSON_AddNumberToObject(tm, "ntime", bt.ntime);
    // solo payout check: 0 unknown, 1 username isn't an address, 2 pays you, 3 doesn't
    cJSON_AddNumberToObject(tm, "payout", (int) bt.payout);
    cJSON_AddStringToObject(tm, "payoutAddr", bt.payout_addr);
    cJSON_AddNumberToObject(tm, "payoutSats", (double) bt.payout_sats);
    cJSON_AddNumberToObject(tm, "totalSats", (double) bt.total_sats);
    cJSON *outs = cJSON_AddArrayToObject(tm, "outputs");
    for (int i = 0; i < bt.n_outputs; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "addr", bt.outputs[i].addr);
        cJSON_AddNumberToObject(o, "sats", (double) bt.outputs[i].sats);
        cJSON_AddBoolToObject(o, "yours", bt.outputs[i].yours);
        cJSON_AddItemToArray(outs, o);
    }
    cJSON_AddStringToObject(r, "lastHash", s.last_hash);
    cJSON_AddNumberToObject(r, "lastHashDiff", s.last_hash_diff);
    cJSON_AddNumberToObject(r, "hashesChecked", s.hashes_checked);
    cJSON_AddNumberToObject(r, "dupResults", s.dup_results);
    cJSON_AddNumberToObject(r, "rxCrcErr", s.rx_crc_err);

    const MempoolState &m = s.mempool;
    cJSON *mp = cJSON_AddObjectToObject(r, "mempool");
    cJSON_AddBoolToObject(mp, "valid", m.valid);
    cJSON_AddStringToObject(mp, "error", m.error);
    cJSON_AddNumberToObject(mp, "feeFast", m.fee_fast);
    cJSON_AddNumberToObject(mp, "feeHour", m.fee_hour);
    cJSON_AddNumberToObject(mp, "feeEco", m.fee_eco);
    cJSON *mined = cJSON_AddArrayToObject(mp, "mined");
    for (const MempoolBlock &b : m.mined) {
        if (!b.height) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "height", b.height);
        cJSON_AddNumberToObject(o, "txs", b.txs);
        cJSON_AddNumberToObject(o, "size", b.size_mb);
        cJSON_AddNumberToObject(o, "time", b.time);
        cJSON_AddNumberToObject(o, "fee", b.median_fee);
        cJSON_AddNumberToObject(o, "fees", b.fees_btc);
        cJSON_AddStringToObject(o, "pool", b.pool);
        cJSON_AddItemToArray(mined, o);
    }
    cJSON *nx = cJSON_AddArrayToObject(mp, "next");
    for (const MempoolNext &n : m.next) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "txs", n.txs);
        cJSON_AddNumberToObject(o, "vsize", n.vsize_mb);
        cJSON_AddNumberToObject(o, "fee", n.median_fee);
        cJSON_AddNumberToObject(o, "min", n.min_fee);
        cJSON_AddNumberToObject(o, "max", n.max_fee);
        cJSON_AddItemToArray(nx, o);
    }

    const TunerState &t = s.tuner;
    cJSON *tu = cJSON_AddObjectToObject(r, "tuner");
    cJSON_AddStringToObject(tu, "phase", phase_name(t.phase));
    cJSON_AddStringToObject(tu, "note", t.note);
    cJSON_AddNumberToObject(tu, "progress", t.progress);
    cJSON_AddNumberToObject(tu, "steps", t.steps_done);
    cJSON_AddNumberToObject(tu, "bestFreq", t.best_freq);
    cJSON_AddNumberToObject(tu, "bestMv", t.best_mv);
    cJSON_AddNumberToObject(tu, "bestGhs", t.best_ghs);
    cJSON_AddNumberToObject(tu, "trialFreq", t.trial_freq);
    cJSON_AddNumberToObject(tu, "trialMv", t.trial_mv);
    cJSON_AddNumberToObject(tu, "goal", settings::get().tune_goal);
    // what ended the climb and the highest readings of this search (the headroom readout)
    cJSON_AddStringToObject(tu, "wall", wall_name(t.wall));
    cJSON_AddNumberToObject(tu, "wallFreq", t.wall_freq);
    cJSON_AddNumberToObject(tu, "wallMv", t.wall_mv);
    cJSON_AddBoolToObject(tu, "wallWatch", t.wall_watch);
    cJSON_AddNumberToObject(tu, "peakW", t.peak_w);
    cJSON_AddNumberToObject(tu, "peakChipC", t.peak_chip_c);
    cJSON_AddNumberToObject(tu, "peakVrC", t.peak_vr_c);

    cJSON *chips = cJSON_AddArrayToObject(r, "chips");
    for (int i = 0; i < AF_NUM_ASICS; i++) {
        cJSON *c = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "ghs", s.chip_ghs[i]);
        cJSON_AddNumberToObject(c, "errGhs", s.chip_err_ghs[i]);
        cJSON_AddNumberToObject(c, "temp", s.chip_temp[i]);
        cJSON_AddBoolToObject(c, "ownSensor", s.chip_temp_own[i]);
        cJSON_AddNumberToObject(c, "mhz", s.freq_mhz + asic::chip_offset(i));
        cJSON_AddNumberToObject(c, "score", t.chip_score[i]);
        cJSON_AddNumberToObject(c, "jth", (int) (t.chip_jth[i] * 10.0f + 0.5f) / 10.0);
        cJSON_AddNumberToObject(c, "coreMask", s.chip_core_mask[i]);
        cJSON_AddNumberToObject(c, "clusters", __builtin_popcount((unsigned) s.chip_core_mask[i]));
        cJSON_AddItemToArray(chips, c);
    }

    const WeatherState &w = s.weather;
    cJSON *wx = cJSON_AddObjectToObject(r, "weather");
    cJSON_AddBoolToObject(wx, "valid", w.valid);
    cJSON_AddStringToObject(wx, "city", w.city);
    cJSON_AddNumberToObject(wx, "temp", w.temp);
    cJSON_AddNumberToObject(wx, "code", w.code);
    cJSON_AddStringToObject(wx, "text", weather::describe(w.code));
    cJSON_AddBoolToObject(wx, "isDay", w.is_day);
    cJSON_AddNumberToObject(wx, "feels", w.feels);
    cJSON_AddNumberToObject(wx, "humidity", w.humidity);
    cJSON_AddNumberToObject(wx, "wind", w.wind);
    cJSON_AddNumberToObject(wx, "tmin", w.days[0].tmin);  // today's range
    cJSON_AddNumberToObject(wx, "tmax", w.days[0].tmax);
    cJSON *days = cJSON_AddArrayToObject(wx, "days");  // today and the next two
    for (int i = 0; i < 3; i++) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "code", w.days[i].code);
        cJSON_AddNumberToObject(d, "tmin", w.days[i].tmin);
        cJSON_AddNumberToObject(d, "tmax", w.days[i].tmax);
        cJSON_AddItemToArray(days, d);
    }
    cJSON_AddStringToObject(wx, "error", w.error);
    return r;
}

static esp_err_t status_get(httpd_req_t *req) { return send_json(req, status_json()); }

static esp_err_t history_get(httpd_req_t *req)
{
    const size_t cap = 4096;
    char *b = (char *) heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) b = (char *) malloc(cap);
    if (!b) return httpd_resp_send_500(req);
    size_t n = 0;
    const int head = g_state.history_head;
#define HADD(...) buf_printf(b, cap, n, __VA_ARGS__)
    HADD("{\"step\":30,\"hashrate\":[");
    for (int i = 0; i < AF_HISTORY_LEN; i++) {
        int k = (head + i) % AF_HISTORY_LEN;
        float v = g_state.history[k];
        HADD("%s%d", i ? "," : "", isfinite(v) ? (int) v : 0);
    }
    HADD("],\"temp\":[");
    for (int i = 0; i < AF_HISTORY_LEN; i++) {
        int k = (head + i) % AF_HISTORY_LEN;
        float v = g_state.history_temp[k];
        HADD("%s%.1f", i ? "," : "", isfinite(v) ? v : 0.0f);
    }
    HADD("],\"power\":[");
    for (int i = 0; i < AF_HISTORY_LEN; i++) {
        int k = (head + i) % AF_HISTORY_LEN;
        float v = g_state.history_power[k];
        HADD("%s%.1f", i ? "," : "", isfinite(v) ? v : 0.0f);
    }
    HADD("]}");
#undef HADD
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_send(req, b, n < cap ? n : cap - 1);
    free(b);
    return r;
}

// Everything the Settings page shows. Secrets (passwords, tokens, URLs that may
// carry a key) are never in it, only whether they are set.
static cJSON *settings_json()
{
    const Settings &c = settings::get();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "ssid", c.wifi_ssid);
    cJSON_AddStringToObject(r, "hostname", c.hostname);
    cJSON_AddStringToObject(r, "ipwifi", c.ip_wifi);
    cJSON_AddStringToObject(r, "ipeth", c.ip_eth);
    cJSON_AddStringToObject(r, "ipmask", c.ip_mask);
    cJSON_AddStringToObject(r, "ipgw", c.ip_gw);
    cJSON_AddStringToObject(r, "ipdns", c.ip_dns);
    cJSON_AddStringToObject(r, "pages", c.pages);
    cJSON_AddNumberToObject(r, "disptype", c.display_type);
    cJSON_AddBoolToObject(r, "mempool", c.mempool_on);
    cJSON_AddStringToObject(r, "mpurl", c.mempool_url);
    cJSON_AddNumberToObject(r, "mpfee", c.mempool_fee_alert);
    cJSON_AddStringToObject(r, "mppool", c.mempool_pool_alert);
    cJSON_AddBoolToObject(r, "atune", c.autotune);
    cJSON_AddNumberToObject(r, "freq", c.freq_mhz);
    cJSON_AddNumberToObject(r, "mv", c.core_mv);
    cJSON_AddNumberToObject(r, "tgoal", c.tune_goal);
    cJSON_AddNumberToObject(r, "pcap", c.power_cap_w);
    cJSON_AddBoolToObject(r, "chiptune", c.chip_tune);
    cJSON_AddBoolToObject(r, "chipworkers", c.chip_workers);
    cJSON_AddBoolToObject(r, "chipClock", asic::PER_CHIP_CLOCK);
    cJSON_AddBoolToObject(r, "otaguard", c.ota_guard);
    cJSON_AddBoolToObject(r, "autoupdate", c.auto_update);
    cJSON_AddBoolToObject(r, "priceon", c.price_on);
    cJSON_AddNumberToObject(r, "pricesrc", c.price_src);
    cJSON_AddStringToObject(r, "pricezone", c.price_zone);
    cJSON_AddBoolToObject(r, "priceurlSet", c.price_url[0] != 0);  // may hold a token: never sent back
    cJSON_AddBoolToObject(r, "solaron", c.solar_on);
    cJSON_AddNumberToObject(r, "solartype", c.solar_type);
    cJSON_AddStringToObject(r, "solarhost", c.solar_host);
    cJSON_AddBoolToObject(r, "solartokSet", c.solar_token[0] != 0);  // never sent back
    cJSON_AddNumberToObject(r, "solarbase", c.solar_base_w);
    cJSON_AddBoolToObject(r, "solarurlSet", c.solar_url[0] != 0);  // may hold a token too
    cJSON_AddStringToObject(r, "solarpath", c.solar_path);
    cJSON_AddBoolToObject(r, "solarinv", c.solar_invert);
    cJSON_AddNumberToObject(r, "solarfull", c.solar_full_w);
    cJSON_AddNumberToObject(r, "solarlow", c.solar_low_pct);
    cJSON_AddBoolToObject(r, "heateron", c.heater_on);
    cJSON_AddNumberToObject(r, "heatcold", c.heater_cold_c);
    cJSON_AddNumberToObject(r, "heatwarm", c.heater_warm_c);
    cJSON_AddNumberToObject(r, "heateco", c.heater_eco_pct);
    cJSON_AddBoolToObject(r, "poolauto", c.pool_auto);
    cJSON_AddBoolToObject(r, "sproxy", c.stratum_proxy);
    cJSON_AddNumberToObject(r, "sproxyClients", proxy::client_count());
    cJSON_AddNumberToObject(r, "sproxyShares", proxy::shares_forwarded());
    cJSON_AddNumberToObject(r, "fleetw", c.fleet_budget_w);
    cJSON_AddNumberToObject(r, "fleetc", c.fleet_temp_c);
    cJSON_AddBoolToObject(r, "mqtton", c.mqtt_on);
    cJSON_AddStringToObject(r, "mqtturi", c.mqtt_uri);
    cJSON_AddStringToObject(r, "mqttuser", c.mqtt_user);
    cJSON_AddBoolToObject(r, "mqttpassSet", c.mqtt_pass[0] != 0);  // never sent back
    cJSON_AddStringToObject(r, "mqttpre", c.mqtt_prefix);
    cJSON_AddStringToObject(r, "pricepath", c.price_path);
    // rounded: a float's 0.260 is 0.25999999, which the form then refuses to save
    cJSON_AddNumberToObject(r, "pricemax", round(c.price_max * 10000.0) / 10000);
    cJSON_AddNumberToObject(r, "eprice", round(c.energy_price * 100000.0) / 100000);
    cJSON_AddStringToObject(r, "currency", c.currency);
    cJSON_AddBoolToObject(r, "quieton", c.quiet_on);
    cJSON_AddNumberToObject(r, "quietfrom", c.quiet_from);
    cJSON_AddNumberToObject(r, "quietto", c.quiet_to);
    cJSON_AddNumberToObject(r, "quietclk", c.quiet_clock_pct);
    cJSON_AddNumberToObject(r, "quietfan", c.quiet_fan_pct);
    cJSON_AddNumberToObject(r, "quietscr", c.quiet_screen_pct);
    cJSON_AddNumberToObject(r, "rephour", c.report_hour);
    cJSON_AddNumberToObject(r, "fantgt", c.fan_target_c);
    cJSON_AddNumberToObject(r, "tchipc", c.tuner_chip_c);
    cJSON_AddNumberToObject(r, "tvrc", c.tuner_vr_c);
    cJSON_AddNumberToObject(r, "fanmin", c.fan_min_pct);
    cJSON_AddBoolToObject(r, "quietShares", c.quiet_shares);
    cJSON_AddNumberToObject(r, "cerrWarn", c.chip_err_warn_pct);
    cJSON_AddNumberToObject(r, "fmode0", c.fan_mode[0]);
    cJSON_AddNumberToObject(r, "fmode1", c.fan_mode[1]);
    cJSON_AddNumberToObject(r, "fman0", c.fan_manual[0]);
    cJSON_AddNumberToObject(r, "fman1", c.fan_manual[1]);
    cJSON_AddNumberToObject(r, "theme", c.theme);
    cJSON_AddBoolToObject(r, "autoTheme", c.auto_theme);
    cJSON_AddNumberToObject(r, "tiles", c.tiles);
    cJSON_AddNumberToObject(r, "bright", c.brightness);
    cJSON_AddNumberToObject(r, "scroff", c.screen_off_min);
    cJSON_AddNumberToObject(r, "scrdim", c.screen_dim_pct);
    cJSON_AddNumberToObject(r, "defpage", c.default_page);
    cJSON_AddNumberToObject(r, "rotate", c.page_rotate_s);
    cJSON_AddBoolToObject(r, "rot180", c.rotate_180);
    cJSON_AddStringToObject(r, "city", c.city);
    cJSON_AddBoolToObject(r, "fahr", c.fahrenheit);
    cJSON_AddBoolToObject(r, "h24", c.clock_24h);
    cJSON_AddNumberToObject(r, "paymode", c.payout_mode);
    cJSON_AddNumberToObject(r, "payfee", c.payout_max_fee);
    cJSON_AddNumberToObject(r, "jobms", c.job_ms);
    cJSON_AddNumberToObject(r, "jobmsDefault", AF_JOB_INTERVAL_MS);
    cJSON_AddNumberToObject(r, "vrhz", c.vr_hz);
    cJSON_AddBoolToObject(r, "vrSupported", VR_SPEED_SETTING);
    // the webhook URL and bot token are secrets: say whether they're set, never send them
    cJSON_AddBoolToObject(r, "discordSet", c.discord_url[0] != 0);
    cJSON_AddBoolToObject(r, "tgSet", c.tg_token[0] != 0);
    cJSON_AddStringToObject(r, "tgchat", c.tg_chat);
    cJSON_AddNumberToObject(r, "notify", c.notify_events);
    cJSON_AddBoolToObject(r, "bap", c.bap_on);
    cJSON_AddBoolToObject(r, "hasBap", HAS_BAP);
    cJSON_AddBoolToObject(r, "blesetup", c.ble_setup);
    cJSON_AddBoolToObject(r, "hasEth", HAS_ETH);
    cJSON_AddBoolToObject(r, "apiTokenSet", c.api_token[0] != 0);
    cJSON_AddBoolToObject(r, "ethonly", c.eth_only);
    cJSON_AddStringToObject(r, "updurl", c.update_url);
    cJSON_AddNumberToObject(r, "updsrc", c.update_src);
    cJSON_AddBoolToObject(r, "updbeta", c.update_beta);
    cJSON_AddBoolToObject(r, "plugon", c.plug_on);
    cJSON_AddNumberToObject(r, "plugtype", c.plug_type);
    cJSON_AddStringToObject(r, "plughost", c.plug_host);
    cJSON_AddStringToObject(r, "plugpath", c.plug_path);
    cJSON_AddBoolToObject(r, "schedon", c.sched_on);
    cJSON_AddStringToObject(r, "sched", c.sched);
    cJSON_AddNumberToObject(r, "schedeco", c.sched_eco_pct);
    cJSON_AddStringToObject(r, "fcurve", c.fan_curve);
    cJSON_AddStringToObject(r, "lang", c.lang);
    cJSON_AddBoolToObject(r, "poolsmart", c.pool_smart);
    cJSON_AddNumberToObject(r, "poolrej", c.pool_rej_pct);
    cJSON_AddNumberToObject(r, "poolslow", c.pool_slow_ms);
    cJSON *lim = cJSON_AddObjectToObject(r, "limits");
    cJSON_AddNumberToObject(lim, "minFreq", AF_MIN_FREQ_MHZ);
    cJSON_AddNumberToObject(lim, "maxFreq", gates::max_freq());
    cJSON_AddNumberToObject(lim, "minMv", CONFIG_AF_MIN_CORE_MV);
    cJSON_AddNumberToObject(lim, "maxMv", gates::max_mv());
    cJSON_AddNumberToObject(lim, "chipCeil", CONFIG_AF_MAX_CHIP_TEMP);
    cJSON_AddNumberToObject(lim, "chipCrit", CONFIG_AF_CRIT_CHIP_TEMP);
    cJSON_AddNumberToObject(lim, "vrCeil", board::limits().vr_ceil_c);
    cJSON_AddNumberToObject(lim, "vrCrit", board::limits().vr_crit_c);
    cJSON_AddNumberToObject(lim, "maxPower", gates::max_power());
    cJSON *oc = cJSON_AddObjectToObject(r, "overclock");
    cJSON_AddBoolToObject(oc, "available", gates::available());
    cJSON_AddBoolToObject(oc, "unlocked", c.overclock);
    cJSON_AddBoolToObject(oc, "active", gates::active());
    cJSON_AddNumberToObject(oc, "stockFreq", gates::stock_max_freq());
    cJSON_AddNumberToObject(oc, "stockMv", gates::stock_max_mv());
    cJSON_AddNumberToObject(oc, "stockPower", gates::stock_max_power());
    cJSON_AddNumberToObject(oc, "cutoffPower", gates::stock_max_power() * 1.15f);
    cJSON_AddStringToObject(oc, "boardId", AF_BOARD_ID);  // boards/<id>.toml
    cJSON_AddNumberToObject(oc, "envFreq", gates::env_freq());
    cJSON_AddNumberToObject(oc, "envMv", gates::env_mv());
    cJSON_AddNumberToObject(oc, "envPowerPct", gates::env_power_pct());
    cJSON_AddNumberToObject(oc, "maxPowerPct", gates::MAX_POWER_PCT);
    return r;
}

static esp_err_t settings_get(httpd_req_t *req)
{
    return send_json(req, settings_json());
}

// "http(s)://host[...]": the mempool client appends "/api/..." to this.
static bool valid_base_url(const char *u)
{
    const char *h = !strncmp(u, "https://", 8) ? u + 8 : !strncmp(u, "http://", 7) ? u + 7 : nullptr;
    if (!h || !*h || *h == '/' || *h == ':') return false;
    for (const char *p = u; *p; p++)
        if (*p <= ' ' || *p == '"' || *p == '<' || *p == '>' || *p == '\\') return false;
    return true;
}

static bool copy_str(cJSON *root, const char *key, char *dst, size_t len)
{
    cJSON *v = cJSON_GetObjectItem(root, key);
    if (!cJSON_IsString(v)) return false;
    bool changed = strncmp(dst, v->valuestring, len) != 0;
    strncpy(dst, v->valuestring, len - 1);
    dst[len - 1] = 0;
    return changed;
}

static int get_int(cJSON *root, const char *key, int def, int lo, int hi)
{
    cJSON *v = cJSON_GetObjectItem(root, key);
    int r = def;
    if (cJSON_IsNumber(v)) r = v->valueint;
    else if (cJSON_IsString(v) && v->valuestring[0]) r = atoi(v->valuestring);
    return r < lo ? lo : r > hi ? hi : r;
}

static bool get_bool(cJSON *root, const char *key, bool def)
{
    cJSON *v = cJSON_GetObjectItem(root, key);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : def;
}

// Survives esp_restart() (not a power cut), so the next boot can say who asked.
#define RESTART_NOTE_MAGIC 0x52534e54
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    char why[80];
} s_restart_note;

// The client's address, also when it arrives as an IPv4-mapped IPv6 address.
static void peer_ip(httpd_req_t *req, char *out, size_t len)
{
    struct sockaddr_storage a;
    socklen_t al = sizeof(a);
    snprintf(out, len, "?");
    if (getpeername(httpd_req_to_sockfd(req), (struct sockaddr *) &a, &al) != 0) return;
    if (a.ss_family == AF_INET) {
        inet_ntop(AF_INET, &((struct sockaddr_in *) &a)->sin_addr, out, len);
#if CONFIG_LWIP_IPV6
    } else if (a.ss_family == AF_INET6) {
        const uint8_t *b = ((struct sockaddr_in6 *) &a)->sin6_addr.s6_addr;
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (memcmp(b, mapped, 12) == 0) snprintf(out, len, "%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
        else inet_ntop(AF_INET6, b, out, len);
#endif
    }
}

static void reboot_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(1000));
    board::shutdown();
    esp_restart();
}

static void reboot_because(const char *why);

static void schedule_reboot(httpd_req_t *req)
{
    char ip[48], why[sizeof(s_restart_note.why)];
    peer_ip(req, ip, sizeof(ip));
    snprintf(why, sizeof(why), "%s %s from %s", http_method_str((enum http_method) req->method), req->uri, ip);
    reboot_because(why);
}

// Restarts in the background (the reply, or an MQTT ack, still goes out) and
// leaves `why` for the next boot's log and History.
static void reboot_because(const char *why)
{
    snprintf(s_restart_note.why, sizeof(s_restart_note.why), "%s", why);
    s_restart_note.magic = RESTART_NOTE_MAGIC;
    ESP_LOGW(TAG, "restart requested: %s", s_restart_note.why);
    // shutdown + logging needs >2 kB. Short on internal RAM, the PSRAM stack will do
    // (no flash writes here); failing both, restart from this handler after a moment
    if (xTaskCreate(reboot_task, "reboot", 4096, NULL, 5, NULL) == pdPASS) return;
    if (xTaskCreateWithCaps(reboot_task, "reboot", 4096, NULL, 5, NULL, MALLOC_CAP_SPIRAM) == pdPASS) return;
    ESP_LOGE(TAG, "no memory for the restart task: restarting from the web task");
    vTaskDelay(pdMS_TO_TICKS(500));  // let the reply go out
    board::shutdown();
    esp_restart();
}

static esp_err_t settings_post(httpd_req_t *req)
{
    // on the heap: the Tuning form alone (price, solar, heater, quiet hours) is
    // past 1.5 kB, and one recv could return only part of it
    char *body = recv_body(req, 4096);
    if (!body) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty or too long");
    cJSON *j = json_parse(body);
    free(body);
    if (!j) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");

    if (via_setup_ap(req)) {
        // from the setup network: Wi-Fi and hostname only, whatever else was sent
        static const char *const KEEP[] = {"ssid", "wpass", "hostname"};
        cJSON *it = j->child;
        while (it) {
            cJSON *next = it->next;
            bool keep = false;
            for (const char *k : KEEP) keep |= it->string && strcmp(it->string, k) == 0;
            if (!keep) cJSON_Delete(cJSON_DetachItemViaPointer(j, it));
            it = next;
        }
    }

    Settings &c = settings::get();
    bool reboot = false;
    // Validate overclock unlock BEFORE mutating g_cfg so a 400 leaves state untouched
    bool oc = get_bool(j, "overclock", c.overclock);
    if (oc && !c.overclock) {
        char conf[16] = "";
        copy_str(j, "confirm", conf, sizeof(conf));
        if (strcmp(conf, "OVERCLOCK") != 0 || !gates::available()) {
            cJSON_Delete(j);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                       gates::available() ? "Type OVERCLOCK to unlock overclocking."
                                                          : "No overclock headroom is known for this board.");
        }
        ESP_LOGW(TAG, "overclock unlocked (stock limits %u MHz / %u mV / %.0f W)", (unsigned) (gates::stock_max_freq()),
                 (unsigned) gates::stock_max_mv(), gates::stock_max_power());
    }
    // network / pool: applied after a reboot
    // fixed addresses: checked together, before anything is changed
    {
        char w[16], e[16], m[16], g[16], d[16];
        strcpy(w, c.ip_wifi), strcpy(e, c.ip_eth), strcpy(m, c.ip_mask), strcpy(g, c.ip_gw), strcpy(d, c.ip_dns);
        bool ch = copy_str(j, "ipwifi", w, sizeof(w));
        ch |= copy_str(j, "ipeth", e, sizeof(e));
        ch |= copy_str(j, "ipmask", m, sizeof(m));
        ch |= copy_str(j, "ipgw", g, sizeof(g));
        ch |= copy_str(j, "ipdns", d, sizeof(d));
        if (ch) {
            if (!m[0]) strcpy(m, "255.255.255.0");
            if (const char *bad = staticip::check(w, e, m, g, d)) {
                cJSON_Delete(j);
                return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, bad);
            }
            // mask, router and DNS matter only once an address is fixed
            reboot |= w[0] || e[0] || c.ip_wifi[0] || c.ip_eth[0];
            strcpy(c.ip_wifi, w), strcpy(c.ip_eth, e), strcpy(c.ip_mask, m), strcpy(c.ip_gw, g), strcpy(c.ip_dns, d);
        }
    }
    char old_ssid[sizeof(c.wifi_ssid)], old_pass[sizeof(c.wifi_pass)];
    strcpy(old_ssid, c.wifi_ssid);
    strcpy(old_pass, c.wifi_pass);
    bool ssid_changed = copy_str(j, "ssid", c.wifi_ssid, sizeof(c.wifi_ssid));
    bool wifi_new = ssid_changed;
    {
        // empty means automatic; DHCP only learns a new name at boot
        char old_host[sizeof(c.hostname)];
        strcpy(old_host, c.hostname);
        if (copy_str(j, "hostname", c.hostname, sizeof(c.hostname))) {
            if (c.hostname[0] && !settings::valid_hostname(c.hostname)) {
                ESP_LOGW(TAG, "hostname '%s' ignored: use letters, digits and hyphens", c.hostname);
                strcpy(c.hostname, old_host);
            } else {
                reboot = true;
            }
        }
    }
    cJSON *wp = cJSON_GetObjectItem(j, "wpass");
    if (cJSON_IsString(wp)) {
        if (wp->valuestring[0]) wifi_new |= copy_str(j, "wpass", c.wifi_pass, sizeof(c.wifi_pass));
        else if (ssid_changed) c.wifi_pass[0] = 0;  // switching to an open SSID clears the old password
    }
    if (wifi_new) {
        wifi::network_edited();  // still on the old network until the restart
        reboot = true;
        // on trial: without a connection in two minutes the old network comes back
        // (wifi::tick). A second change during a trial keeps the one that worked.
        if (!c.wifi_ssid[0]) {
            c.wifi_trial = false;
        } else if (old_ssid[0] && !c.wifi_trial) {
            strcpy(c.wifi_old_ssid, old_ssid);
            strcpy(c.wifi_old_pass, old_pass);
            c.wifi_trial = true;
        }
    }

    // tuning: apply overclock flag BEFORE clamping freq/mv so both unlock and lock take effect immediately
    bool oc_changed = oc != c.overclock;
    c.overclock = oc;
    if (oc_changed && !oc) ESP_LOGW(TAG, "overclock locked: back to the stock limits");
    c.autotune = get_bool(j, "atune", c.autotune);
    c.freq_mhz = board::clamp_freq(get_int(j, "freq", c.freq_mhz, 0, 2000));
    c.core_mv = board::clamp_mv(get_int(j, "mv", c.core_mv, 0, 2000));
    bool chip_workers = get_bool(j, "chipworkers", c.chip_workers);
    bool workers_changed = chip_workers != c.chip_workers;
    c.chip_workers = chip_workers;
    // a new goal (or cap, or per-chip setting) means a new search
    int goal = get_int(j, "tgoal", c.tune_goal, 0, 2);
    int cap = get_int(j, "pcap", c.power_cap_w, 0, 2000);
    bool chip_tune = get_bool(j, "chiptune", c.chip_tune);
    bool retune = goal != c.tune_goal || (goal == 1 && cap != c.power_cap_w) || chip_tune != c.chip_tune || oc_changed;
    c.tune_goal = (uint8_t) goal;
    c.power_cap_w = (uint16_t) cap;
    c.chip_tune = chip_tune;
    int tchip = get_int(j, "tchipc", c.tuner_chip_c, 0, CONFIG_AF_MAX_CHIP_TEMP);
    if (tchip > 0 && tchip < 40) tchip = 40;
    int tvr = get_int(j, "tvrc", c.tuner_vr_c, 0, (int) board::limits().vr_ceil_c);
    if (tvr > 0 && tvr < 50) tvr = 50;
    c.tuner_chip_c = (uint8_t) tchip;
    c.tuner_vr_c = (uint8_t) tvr;
    c.fan_target_c = (uint8_t) get_int(j, "fantgt", c.fan_target_c, 40, 70);
    c.fan_min_pct = (uint8_t) get_int(j, "fanmin", c.fan_min_pct, 10, 100);
    c.quiet_shares = get_bool(j, "quietShares", c.quiet_shares);
    c.chip_err_warn_pct = (uint8_t) get_int(j, "cerrWarn", c.chip_err_warn_pct, 0, 50);
    c.fan_mode[0] = (uint8_t) get_int(j, "fmode0", c.fan_mode[0], 0, 2);
    c.fan_mode[1] = (uint8_t) get_int(j, "fmode1", c.fan_mode[1], 0, 2);
    {
        char fc[sizeof(c.fan_curve)];
        snprintf(fc, sizeof(fc), "%s", c.fan_curve);
        if (copy_str(j, "fcurve", fc, sizeof(fc))) {
            if (fancurve::valid(fc)) snprintf(c.fan_curve, sizeof(c.fan_curve), "%s", fc);
            else ESP_LOGW(TAG, "fan curve '%s' ignored: up to 4 points like 50:30,65:80, temperatures rising", fc);
        }
    }
    c.fan_manual[0] = (uint8_t) get_int(j, "fman0", c.fan_manual[0], 20, 100);
    c.fan_manual[1] = (uint8_t) get_int(j, "fman1", c.fan_manual[1], 20, 100);
    c.tiles = (uint8_t) get_int(j, "tiles", c.tiles, 0, 1);
    uint8_t theme = (uint8_t) get_int(j, "theme", c.theme, 0, 3);
    bool auto_thm = get_bool(j, "autoTheme", c.auto_theme);
    if (theme != c.theme || auto_thm != c.auto_theme) {
        c.theme = theme;
        c.auto_theme = auto_thm;
        display::rebuild_ui();  // the screen UI is built with the theme's palette
    }

    // display: applied immediately
    c.brightness = (uint8_t) get_int(j, "bright", c.brightness, 5, 100);
    c.screen_off_min = (uint8_t) get_int(j, "scroff", c.screen_off_min, 0, 240);
    c.screen_dim_pct = (uint8_t) get_int(j, "scrdim", c.screen_dim_pct, 0, 50);
    c.default_page = (uint8_t) get_int(j, "defpage", c.default_page, 0, 10);
    c.page_rotate_s = (uint8_t) get_int(j, "rotate", c.page_rotate_s, 0, 255);
    bool rot = get_bool(j, "rot180", c.rotate_180);
    if (rot != c.rotate_180) display::set_rotation(rot);
    c.rotate_180 = rot;
    display::set_brightness(c.brightness);

    // clock & weather
    bool wx_changed = copy_str(j, "city", c.city, sizeof(c.city));
    if (wx_changed) c.lat = c.lon = 0;  // re-geocode
    bool fahr = get_bool(j, "fahr", c.fahrenheit);
    wx_changed |= fahr != c.fahrenheit;
    c.fahrenheit = fahr;
    c.clock_24h = get_bool(j, "h24", c.clock_24h);
    if (copy_str(j, "pages", c.pages, sizeof(c.pages))) ui::reload_pages();
    int dt = get_int(j, "disptype", c.display_type, 0, 1);
    if (dt != c.display_type) reboot = true;  // the panel driver is chosen at boot
    c.display_type = (uint8_t) dt;
    bool mp_on = get_bool(j, "mempool", c.mempool_on);
    char old_mp[sizeof(c.mempool_url)];
    strcpy(old_mp, c.mempool_url);
    bool mp_changed = copy_str(j, "mpurl", c.mempool_url, sizeof(c.mempool_url)) || mp_on != c.mempool_on;
    if (!valid_base_url(c.mempool_url)) {
        ESP_LOGW(TAG, "mempool URL '%s' ignored: needs http:// or https:// and a host", c.mempool_url);
        strcpy(c.mempool_url, old_mp);
    }
    c.mempool_on = mp_on;
    // strip a trailing slash so "/api/..." can be appended
    size_t ml = strlen(c.mempool_url);
    if (ml && c.mempool_url[ml - 1] == '/') c.mempool_url[ml - 1] = 0;
    c.mempool_fee_alert = (uint16_t) get_int(j, "mpfee", c.mempool_fee_alert, 0, 10000);
    copy_str(j, "mppool", c.mempool_pool_alert, sizeof(c.mempool_pool_alert));
    // solo payout check and chip timing: picked up live
    c.payout_mode = (uint8_t) get_int(j, "paymode", c.payout_mode, 0, 1);
    c.payout_max_fee = (uint8_t) get_int(j, "payfee", c.payout_max_fee, 0, 100);
    int jm = get_int(j, "jobms", c.job_ms, 0, 5000);
    c.job_ms = (uint16_t) (jm && jm < 50 ? 50 : jm);
    int vr = get_int(j, "vrhz", (int) c.vr_hz, 0, 100000);
    if (vr && vr < 5000) vr = 5000;
    if ((uint32_t) vr != c.vr_hz) {
        c.vr_hz = (uint32_t) vr;
        asic::set_vr_freq(c.vr_hz, board::is_powered());
    }
    // notifications: an empty field keeps what is saved, "notifyClear" removes all
    if (get_bool(j, "notifyClear", false)) c.discord_url[0] = c.tg_token[0] = c.tg_chat[0] = 0;
    cJSON *dv = cJSON_GetObjectItem(j, "discord");
    if (cJSON_IsString(dv) && dv->valuestring[0]) {
        if (notify::valid_discord(dv->valuestring) && strlen(dv->valuestring) < sizeof(c.discord_url))
            snprintf(c.discord_url, sizeof(c.discord_url), "%s", dv->valuestring);
        else ESP_LOGW(TAG, "Discord webhook ignored: it has to be a https://discord.com/api/webhooks/ address");
    }
    cJSON *tv = cJSON_GetObjectItem(j, "tgtoken");
    if (cJSON_IsString(tv) && tv->valuestring[0]) {
        if (notify::valid_tg_token(tv->valuestring)) snprintf(c.tg_token, sizeof(c.tg_token), "%s", tv->valuestring);
        else ESP_LOGW(TAG, "Telegram bot token ignored: it looks like 123456789:AA...");
    }
    cJSON *cv = cJSON_GetObjectItem(j, "tgchat");
    if (cJSON_IsString(cv)) {
        // a chat id (-100123...) or @channelname
        bool ok = strlen(cv->valuestring) < sizeof(c.tg_chat);
        for (const char *p = cv->valuestring; *p && ok; p++)
            ok = (*p >= '0' && *p <= '9') || *p == '-' || *p == '@' || *p == '_' || (*p >= 'a' && *p <= 'z') ||
                 (*p >= 'A' && *p <= 'Z');
        if (ok) snprintf(c.tg_chat, sizeof(c.tg_chat), "%s", cv->valuestring);
    }
    c.notify_events = (uint8_t) get_int(j, "notify", c.notify_events, 0, 0xff);
    cJSON *at = cJSON_GetObjectItem(j, "apiToken");
    if (cJSON_IsString(at)) snprintf(c.api_token, sizeof(c.api_token), "%s", at->valuestring);
    cJSON *ep = cJSON_GetObjectItem(j, "eprice");
    if (cJSON_IsNumber(ep) && ep->valuedouble >= 0 && ep->valuedouble < 1000) c.energy_price = (float) ep->valuedouble;
    copy_str(j, "currency", c.currency, sizeof(c.currency));
    bool bap_on = get_bool(j, "bap", c.bap_on);
    if (bap_on != c.bap_on) reboot = true;  // the port is opened at boot
    c.bap_on = bap_on;
    c.ble_setup = get_bool(j, "blesetup", c.ble_setup);
    const bool eth_only_was = c.eth_only;
    c.eth_only = get_bool(j, "ethonly", c.eth_only);
    c.ota_guard = get_bool(j, "otaguard", c.ota_guard);
    c.auto_update = get_bool(j, "autoupdate", c.auto_update);

    // quiet hours
    c.quiet_on = get_bool(j, "quieton", c.quiet_on);
    c.quiet_from = (uint8_t) get_int(j, "quietfrom", c.quiet_from, 0, 23);
    c.quiet_to = (uint8_t) get_int(j, "quietto", c.quiet_to, 0, 23);
    c.quiet_clock_pct = (uint8_t) get_int(j, "quietclk", c.quiet_clock_pct, 50, 100);
    c.quiet_fan_pct = (uint8_t) get_int(j, "quietfan", c.quiet_fan_pct, 20, 100);
    c.quiet_screen_pct = (uint8_t) get_int(j, "quietscr", c.quiet_screen_pct, 0, 100);
    c.report_hour = (uint8_t) get_int(j, "rephour", c.report_hour, 0, 23);

    // electricity price
    c.price_on = get_bool(j, "priceon", c.price_on);
    c.price_src = (uint8_t) get_int(j, "pricesrc", c.price_src, 0, 1);
    char zone[sizeof(c.price_zone)];
    snprintf(zone, sizeof(zone), "%s", c.price_zone);
    if (copy_str(j, "pricezone", zone, sizeof(zone))) {
        for (char *p = zone; *p; p++) *p = (char) toupper((unsigned char) *p);
        snprintf(c.price_zone, sizeof(c.price_zone), "%s", zone);
    }
    char purl[sizeof(c.price_url)];
    snprintf(purl, sizeof(purl), "%s", c.price_url);
    if (copy_str(j, "priceurl", purl, sizeof(purl)) && purl[0]) {  // empty keeps the saved one
        if (valid_base_url(purl)) snprintf(c.price_url, sizeof(c.price_url), "%s", purl);
        else ESP_LOGW(TAG, "price URL ignored: needs http:// or https:// and a host");
    }
    copy_str(j, "pricepath", c.price_path, sizeof(c.price_path));
    cJSON *pm = cJSON_GetObjectItem(j, "pricemax");
    if (cJSON_IsNumber(pm) && pm->valuedouble > -1000 && pm->valuedouble < 100000) c.price_max = (float) pm->valuedouble;

    // solar surplus
    c.solar_on = get_bool(j, "solaron", c.solar_on);
    {
        char su[sizeof(c.solar_url)];
        snprintf(su, sizeof(su), "%s", c.solar_url);
        if (copy_str(j, "solarurl", su, sizeof(su)) && su[0]) {  // empty keeps the saved one
            if (valid_base_url(su)) snprintf(c.solar_url, sizeof(c.solar_url), "%s", su);
            else ESP_LOGW(TAG, "solar URL ignored: needs http:// or https:// and a host");
        }
    }
    c.solar_type = (uint8_t) get_int(j, "solartype", c.solar_type, 0, 7);
    c.solar_base_w = (uint16_t) get_int(j, "solarbase", c.solar_base_w, 0, 20000);
    {
        char sh[sizeof(c.solar_host)];
        snprintf(sh, sizeof(sh), "%s", c.solar_host);
        if (copy_str(j, "solarhost", sh, sizeof(sh))) {
            size_t n = strlen(sh);
            while (n && sh[n - 1] == '/') sh[--n] = 0;
            bool ok = true;
            for (const char *p = sh; *p; p++) ok &= *p > ' ' && *p != '"' && *p != '<' && *p != '>' && *p != '\\';
            if (ok) snprintf(c.solar_host, sizeof(c.solar_host), "%s", sh);
        }
        char tok[sizeof(c.solar_token)] = "";
        if (copy_str(j, "solartok", tok, sizeof(tok)) && tok[0]) {  // empty keeps the saved one
            bool ok = true;
            for (const char *p = tok; *p; p++) ok &= *p > ' ' && *p < 127;
            if (ok) snprintf(c.solar_token, sizeof(c.solar_token), "%s", tok);
        }
        if (c.solar_type != 7) c.solar_token[0] = 0;  // picking another source is how it is removed
    }
    copy_str(j, "solarpath", c.solar_path, sizeof(c.solar_path));
    c.solar_invert = get_bool(j, "solarinv", c.solar_invert);
    c.solar_full_w = (uint16_t) get_int(j, "solarfull", c.solar_full_w, 0, 20000);
    c.solar_low_pct = (uint8_t) get_int(j, "solarlow", c.solar_low_pct, 0, 100);
    // heater mode
    c.heater_on = get_bool(j, "heateron", c.heater_on);
    c.heater_cold_c = (int8_t) get_int(j, "heatcold", c.heater_cold_c, -40, 40);
    c.heater_warm_c = (int8_t) get_int(j, "heatwarm", c.heater_warm_c, -40, 45);
    c.heater_eco_pct = (uint8_t) get_int(j, "heateco", c.heater_eco_pct, 30, 100);
    c.pool_auto = get_bool(j, "poolauto", c.pool_auto);
    const bool sproxy_was = c.stratum_proxy;
    c.stratum_proxy = get_bool(j, "sproxy", c.stratum_proxy);
    const bool sproxy_changed = sproxy_was != c.stratum_proxy;
    c.fleet_budget_w = (uint16_t) get_int(j, "fleetw", c.fleet_budget_w, 0, 20000);
    c.fleet_temp_c = (uint8_t) get_int(j, "fleetc", c.fleet_temp_c, 0, 90);
    c.pool_smart = get_bool(j, "poolsmart", c.pool_smart);
    c.pool_rej_pct = (uint8_t) get_int(j, "poolrej", c.pool_rej_pct, 2, 50);
    c.pool_slow_ms = (uint16_t) get_int(j, "poolslow", c.pool_slow_ms, 500, 20000);
    {
        const bool beta = get_bool(j, "updbeta", c.update_beta);
        if (beta != c.update_beta) {
            c.update_beta = beta;
            fwupdate::check_now();
        }
    }
    // where updates are looked for and downloaded from
    {
        const uint8_t src_was = c.update_src;
        char url_was[sizeof(c.update_url)];
        strcpy(url_was, c.update_url);
        char uu[sizeof(c.update_url)];
        snprintf(uu, sizeof(uu), "%s", c.update_url);
        if (copy_str(j, "updurl", uu, sizeof(uu))) {
            size_t ul = strlen(uu);
            while (ul && uu[ul - 1] == '/') uu[--ul] = 0;
            if (!uu[0] || valid_base_url(uu)) snprintf(c.update_url, sizeof(c.update_url), "%s", uu);
            else ESP_LOGW(TAG, "update address ignored: needs http:// or https:// and a host");
        }
        c.update_src = (uint8_t) get_int(j, "updsrc", c.update_src, 0, 3);
        if (c.update_src == 3 && !c.update_url[0]) c.update_src = 0;  // no address, nothing to ask
        if (c.update_src != src_was || (c.update_src == 3 && strcmp(c.update_url, url_was))) fwupdate::source_changed();
    }
    // smart plug
    bool plug_changed = false;
    {
        const bool was = c.plug_on;
        c.plug_on = get_bool(j, "plugon", c.plug_on);
        const uint8_t plug_was = c.plug_type;
        char plug_at[sizeof(c.plug_host)];
        strcpy(plug_at, c.plug_host);
        c.plug_type = (uint8_t) get_int(j, "plugtype", c.plug_type, 0, 3);
        char ph[sizeof(c.plug_host)];
        snprintf(ph, sizeof(ph), "%s", c.plug_host);
        if (copy_str(j, "plughost", ph, sizeof(ph))) {
            size_t pl = strlen(ph);
            while (pl && ph[pl - 1] == '/') ph[--pl] = 0;
            bool ok = true;
            for (const char *p = ph; *p; p++) ok &= *p > ' ' && *p != '"' && *p != '<' && *p != '>' && *p != '\\';
            if (ok) snprintf(c.plug_host, sizeof(c.plug_host), "%s", ph);
        }
        copy_str(j, "plugpath", c.plug_path, sizeof(c.plug_path));
        if (c.plug_type != plug_was || strcmp(c.plug_host, plug_at)) c.plug_ratio = 0;  // learned on the other plug
        plug_changed = (was != c.plug_on || c.plug_on);
    }
    // weekly schedule
    c.sched_on = get_bool(j, "schedon", c.sched_on);
    c.sched_eco_pct = (uint8_t) get_int(j, "schedeco", c.sched_eco_pct, 30, 100);
    {
        cJSON *sv = cJSON_GetObjectItem(j, "sched");
        if (cJSON_IsString(sv)) {
            bool ok = strlen(sv->valuestring) == 168;
            for (const char *p = sv->valuestring; *p && ok; p++) ok = *p == 'n' || *p == 'e' || *p == 'o';
            if (ok) snprintf(c.sched, sizeof(c.sched), "%s", sv->valuestring);
            else ESP_LOGW(TAG, "schedule ignored: 168 letters n/e/o, Monday 00:00 first");
        }
    }
    {
        char lg[sizeof(c.lang)];
        snprintf(lg, sizeof(lg), "%s", c.lang);
        if (copy_str(j, "lang", lg, sizeof(lg))) {
            static const char *const LANGS[] = {"en", "de", "ro", "es", "fr"};
            for (const char *l : LANGS)
                if (!strcmp(lg, l)) snprintf(c.lang, sizeof(c.lang), "%s", l);
        }
    }
    // Home Assistant (MQTT)
    bool mqtt_changed = false;
    {
        const bool was_on = c.mqtt_on;
        char uri[sizeof(c.mqtt_uri)], user[sizeof(c.mqtt_user)], pre[sizeof(c.mqtt_prefix)];
        snprintf(uri, sizeof(uri), "%s", c.mqtt_uri);
        snprintf(user, sizeof(user), "%s", c.mqtt_user);
        snprintf(pre, sizeof(pre), "%s", c.mqtt_prefix);
        c.mqtt_on = get_bool(j, "mqtton", c.mqtt_on);
        copy_str(j, "mqtturi", c.mqtt_uri, sizeof(c.mqtt_uri));
        copy_str(j, "mqttuser", c.mqtt_user, sizeof(c.mqtt_user));
        copy_str(j, "mqttpre", c.mqtt_prefix, sizeof(c.mqtt_prefix));
        if (!c.mqtt_prefix[0]) snprintf(c.mqtt_prefix, sizeof(c.mqtt_prefix), "homeassistant");
        char mp[sizeof(c.mqtt_pass)] = "";
        bool pass_new = copy_str(j, "mqttpass", mp, sizeof(mp)) && mp[0];  // empty keeps the saved one
        if (pass_new) snprintf(c.mqtt_pass, sizeof(c.mqtt_pass), "%s", mp);
        mqtt_changed = was_on != c.mqtt_on || strcmp(uri, c.mqtt_uri) || strcmp(user, c.mqtt_user) ||
                       strcmp(pre, c.mqtt_prefix) || pass_new;
    }

    cJSON_Delete(j);
    settings::save();
    uint32_t dom = events::DOM_PRICE | events::DOM_SOLAR;
    if (plug_changed) dom |= events::DOM_PLUG;
    if (mqtt_changed) dom |= events::DOM_MQTT;
    if (sproxy_changed) dom |= events::DOM_PROXY;
    if (eth_only_was != c.eth_only) dom |= events::DOM_ETH;
    if (workers_changed) dom |= events::DOM_POOLS;
    if (retune && c.autotune) dom |= events::DOM_TUNING;
    if (wx_changed) dom |= events::DOM_WEATHER;
    if (mp_changed) dom |= events::DOM_MEMPOOL;
    events::publish_settings(dom);

    if (reboot) {
        httpd_resp_sendstr(req, "Saved. Rebooting to apply...");
        schedule_reboot(req);
    } else {
        httpd_resp_sendstr(req, "Saved.");
    }
    return ESP_OK;
}

static esp_err_t retune_post(httpd_req_t *req)
{
    settings::get().autotune = true;
    settings::save();
    tuner::restart();
    return httpd_resp_sendstr(req, "Auto-tune restarted. A full search takes 1-2 hours.");
}

static esp_err_t tuner_profile_get(httpd_req_t *req) { return send_json(req, tuner::profile_json()); }

static esp_err_t tuner_sweep_post(httpd_req_t *req)
{
    tuner::start_sweep();
    return httpd_resp_sendstr(req, "V/F curve sweep started.");
}

// Prometheus text format, for Grafana and friends.
static esp_err_t metrics_get(httpd_req_t *req)
{
    char q[32], v[8];
    bool with_swarm = httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
                      httpd_query_key_value(q, "swarm", v, sizeof(v)) == ESP_OK && v[0] == '1';
    const MinerState &s = g_state;
    const size_t cap = with_swarm ? 12288 : 6144;
    char *b = (char *) heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) return httpd_resp_send_500(req);
    size_t n = 0;
#define ADD(...) buf_printf(b, cap, n, __VA_ARGS__)
    ADD("axeforge_info{board=\"%s\",version=\"%s\",asic=\"%s\"} 1\n", AF_BOARD_ID, esp_app_get_description()->version, asic::MODEL);
    ADD("axeforge_hashrate_ghs %.1f\naxeforge_expected_ghs %.1f\naxeforge_error_percent %.3f\n", s.hashrate_ghs, s.expected_ghs, s.error_pct);
    ADD("axeforge_power_watts %.2f\naxeforge_input_volts %.3f\naxeforge_core_volts %.3f\naxeforge_core_amps %.2f\n", s.pin, s.vin, s.vout, s.iout);
    if (s.vrm_eff_pct > 0) ADD("axeforge_vrm_efficiency_percent %.1f\naxeforge_vrm_loss_watts %.2f\n", s.vrm_eff_pct, s.vrm_loss_w);
    if (s.rth_cw > 0) ADD("axeforge_thermal_resistance_cw %.3f\n", s.rth_cw);
    ADD("axeforge_rx_crc_errors_total %lu\n", (unsigned long) s.rx_crc_err);
    ADD("axeforge_chip_temp_max_celsius %.1f\naxeforge_vr_temp_celsius %.1f\n", s.chip_temp_max, s.vr_temp);
    ADD("axeforge_frequency_mhz %u\naxeforge_core_mv %u\naxeforge_uptime_seconds %lu\n", s.freq_mhz, s.core_mv, (unsigned long) s.uptime_s);
    ADD("axeforge_mining %d\naxeforge_overclocked %d\naxeforge_throttle_pct %u\n", s.status == SysStatus::Mining, gates::active(), throttle::pct());
    const float sx = solar::export_w();
    if (!isnan(sx)) ADD("axeforge_solar_export_watts %.1f\n", sx);
    ADD("axeforge_shares_accepted_total %lu\naxeforge_shares_rejected_total %lu\naxeforge_blocks_found_total %lu\naxeforge_best_difficulty %.0f\n",
        (unsigned long) s.shares_accepted, (unsigned long) s.shares_rejected, (unsigned long) s.blocks_found, s.best_diff);
    {
        const float wall = plug::wall();
        if (!isnan(wall)) ADD("axeforge_wall_watts %.1f\n", wall);
        ADD("axeforge_free_internal_bytes %u\naxeforge_boost_seconds %lu\naxeforge_safe_mode %d\naxeforge_network_difficulty %.0f\n",
            (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned long) boost::remaining_s(), crashlog::safe_mode(),
            work::nbits_to_difficulty(s.network_nbits));
    }
    for (int i = 0; i < 2; i++) ADD("axeforge_fan_rpm{fan=\"%d\"} %u\naxeforge_fan_percent{fan=\"%d\"} %u\n", i + 1, s.fan_rpm[i], i + 1, s.fan_duty[i]);
    for (int i = 0; i < AF_NUM_ASICS; i++) ADD("axeforge_chip_ghs{chip=\"%d\"} %.1f\naxeforge_chip_temp_celsius{chip=\"%d\"} %.1f\naxeforge_chip_active_clusters{chip=\"%d\"} %d\n", i + 1, s.chip_ghs[i], i + 1, s.chip_temp[i], i + 1, __builtin_popcount((unsigned) s.chip_core_mask[i]));
    for (int i = 0; i < AF_POOLS; i++) {
        const PoolState &p = s.pools[i];
        if (!p.enabled) continue;
        ADD("axeforge_pool_connected{pool=\"%d\"} %d\naxeforge_pool_ping_ms{pool=\"%d\"} %lu\n", i + 1, p.connected, i + 1, (unsigned long) p.ping_ms);
        ADD("axeforge_pool_accepted_total{pool=\"%d\"} %lu\naxeforge_pool_rejected_total{pool=\"%d\"} %lu\n", i + 1, (unsigned long) p.accepted, i + 1, (unsigned long) p.rejected);
        if (p.lag_blocks) ADD("axeforge_pool_block_lag_ms{pool=\"%d\"} %lu\n", i + 1, (unsigned long) p.lag_ms);
    }
    if (with_swarm && n < cap) n += swarm::metrics_prom(b + n, cap - n);
#undef ADD
    httpd_resp_set_type(req, "text/plain; version=0.0.4");
    esp_err_t r = httpd_resp_send(req, b, n < cap ? n : cap - 1);
    free(b);
    return r;
}

// {"reset":true}: the heatsink was cleaned, learn again
static esp_err_t dust_post(httpd_req_t *req)
{
    dust::reset();
    return httpd_resp_sendstr(req, "Thanks! Learning how it runs clean over the next week.");
}

static esp_err_t energy_post(httpd_req_t *req)
{
    energy::reset_totals();
    return httpd_resp_sendstr(req, "Energy totals reset.");
}

// {"hours":1..12}, 0 stops it
static esp_err_t boost_post(httpd_req_t *req)
{
    char *body = recv_body(req, 64);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    cJSON *h = cJSON_GetObjectItem(j, "hours");
    const int hours = cJSON_IsNumber(h) ? h->valueint : -1;
    cJSON_Delete(j);
    if (hours < 0 || hours > 12) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "hours: 0 to 12");
    boost::start(hours);
    char msg[64];
    if (hours) snprintf(msg, sizeof(msg), "Full power for %d hour%s.", hours, hours == 1 ? "" : "s");
    else snprintf(msg, sizeof(msg), "Boost off.");
    return httpd_resp_sendstr(req, msg);
}

static esp_err_t poolstats_get(httpd_req_t *req) { return send_json(req, poolstats::json()); }
static esp_err_t bests_get(httpd_req_t *req) { return send_json(req, stats::days_json()); }
static esp_err_t proofs_get(httpd_req_t *req) { return send_json(req, proofs::json()); }

static esp_err_t incidents_get(httpd_req_t *req) { return send_json(req, incidents::json()); }
static esp_err_t health_get(httpd_req_t *req) { return send_json(req, health::json()); }
static esp_err_t psu_get(httpd_req_t *req) { return send_json(req, psu::history_json()); }

static esp_err_t health_reset_post(httpd_req_t *req)
{
    health::reset();
    return httpd_resp_sendstr(req, "Learning each chip's normal again over the next two days.");
}

// One text file with what a bug report needs: firmware, board, state, the
// settings page (no secrets in it), pools without user names or passwords,
// incidents, chip health and the recent log. Saved from the Logs page.
static void send_part(httpd_req_t *req, const char *title, cJSON *j)
{
    char head[64];
    snprintf(head, sizeof(head), "\n===== %s =====\n", title);
    httpd_resp_send_chunk(req, head, HTTPD_RESP_USE_STRLEN);
    if (!j) return;
    char *t = cJSON_Print(j);
    cJSON_Delete(j);
    if (t) httpd_resp_send_chunk(req, t, HTTPD_RESP_USE_STRLEN);
    free(t);
}

static esp_err_t support_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"axeforge-support.txt\"");
    char head[200];
    snprintf(head, sizeof(head), "AxeForge support file\nfirmware %s\nboard %s (%s)\nuptime %lu s\nreset %s\nlast emergency: %s\n",
             esp_app_get_description()->version, AF_BOARD_NAME, AF_BOARD_ID, (unsigned long) g_state.uptime_s, g_state.reset_reason,
             monitor::last_emergency());
    httpd_resp_send_chunk(req, head, HTTPD_RESP_USE_STRLEN);
    send_part(req, "status", status_json());
    send_part(req, "settings", settings_json());
    char *pools = settings::pools_to_json();
    cJSON *pl = pools ? json_parse(pools) : nullptr;
    free(pools);
    cJSON *p;
    if (pl) cJSON_ArrayForEach(p, pl)
        {
            cJSON_DeleteItemFromObject(p, "user");
            cJSON_DeleteItemFromObject(p, "pass");
        }
    send_part(req, "pools", pl);
    send_part(req, "incidents", incidents::json());
    send_part(req, "health", health::json());
    send_part(req, "energy", energy::json());
    send_part(req, "log", nullptr);
    const size_t max = 12 * 1024;
    char *text = (char *) heap_caps_malloc(max, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!text) text = (char *) malloc(max);
    if (text) {
        logbuf::read(0, text, max);
        httpd_resp_send_chunk(req, text, HTTPD_RESP_USE_STRLEN);
        free(text);
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t vfloor_clear_post(httpd_req_t *req)
{
    voltfloor::clear();
    return httpd_resp_sendstr(req, "Voltage floors cleared. The tuner can try lower voltages again.");
}

static esp_err_t incidents_clear_post(httpd_req_t *req)
{
    incidents::clear();
    return httpd_resp_sendstr(req, "History cleared.");
}

static esp_err_t ota_keep_post(httpd_req_t *req)
{
    ota_guard::keep();
    return httpd_resp_sendstr(req, "Keeping this firmware.");
}

// Find this miner: POST with an empty body blinks the screen for 30 s, "0" stops it
// early, any other number of seconds (up to 300) blinks that long.
static esp_err_t identify_post(httpd_req_t *req)
{
    char buf[8] = {0};
    int n = req->content_len > 0 ? httpd_req_recv(req, buf, sizeof(buf) - 1) : 0;
    int sec = n > 0 ? atoi(buf) : 30;
    if (sec <= 0) {
        identify::stop();
        return httpd_resp_sendstr(req, "Stopped.");
    }
    if (sec > 300) sec = 300;
    identify::start(sec);
    return httpd_resp_sendstr(req, "Blinking.");
}

static esp_err_t restart_post(httpd_req_t *req)
{
    httpd_resp_sendstr(req, "Rebooting...");
    schedule_reboot(req);
    return ESP_OK;
}

// This image's board tag, kept in the binary so the next upload can check it.
// External linkage and a real reference (logged in web::start) so neither the
// compiler nor --gc-sections can drop it.
extern const char af_board_tag[];
const char af_board_tag[] = AF_BOARD_TAG;

// Raw .bin upload (the app image, not the factory image).
static esp_err_t ota_post(httpd_req_t *req)
{
    fwupdate::Writer w;
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (!next) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA partition");
    if (req->content_len < 0x10000 || req->content_len > next->size)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "file size looks wrong");
    ESP_LOGW(TAG, "OTA upload started (%d bytes)", req->content_len);
    if (!w.begin()) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, w.error());

    // mining keeps running; only the HTTP task is busy while writing
    const int CHUNK = 4096;
    char *buf = (char *) heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = (char *) malloc(CHUNK);
    if (!buf) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    int remaining = req->content_len, timeouts = 0;
    bool ok = true;
    while (remaining > 0) {
        int n = httpd_req_recv(req, buf, remaining < CHUNK ? remaining : CHUNK);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts <= 3) continue;
            ok = false;
            break;
        }
        if (n <= 0 || !w.feed(buf, n)) {
            ok = false;
            break;
        }
        timeouts = 0;
        remaining -= n;
    }
    free(buf);
    if (w.wrong_board()) {
        w.abort();
        ESP_LOGE(TAG, "OTA refused: image is for '%s', this is '%s'", w.found_board(), AF_BOARD_ID);
        char msg[160];
        snprintf(msg, sizeof(msg), "Upload refused: that firmware is for the %s build, this miner needs the %s build.",
                 w.found_board(), AF_BOARD_ID);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, msg);
    }
    if (!ok) {
        w.abort();
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Upload rejected: not a valid AxeForge app image");
    }
    if (!w.finish()) {
        ESP_LOGE(TAG, "OTA refused: %s", w.error());
        char msg[160];
        snprintf(msg, sizeof(msg), "Upload refused: %s.", w.error());
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, msg);
    }
    ota_guard::armed(w.partition());
    ESP_LOGW(TAG, "OTA written to %s, rebooting", w.partition()->label);
    httpd_resp_sendstr(req, "Update installed. Rebooting...");
    schedule_reboot(req);
    return ESP_OK;
}

// Self-update: POST "check" asks GitHub again; any other body installs the newer
// release now (the status's update object reports progress).
static esp_err_t update_post(httpd_req_t *req)
{
    char buf[16] = {0};
    int n = req->content_len > 0 ? httpd_req_recv(req, buf, sizeof(buf) - 1) : 0;
    if (n > 0 && strncmp(buf, "check", 5) == 0) {
        fwupdate::check_now();
        return httpd_resp_sendstr(req, "Checking for a new release...");
    }
    if (!fwupdate::install_now())
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No newer release to install, or an update is already running.");
    return httpd_resp_sendstr(req, "Downloading the update. The miner restarts when it's installed.");
}

// ------------------------------------------------------------------ pools
static esp_err_t pools_get(httpd_req_t *req)
{
    char *pools = settings::pools_to_json();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddItemToObject(r, "pools", json_parse(pools));
    free(pools);
    cJSON_AddStringToObject(r, "mode", settings::get().pool_mode == PoolMode::Failover ? "failover" : "split");
    return send_json(req, r);
}

static esp_err_t pools_post(httpd_req_t *req)
{
    char *body = recv_body(req, 4096);
    if (!body) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty");
    cJSON *j = json_parse(body);
    free(body);
    if (!j) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
    PoolCfg before[AF_MAX_POOLS];
    memcpy(before, settings::get().pools, sizeof(before));
    cJSON *list = cJSON_GetObjectItem(j, "pools");
    if (cJSON_IsArray(list)) {
        char *s = cJSON_PrintUnformatted(list);
        settings::pools_from_json(s);
        free(s);
    }
    cJSON *mode = cJSON_GetObjectItem(j, "mode");
    if (cJSON_IsString(mode)) settings::get().pool_mode = strcmp(mode->valuestring, "failover") ? PoolMode::Split : PoolMode::Failover;
    cJSON_Delete(j);
    settings::save();
    // Payout-hijack protection: always record and alert on pool URL or payout user changes
    char who[48];
    peer_ip(req, who, sizeof(who));
    const PoolCfg *after = settings::get().pools;
    for (int i = 0; i < AF_MAX_POOLS; i++) {
        if (strcmp(before[i].url, after[i].url) != 0 || strcmp(before[i].user, after[i].user) != 0 ||
            before[i].port != after[i].port) {
            incidents::add(incidents::Pool, "Pool %d changed by %s: %s:%u (%s)", i + 1, who, after[i].url,
                           after[i].port, after[i].user);
            notify::post(NOTIFY_POOL | NOTIFY_FAULT, "pool %d changed by %s -> %s:%u (user %.48s)", i + 1, who,
                         after[i].url, after[i].port, after[i].user);
        }
    }
    pools::reconfigure();  // reconnects in place, no reboot
    return httpd_resp_sendstr(req, "Pools saved. Reconnecting...");
}

static esp_err_t pools_test_post(httpd_req_t *req)
{
    char *body = recv_body(req, 512);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    if (!j) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
    char host[96] = "";
    copy_str(j, "url", host, sizeof(host));
    int port = get_int(j, "port", 3333, 1, 65535);
    int proto = get_int(j, "proto", 0, 0, 2);
    cJSON_Delete(j);
    int ms = 0;
    bool ok = pools::test_connect(host, (uint16_t) port, (uint8_t) proto, &ms);
    char msg[160];
    snprintf(msg, sizeof(msg), ok ? "Connected to %s:%d in %d ms." : "Could not connect to %s:%d.", host, port, ms);
    return httpd_resp_sendstr(req, msg);
}

static esp_err_t solar_test_post(httpd_req_t *req)
{
    char *body = recv_body(req, 1024);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    if (!j) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
    const Settings &sc = settings::get();
    uint8_t type = (uint8_t) get_int(j, "solartype", sc.solar_type, 0, 7);
    char host[64] = "", url[128] = "", path[64] = "", tok[224] = "";
    copy_str(j, "solarhost", host, sizeof(host));
    copy_str(j, "solarurl", url, sizeof(url));
    copy_str(j, "solarpath", path, sizeof(path));
    copy_str(j, "solartok", tok, sizeof(tok));
    bool inv = get_bool(j, "solarinv", sc.solar_invert);
    cJSON_Delete(j);
    if (!host[0]) snprintf(host, sizeof(host), "%s", sc.solar_host);
    if (!url[0]) snprintf(url, sizeof(url), "%s", sc.solar_url);
    if (!path[0]) snprintf(path, sizeof(path), "%s", sc.solar_path);
    if (!tok[0]) snprintf(tok, sizeof(tok), "%s", sc.solar_token);
    if (!type && url[0] && !valid_base_url(url))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Solar URL needs http:// or https:// and a host.");
    float w = 0;
    char err[64] = "", msg[128];
    if (solar::test(type, host, url, path, tok, inv, &w, err, sizeof(err)))
        snprintf(msg, sizeof(msg), "Read %.0f W.", w);
    else
        snprintf(msg, sizeof(msg), "%s", err);
    return httpd_resp_sendstr(req, msg);
}

// ------------------------------------------------------------------ logs
static esp_err_t logs_get(httpd_req_t *req)
{
    char q[48], v[16];
    uint32_t since = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && httpd_query_key_value(q, "since", v, sizeof(v)) == ESP_OK)
        since = strtoul(v, NULL, 10);
    const size_t max = 12 * 1024;
    char *text = (char *) heap_caps_malloc(max, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!text) text = (char *) malloc(max);
    if (!text) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    uint32_t next = logbuf::read(since, text, max);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char hdr[96];
    int hlen = snprintf(hdr, sizeof(hdr), "{\"next\":%lu,\"ms\":%lu,\"text\":\"",
                        (unsigned long) next, (unsigned long) esp_log_timestamp());
    httpd_resp_send_chunk(req, hdr, hlen);
    char esc[512];
    size_t eo = 0;
    bool send_ok = true;
    auto flush_esc = [&]() {
        if (eo > 0 && send_ok) {
            if (httpd_resp_send_chunk(req, esc, eo) != ESP_OK) send_ok = false;
            eo = 0;
        }
    };
    for (const char *p = text; *p && send_ok; p++) {
        uint8_t c = (uint8_t) *p;
        if (eo + 6 >= sizeof(esc)) flush_esc();
        if (c == '"' || c == '\\') {
            esc[eo++] = '\\';
            esc[eo++] = c;
        } else if (c == '\n') {
            esc[eo++] = '\\';
            esc[eo++] = 'n';
        } else if (c == '\r') {
            esc[eo++] = '\\';
            esc[eo++] = 'r';
        } else if (c == '\t') {
            esc[eo++] = '\\';
            esc[eo++] = 't';
        } else if (c < 0x20) {
            eo += snprintf(esc + eo, sizeof(esc) - eo, "\\u%04x", c);
        } else {
            esc[eo++] = (char) c;
        }
    }
    flush_esc();
    free(text);
    if (!send_ok) return ESP_FAIL;
    httpd_resp_send_chunk(req, "\"}", 2);
    return httpd_resp_send_chunk(req, NULL, 0);
}

// ------------------------------------------------------------------ screen
// Live capture of the real LCD as a 16-bit BMP.
static esp_err_t screen_get(httpd_req_t *req)
{
    lv_img_dsc_t *img = display::snapshot(1500);
    if (!img) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "display busy");
    const int w = img->header.w, h = img->header.h;
    const uint32_t row = w * 2, data = row * h, hdr = 14 + 40 + 12;
    uint8_t head[66] = {'B', 'M'};
    auto put32 = [&](int o, uint32_t v) { memcpy(head + o, &v, 4); };
    auto put16 = [&](int o, uint16_t v) { memcpy(head + o, &v, 2); };
    put32(2, hdr + data);
    put32(10, hdr);
    put32(14, 40);
    put32(18, w);
    put32(22, (uint32_t) -h);  // top-down rows
    put16(26, 1);
    put16(28, 16);
    put32(30, 3);              // BI_BITFIELDS
    put32(34, data);
    put32(54, 0xF800);
    put32(58, 0x07E0);
    put32(62, 0x001F);
    uint8_t *line = (uint8_t *) heap_caps_malloc(row * 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!line) line = (uint8_t *) malloc(row * 8);
    if (!line) {
        display::free_snapshot(img);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    }
    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send_chunk(req, (const char *) head, sizeof(head));
    const uint8_t *px = img->data;
    for (int y = 0; y < h; y += 8) {
        int rows = h - y < 8 ? h - y : 8;
        for (int i = 0; i < (int) row * rows; i += 2) {  // LVGL stores swapped bytes for the SPI/i80 panel
            line[i] = px[y * row + i + 1];
            line[i + 1] = px[y * row + i];
        }
        if (httpd_resp_send_chunk(req, (const char *) line, row * rows) != ESP_OK) break;
    }
    free(line);
    display::free_snapshot(img);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t page_post(httpd_req_t *req)
{
    char *body = recv_body(req, 128);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    cJSON *dir = cJSON_GetObjectItem(j, "dir"), *kind = cJSON_GetObjectItem(j, "kind");
    if (cJSON_IsNumber(dir)) ui::request_page(dir->valueint > 0 ? 1 : -1);
    else if (cJSON_IsString(kind) && kind->valuestring[0]) ui::request_kind(kind->valuestring[0]);
    cJSON_Delete(j);
    vTaskDelay(pdMS_TO_TICKS(600));  // let the display switch before the next screenshot
    char out[32];
    snprintf(out, sizeof(out), "{\"kind\":\"%c\"}", ui::current_kind());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

// ------------------------------------------------------------------ swarm
static esp_err_t swarm_get(httpd_req_t *req)
{
    char *out = swarm::to_json();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, out ? out : "{}");
    free(out);
    return ESP_OK;
}

// {"add":"192.168.1.20"} | {"remove":"192.168.1.20"} | {"scan":true} | {"sync":"pools"|"display"|"all"} | {"ota_release":true} | {"copy":[...]}
// Swarm "copy settings": the chosen groups of this miner's settings, sent to
// every other AxeForge miner as one /api/settings POST. Clocks, voltages, pools,
// Wi-Fi and anything secret stay put: they belong to each miner.
static const struct {
    const char *group;
    const char *keys[12];
} COPY_GROUPS[] = {
    {"quiet", {"quieton", "quietfrom", "quietto", "quietclk", "quietfan", "quietscr", "quietShares"}},
    {"schedule", {"schedon", "sched", "schedeco"}},
    {"fan", {"fantgt", "fanmin", "fmode0", "fmode1", "fman0", "fman1", "fcurve"}},
    {"energy", {"eprice", "currency", "priceon", "pricesrc", "pricezone", "pricemax", "pricepath"}},
    {"tune", {"atune", "tgoal", "pcap"}},
    {"pool", {"poolauto", "poolsmart", "poolrej", "poolslow", "sproxy"}},
    {"notify", {"notify", "rephour"}},
    {"display", {"theme", "autoTheme", "tiles", "bright", "scroff", "scrdim", "rotate", "h24", "fahr", "city", "lang"}},
};

static bool copy_to_swarm(cJSON *groups)
{
    cJSON *all = settings_json();
    cJSON *out = cJSON_CreateObject();
    cJSON *g;
    cJSON_ArrayForEach(g, groups)
    {
        if (!cJSON_IsString(g)) continue;
        for (auto &cg : COPY_GROUPS) {
            if (strcmp(cg.group, g->valuestring)) continue;
            for (const char *k : cg.keys) {
                if (!k) break;
                cJSON *v = cJSON_GetObjectItem(all, k);
                if (v && !cJSON_GetObjectItem(out, k)) cJSON_AddItemToObject(out, k, cJSON_Duplicate(v, true));
            }
        }
    }
    cJSON_Delete(all);
    bool ok = false;
    if (out->child) {
        char *body = cJSON_PrintUnformatted(out);
        ok = body && swarm::request_copy(body);
        free(body);
    }
    cJSON_Delete(out);
    return ok;
}
static esp_err_t swarm_post(httpd_req_t *req)
{
    char *body = recv_body(req, 512);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    if (!j) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
    const char *msg = "Nothing to do.";
    cJSON *v;
    if (cJSON_IsString(v = cJSON_GetObjectItem(j, "add")))
        msg = swarm::add(v->valuestring) ? "Miner added." : "Not added: invalid address, duplicate or list full.";
    else if (cJSON_IsString(v = cJSON_GetObjectItem(j, "remove")))
        msg = swarm::remove(v->valuestring) ? "Miner removed." : "Not in the list.";
    else if (cJSON_IsArray(v = cJSON_GetObjectItem(j, "copy")))
        msg = copy_to_swarm(v) ? "Copying to the other AxeForge miners, answers below in a few seconds."
                               : "Not sent: pick at least one group, or wait for the last action to finish.";
    else if (cJSON_IsString(v = cJSON_GetObjectItem(j, "action")))
        msg = swarm::request_action(v->valuestring) ? "Sent to the other AxeForge miners, the answers show up below."
                                                    : "Not sent: unknown action, or one is still running.";
    else if (cJSON_IsTrue(cJSON_GetObjectItem(j, "scan"))) {
        swarm::request_scan();
        msg = "Scanning the network, this takes about 20 seconds.";
    } else if (cJSON_IsString(v = cJSON_GetObjectItem(j, "sync"))) {
        uint8_t mask = strcmp(v->valuestring, "pools") == 0 ? 1 :
                       strcmp(v->valuestring, "display") == 0 ? 2 :
                       strcmp(v->valuestring, "all") == 0 ? 3 : 0;
        if (mask) {
            swarm::request_sync(mask);
            msg = "Syncing settings to online AxeForge peers...";
        } else {
            msg = "Invalid sync target.";
        }
    } else if (cJSON_IsTrue(cJSON_GetObjectItem(j, "ota_release"))) {
        swarm::request_bulk_update();
        msg = "Triggering GitHub release update on online AxeForge peers...";
    }
    cJSON_Delete(j);
    return httpd_resp_sendstr(req, msg);
}

static esp_err_t swarm_ota_post(httpd_req_t *req)
{
    if (req->content_len < 0x10000 || req->content_len > 0x400000)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "file size looks wrong");
    char *buf = (char *) heap_caps_malloc(req->content_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    size_t got = 0;
    int timeouts = 0;
    while (got < (size_t) req->content_len) {
        int n = httpd_req_recv(req, buf + got, (size_t) req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts <= 3) continue;
            free(buf);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "upload timed out");
        }
        if (n <= 0) {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "upload interrupted");
        }
        timeouts = 0;
        got += (size_t) n;
    }
    if ((uint8_t) buf[0] != 0xE9) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not an ESP32 firmware image");
    }
    if (!swarm::start_bulk_ota(buf, got)) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "swarm OTA already in progress");
    }
    return httpd_resp_sendstr(req, "Swarm OTA started for online AxeForge peers.");
}

// Captive portal: in setup mode every unknown page (the OS connectivity checks
// like /generate_204 or /hotspot-detect.html) is sent to the setup page.
static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t)
{
    if (wifi::in_setup_mode() && strncmp(req->uri, "/api/", 5) != 0) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        return httpd_resp_send(req, NULL, 0);
    }
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
}

// ------------------------------------------------------------------ layout
static esp_err_t layout_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, layout_store::json());
}

static esp_err_t layout_post(httpd_req_t *req)
{
    char *body = recv_body(req, 6144);
    if (!body) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty");
    bool ok = layout_store::set_json(body);
    free(body);
    if (!ok) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid layout");
    return httpd_resp_sendstr(req, "Layout saved and applied.");
}

// ------------------------------------------------------------------ wifi scan
static esp_err_t wifi_scan_get(httpd_req_t *req) { return send_json(req, wifi::scan()); }

// ------------------------------------------------------------------ best shares, 24 h stats
static esp_err_t scoreboard_get(httpd_req_t *req) { return send_json(req, stats::scoreboard_json()); }

static esp_err_t scoreboard_post(httpd_req_t *req)
{
    char *body = recv_body(req, 64);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    bool reset = cJSON_IsTrue(cJSON_GetObjectItem(j, "reset"));
    cJSON_Delete(j);
    if (!reset) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "nothing to do");
    stats::reset();
    return httpd_resp_sendstr(req, "Best shares cleared.");
}

static esp_err_t stats_get(httpd_req_t *req) { return send_json(req, stats::day_json()); }

// ------------------------------------------------------------------ self-test
static esp_err_t selftest_get(httpd_req_t *req) { return send_json(req, selftest::json()); }

static esp_err_t selftest_post(httpd_req_t *req)
{
    return httpd_resp_sendstr(req, selftest::start() ? "Self-test started. It takes about a minute; mining keeps running."
                                                     : "A self-test is already running.");
}

// ------------------------------------------------------------------ notifications
static esp_err_t notify_post(httpd_req_t *req)
{
    return httpd_resp_sendstr(req, notify::test() ? "Test message sent. Check Discord / Telegram."
                                                  : "Set a Discord webhook or a Telegram bot first, then save.");
}

// ------------------------------------------------------------------ two-factor login
#define SESSION_HDR "X-AxeForge-Session"

static void session_of(httpd_req_t *req, char *out, size_t len)
{
    out[0] = 0;
    size_t n = httpd_req_get_hdr_value_len(req, SESSION_HDR);
    if (n && n < len) httpd_req_get_hdr_value_str(req, SESSION_HDR, out, len);
}

// The otpauth:// URI as an SVG QR code, for the authenticator app to scan.
static char *qr_svg(const char *text)
{
    const size_t blen = qrcodegen_BUFFER_LEN_FOR_VERSION(10);
    uint8_t *qr = (uint8_t *) heap_caps_malloc(blen * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!qr) qr = (uint8_t *) malloc(blen * 2);
    if (!qr) return nullptr;
    uint8_t *tmp = qr + blen;
    if (!qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_MEDIUM, 1, 10, qrcodegen_Mask_AUTO, true)) {
        free(qr);
        return nullptr;
    }
    int n = qrcodegen_getSize(qr);
    size_t cap = 256 + (size_t) n * n * 24;
    char *svg = (char *) heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!svg) svg = (char *) malloc(cap);
    if (!svg) {
        free(qr);
        return nullptr;
    }
    size_t o = snprintf(svg, cap,
                        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='-4 -4 %d %d' shape-rendering='crispEdges'>"
                        "<rect x='-4' y='-4' width='%d' height='%d' fill='#fff'/><path fill='#000' d='",
                        n + 8, n + 8, n + 8, n + 8);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++)
            if (qrcodegen_getModule(qr, x, y) && o + 24 < cap) o += snprintf(svg + o, cap - o, "M%d %dh1v1h-1z", x, y);
    snprintf(svg + o, cap - o, "'/></svg>");
    free(qr);
    return svg;
}

static esp_err_t otp_get(httpd_req_t *req)
{
    char tok[40];
    session_of(req, tok, sizeof(tok));
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "enabled", otp::enabled());
    cJSON_AddBoolToObject(r, "session", otp::enabled() && otp::session_ok(tok));
    cJSON_AddBoolToObject(r, "clock", g_state.time_synced);
    return send_json(req, r);
}

// {"action":"setup"|"confirm"|"login"|"logout"|"disable", "code":"123456"}
static esp_err_t otp_post(httpd_req_t *req)
{
    char *body = recv_body(req, 128);
    cJSON *j = body ? json_parse(body) : nullptr;
    free(body);
    cJSON *a = cJSON_GetObjectItem(j, "action"), *c = cJSON_GetObjectItem(j, "code");
    char action[12] = "", code[8] = "";
    if (cJSON_IsString(a)) snprintf(action, sizeof(action), "%s", a->valuestring);
    if (cJSON_IsString(c)) snprintf(code, sizeof(code), "%s", c->valuestring);
    cJSON_Delete(j);
    char tok[40];
    session_of(req, tok, sizeof(tok));
    cJSON *r = cJSON_CreateObject();
    const char *err = nullptr;
    char token[40] = "";
    if (!strcmp(action, "setup")) {
        if (otp::enabled()) {
            err = "Two-factor login is already on.";
        } else {
            char secret[40], uri[160];
            otp::begin_setup(secret, sizeof(secret), uri, sizeof(uri));
            cJSON_AddStringToObject(r, "secret", secret);
            cJSON_AddStringToObject(r, "uri", uri);
            char *svg = qr_svg(uri);
            cJSON_AddStringToObject(r, "svg", svg ? svg : "");
            free(svg);
        }
    } else if (!strcmp(action, "confirm")) {
        err = otp::confirm(code, token, sizeof(token));
    } else if (!strcmp(action, "login")) {
        err = otp::login(code, token, sizeof(token));
    } else if (!strcmp(action, "logout")) {
        otp::logout(tok);
    } else if (!strcmp(action, "disable")) {
        // a valid session and a fresh code: a stolen session alone can't switch it off
        if (!otp::session_ok(tok)) err = "Log in first.";
        else err = otp::disable(code);
    } else {
        err = "Unknown action.";
    }
    if (err) {
        cJSON_Delete(r);
        httpd_resp_set_status(req, "400 Bad Request");
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "error", err);
        return send_json(req, e);
    }
    if (token[0]) cJSON_AddStringToObject(r, "token", token);
    cJSON_AddBoolToObject(r, "enabled", otp::enabled());
    return send_json(req, r);
}

// ------------------------------------------------------------------ guard
// The API has no login, so it must at least be unusable from other web sites.
// - Host has to name this device (an IP or a LAN name), which defeats DNS
//   rebinding, where a foreign name is pointed at the miner's address.
// - Anything that changes state needs the X-AxeForge header. A cross-site
//   page can only send that after a CORS preflight, which is never granted.
//   Origin and Sec-Fetch-Site, when the browser sends them, must be ours too.

// 1 present, 0 absent, -1 too long to be legitimate
static int get_hdr(httpd_req_t *req, const char *name, char *out, size_t len)
{
    size_t n = httpd_req_get_hdr_value_len(req, name);
    if (n == 0) return 0;
    if (n >= len) return -1;
    return httpd_req_get_hdr_value_str(req, name, out, len) == ESP_OK ? 1 : -1;
}

static bool ends_with(const char *s, size_t n, const char *suffix)
{
    size_t k = strlen(suffix);
    return n > k && strncasecmp(s + n - k, suffix, k) == 0;
}

static bool host_is_local(const char *host)
{
    if (host[0] == '[') return strchr(host, ']') != nullptr;  // IPv6 literal
    const char *colon = strchr(host, ':');
    size_t n = colon ? (size_t) (colon - host) : strlen(host);
    if (n == 0) return false;
    bool dotted_ip = true, has_dot = false;
    for (size_t i = 0; i < n; i++) {
        char c = host[i];
        if (c == '.') has_dot = true;
        else if (c < '0' || c > '9') dotted_ip = false;
    }
    if (dotted_ip || !has_dot) return true;  // IPv4 literal or a bare LAN name
    static const char *const local_suffixes[] = {".local", ".lan", ".home", ".home.arpa", ".internal",
                                                 ".localdomain", ".fritz.box"};
    for (const char *suf : local_suffixes)
        if (ends_with(host, n, suf)) return true;
    return false;
}

// True when the request reached the miner through its own setup network (the
// soft-AP at 192.168.4.1) rather than the LAN.
static bool via_setup_ap(httpd_req_t *req)
{
    struct sockaddr_storage a;
    socklen_t al = sizeof(a);
    if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *) &a, &al) != 0) return false;
    const uint8_t *b;
    if (a.ss_family == AF_INET) {
        b = (const uint8_t *) &((struct sockaddr_in *) &a)->sin_addr;
#if CONFIG_LWIP_IPV6
    } else if (a.ss_family == AF_INET6) {
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        b = ((struct sockaddr_in6 *) &a)->sin6_addr.s6_addr;
        if (memcmp(b, mapped, 12) != 0) return false;
        b += 12;
#endif
    } else {
        return false;
    }
    return b[0] == 192 && b[1] == 168 && b[2] == 4 && b[3] == 1;
}

// On the setup network only what the Wi-Fi form needs: no pool credentials,
// logs or firmware upload for whoever is in radio range.
static bool setup_ap_allows(httpd_req_t *req)
{
    size_t n = strcspn(req->uri, "?");
    auto is = [&](const char *p) { return strlen(p) == n && strncmp(req->uri, p, n) == 0; };
    if (req->method == HTTP_GET) return is("/api/status") || is("/api/settings") || is("/api/wifi/scan");
    return req->method == HTTP_POST && is("/api/settings");  // settings_post keeps only the Wi-Fi keys
}

// Origin is "scheme://host[:port]" and must name the host the request went to.
static bool origin_matches(const char *origin, const char *host)
{
    const char *p = strstr(origin, "://");
    return p && strcasecmp(p + 3, host) == 0;
}

static esp_err_t deny(httpd_req_t *req, const char *why)
{
    char ip[48];
    peer_ip(req, ip, sizeof(ip));
    ESP_LOGW(TAG, "blocked %s %s from %s: %s", http_method_str((enum http_method) req->method), req->uri, ip, why);
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Forbidden");
}

static bool bearer_ok(httpd_req_t *req)
{
    const char *tok = settings::get().api_token;
    size_t tlen = strlen(tok);
    if (!tlen) return false;
    char hdr[96];
    if (get_hdr(req, "Authorization", hdr, sizeof(hdr)) != 1) return false;
    if (strncmp(hdr, "Bearer ", 7) != 0) return false;
    const char *got = hdr + 7;
    if (strlen(got) != tlen) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < tlen; i++) diff |= (uint8_t) got[i] ^ (uint8_t) tok[i];
    return diff == 0;
}

typedef esp_err_t (*handler_fn)(httpd_req_t *);

static esp_err_t api_guard(httpd_req_t *req)
{
    char host[96], v[128];
    if (get_hdr(req, "Host", host, sizeof(host)) != 1 || !host_is_local(host)) return deny(req, "foreign Host");
    if (via_setup_ap(req) && !setup_ap_allows(req)) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "Not available on the setup network: connect the miner to your Wi-Fi first.");
    }
    size_t ulen = strcspn(req->uri, "?");
    auto uri_eq = [&](const char *p) { return strlen(p) == ulen && strncmp(req->uri, p, ulen) == 0; };
    bool ro_bearer = req->method == HTTP_GET && bearer_ok(req) &&
                     (uri_eq("/api/metrics") || uri_eq("/api/status") ||
                      uri_eq("/api/swarm") || uri_eq("/api/stats") ||
                      uri_eq("/api/history") || strncmp(req->uri, "/api/logs", 9) == 0);
    if (otp::enabled() && !ro_bearer && !via_setup_ap(req) && !uri_eq("/api/otp") &&
        (req->method != HTTP_GET ||
         uri_eq("/api/pools") ||
         uri_eq("/api/poolstats") ||
         uri_eq("/api/wifi/scan") ||
         uri_eq("/api/settings") ||
         uri_eq("/api/events") ||
         uri_eq("/api/support") ||
         strncmp(req->uri, "/api/logs", 9) == 0)) {
        char tok[40] = "";
        session_of(req, tok, sizeof(tok));
        // EventSource cannot set custom headers: allow ?session=<tok> on /api/events
        if (!tok[0] && uri_eq("/api/events")) {
            char q[96];
            if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK)
                httpd_query_key_value(q, "session", tok, sizeof(tok));
        }
        if (!otp::session_ok(tok)) {
            httpd_resp_set_status(req, "401 Unauthorized");
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"login\":true,\"error\":\"Log in with your authenticator code.\"}");
        }
    }
    if (req->method != HTTP_GET) {
        if (get_hdr(req, "X-AxeForge", v, sizeof(v)) != 1) return deny(req, "missing X-AxeForge header");
        int o = get_hdr(req, "Origin", v, sizeof(v));
        if (o < 0 || (o == 1 && !origin_matches(v, host))) return deny(req, "cross-site Origin");
        int f = get_hdr(req, "Sec-Fetch-Site", v, sizeof(v));
        if (f < 0 || (f == 1 && strcmp(v, "same-origin") != 0 && strcmp(v, "none") != 0))
            return deny(req, "cross-site request");
        // every change to the miner leaves a trace of who made it
        char ip[48];
        peer_ip(req, ip, sizeof(ip));
        ESP_LOGI(TAG, "%s %s from %s", http_method_str((enum http_method) req->method), req->uri, ip);
    }
    return ((handler_fn) req->user_ctx)(req);
}

namespace web {

void restart(const char *why) { reboot_because(why); }

const char *previous_restart()
{
    static char prev[sizeof(s_restart_note.why)];
    static bool read = false;
    if (!read) {
        read = true;
        if (s_restart_note.magic == RESTART_NOTE_MAGIC) {
            memcpy(prev, s_restart_note.why, sizeof(prev));
            prev[sizeof(prev) - 1] = 0;
        }
        s_restart_note.magic = 0;  // one restart, one note
    }
    return prev;
}

struct SseClient {
    httpd_req_t *req = nullptr;
    uint32_t log_since = 0;
};
static SseClient s_sse[2];
static SemaphoreHandle_t s_sse_lock;
static bool s_sse_started = false;
static TaskHandle_t s_sse_task = nullptr;

static void sse_task(void *)
{
    char *raw_log = (char *) heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *frame = (char *) heap_caps_malloc(3072, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw_log || !frame) {
        free(raw_log);
        free(frame);
        xSemaphoreTake(s_sse_lock, portMAX_DELAY);
        for (int i = 0; i < 2; i++) {
            if (s_sse[i].req) {
                httpd_req_async_handler_complete(s_sse[i].req);
                s_sse[i].req = nullptr;
            }
        }
        xSemaphoreGive(s_sse_lock);
        s_sse_task = nullptr;
        s_sse_started = false;
        vTaskDeleteWithCaps(NULL);
        return;
    }
    while (true) {
        SseClient snap[2];
        xSemaphoreTake(s_sse_lock, portMAX_DELAY);
        snap[0] = s_sse[0];
        snap[1] = s_sse[1];
        xSemaphoreGive(s_sse_lock);
        if (!snap[0].req && !snap[1].req) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        const MinerState &s = g_state;
        char status_frame[256];
        int slen = snprintf(status_frame, sizeof(status_frame),
                            "event: status\ndata: {\"uptime\":%lu,\"hashrate\":%.2f,\"chipTemp\":%.1f,"
                            "\"vrTemp\":%.1f,\"pin\":%.2f,\"fanPct\":%u,\"accepted\":%lu,\"rejected\":%lu}\n\n",
                            (unsigned long) s.uptime_s,
                            isnan(s.hashrate_ghs) ? 0.0f : s.hashrate_ghs,
                            isnan(s.chip_temp_max) ? 0.0f : s.chip_temp_max,
                            isnan(s.vr_temp) ? 0.0f : s.vr_temp,
                            isnan(s.pin) ? 0.0f : s.pin, s.fan_pct,
                            (unsigned long) s.shares_accepted, (unsigned long) s.shares_rejected);
        if (slen >= (int) sizeof(status_frame)) slen = (int) sizeof(status_frame) - 1;
        for (int i = 0; i < 2; i++) {
            httpd_req_t *r = snap[i].req;
            if (!r) continue;
            bool dead = slen <= 0 || httpd_resp_send_chunk(r, status_frame, slen) != ESP_OK;
            uint32_t next_since = snap[i].log_since;
            if (!dead) {
                uint32_t next = logbuf::read(snap[i].log_since, raw_log, 1500);
                if (next != snap[i].log_since && raw_log[0]) {
                    int flen = snprintf(frame, 3072, "event: log\ndata: {\"next\":%lu,\"text\":\"", (unsigned long) next);
                    flen += (int) json_escape(raw_log, frame + flen, 3072 - flen - 8);
                    int tail = snprintf(frame + flen, 3072 - flen, "\"}\n\n");
                    flen = (flen + tail < 3072) ? flen + tail : 3071;
                    if (httpd_resp_send_chunk(r, frame, flen) != ESP_OK) dead = true;
                    else next_since = next;
                }
            }
            xSemaphoreTake(s_sse_lock, portMAX_DELAY);
            if (s_sse[i].req == r) {
                if (dead) {
                    httpd_req_async_handler_complete(r);
                    s_sse[i].req = nullptr;
                } else {
                    s_sse[i].log_since = next_since;
                }
            }
            xSemaphoreGive(s_sse_lock);
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
}

static esp_err_t events_get(httpd_req_t *req)
{
    if (!s_sse_lock) s_sse_lock = xSemaphoreCreateMutex();
    if (!s_sse_started) {
        s_sse_started = true;
        if (xTaskCreateWithCaps(sse_task, "sse", 4096, NULL, 2, &s_sse_task, MALLOC_CAP_SPIRAM) != pdPASS) {
            s_sse_started = false;
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "sse task failed");
        }
    }
    httpd_req_t *async = nullptr;
    if (httpd_req_async_handler_begin(req, &async) != ESP_OK)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "sse init failed");
    httpd_resp_set_type(async, "text/event-stream");
    httpd_resp_set_hdr(async, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(async, "Connection", "keep-alive");
    xSemaphoreTake(s_sse_lock, portMAX_DELAY);
    int slot = -1;
    for (int i = 0; i < 2; i++) if (!s_sse[i].req) { slot = i; break; }
    if (slot < 0) {
        xSemaphoreGive(s_sse_lock);
        httpd_resp_send_err(async, HTTPD_500_INTERNAL_SERVER_ERROR, "too many sse clients");
        httpd_req_async_handler_complete(async);
        return ESP_OK;
    }
    char dummy[2];
    s_sse[slot].log_since = logbuf::read(0, dummy, sizeof(dummy));
    if (httpd_resp_send_chunk(async, ": ok\n\n", 6) != ESP_OK) {
        xSemaphoreGive(s_sse_lock);
        httpd_req_async_handler_complete(async);
        return ESP_OK;
    }
    s_sse[slot].req = async;
    xSemaphoreGive(s_sse_lock);
    if (s_sse_task) xTaskNotifyGive(s_sse_task);
    return ESP_OK;
}

void start()
{
    ESP_LOGI(TAG, "firmware board tag %s", af_board_tag);
    httpd_handle_t h = NULL;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.core_id = 0;  // keep web/JSON/HTTP on Core 0, away from Core 1 mining
    cfg.max_uri_handlers = 64;
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 10;
    cfg.max_open_sockets = 8;
    cfg.lru_purge_enable = true;  // a browser holding idle keep-alives must not lock others out
    if (httpd_start(&h, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "http server failed to start");
        return;
    }
    const httpd_uri_t uris[] = {
        {"/", HTTP_GET, index_get, NULL},
        {"/api/status", HTTP_GET, status_get, NULL},
        {"/api/events", HTTP_GET, events_get, NULL},
        {"/api/metrics", HTTP_GET, metrics_get, NULL},
        {"/favicon.ico", HTTP_GET, favicon_get, NULL},
        {"/api/history", HTTP_GET, history_get, NULL},
        {"/api/settings", HTTP_GET, settings_get, NULL},
        {"/api/settings", HTTP_POST, settings_post, NULL},
        {"/api/retune", HTTP_POST, retune_post, NULL},
        {"/api/tuner/profile", HTTP_GET, tuner_profile_get, NULL},
        {"/api/tuner/sweep", HTTP_POST, tuner_sweep_post, NULL},
        {"/api/restart", HTTP_POST, restart_post, NULL},
        {"/api/identify", HTTP_POST, identify_post, NULL},
        {"/api/ota", HTTP_POST, ota_post, NULL},
        {"/api/ota/keep", HTTP_POST, ota_keep_post, NULL},
        {"/api/update", HTTP_POST, update_post, NULL},
        {"/api/dust", HTTP_POST, dust_post, NULL},
        {"/api/energy", HTTP_POST, energy_post, NULL},
        {"/api/pools", HTTP_GET, pools_get, NULL},
        {"/api/pools", HTTP_POST, pools_post, NULL},
        {"/api/pools/test", HTTP_POST, pools_test_post, NULL},
        {"/api/solar/test", HTTP_POST, solar_test_post, NULL},
        {"/api/logs", HTTP_GET, logs_get, NULL},
        {"/api/screen.bmp", HTTP_GET, screen_get, NULL},
        {"/api/page", HTTP_POST, page_post, NULL},
        {"/api/layout", HTTP_GET, layout_get, NULL},
        {"/api/layout", HTTP_POST, layout_post, NULL},
        {"/api/swarm", HTTP_GET, swarm_get, NULL},
        {"/api/swarm", HTTP_POST, swarm_post, NULL},
        {"/api/swarm/ota", HTTP_POST, swarm_ota_post, NULL},
        {"/api/wifi/scan", HTTP_GET, wifi_scan_get, NULL},
        {"/api/scoreboard", HTTP_GET, scoreboard_get, NULL},
        {"/api/scoreboard", HTTP_POST, scoreboard_post, NULL},
        {"/api/stats", HTTP_GET, stats_get, NULL},
        {"/api/selftest", HTTP_GET, selftest_get, NULL},
        {"/api/selftest", HTTP_POST, selftest_post, NULL},
        {"/api/notify", HTTP_POST, notify_post, NULL},
        {"/api/otp", HTTP_GET, otp_get, NULL},
        {"/api/otp", HTTP_POST, otp_post, NULL},
        {"/api/incidents", HTTP_GET, incidents_get, NULL},
        {"/api/incidents/clear", HTTP_POST, incidents_clear_post, NULL},
        {"/api/health", HTTP_GET, health_get, NULL},
        {"/api/health/reset", HTTP_POST, health_reset_post, NULL},
        {"/api/psu", HTTP_GET, psu_get, NULL},
        {"/api/support", HTTP_GET, support_get, NULL},
        {"/api/vfloor/clear", HTTP_POST, vfloor_clear_post, NULL},
        {"/api/boost", HTTP_POST, boost_post, NULL},
        {"/api/poolstats", HTTP_GET, poolstats_get, NULL},
        {"/api/bests", HTTP_GET, bests_get, NULL},
        {"/api/proofs", HTTP_GET, proofs_get, NULL},
    };
    for (auto u : uris) {
        if (strncmp(u.uri, "/api/", 5) == 0) {
            u.user_ctx = (void *) u.handler;
            u.handler = api_guard;
        }
        esp_err_t r = httpd_register_uri_handler(h, &u);
        if (r != ESP_OK) ESP_LOGE(TAG, "failed to register %s: %s", u.uri, esp_err_to_name(r));
    }
    httpd_register_err_handler(h, HTTPD_404_NOT_FOUND, not_found);
}

} // namespace web
