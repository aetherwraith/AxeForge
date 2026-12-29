// AxeForge - firmware for the NerdQaxe++ (4x BM1370, 3.5" LCD) and the Bitaxe
// Supra Hex (6x BM1368, 128x32 OLED). The board is chosen at build time.

#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "core/board.h"
#include "core/crashlog.h"
#include "core/incidents.h"
#include "core/health.h"
#include "core/board_config.h"
#include "core/logbuf.h"
#include "core/monitor.h"
#include "core/dust.h"
#include "core/energy.h"
#include "core/events.h"
#include "core/ota_guard.h"
#include "core/settings.h"
#include "core/state.h"
#include "core/tuner.h"
#include "hw/bap.h"
#include "hw/purifier.h"
#include "asic/bm13xx.h"
#include "mining/miner.h"
#include "mining/proofs.h"
#include "mining/stats.h"
#include "net/eth.h"
#include "net/fwupdate.h"
#include "net/netpoller.h"
#include "net/notify.h"
#include "net/otp.h"
#include "net/price.h"
#include "net/solar.h"
#include "net/plug.h"
#include "core/voltfloor.h"
#include "net/mqtt.h"
#include "mining/miner.h"
#include "net/captive.h"
#include "net/mempool.h"
#include "net/swarm.h"
#include "net/netping.h"
#include "net/weather.h"
#include "net/web.h"
#include "net/wifi.h"
#include "stratum/pools.h"
#include "stratum/proxy.h"
#include "ui/display.h"
#include "ui/layout_store.h"

static const char *TAG = "main";

MinerState g_state;

#if AF_HEX_FAMILY || AF_BITAXE_FAMILY
// Stock Bitaxe bootloaders have no app rollback. Installed through AxeOS's own
// update page, AxeOS stays in the factory slot: if AxeForge crashes on boot three
// times running, hand the board back to it instead of looping until someone finds
// a USB cable. After a full install the factory slot is AxeForge itself, and
// there is nothing to fall back to.
#define BOOT_FAIL_LIMIT 4
#define BOOT_HEALTHY_S 120

static void fall_back_to_stock(const char *why)
{
    const esp_partition_t *factory =
        esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    esp_app_desc_t desc;
    if (!factory || factory == esp_ota_get_running_partition() ||
        (esp_ota_get_partition_description(factory, &desc) == ESP_OK &&
         strcmp(desc.project_name, esp_app_get_description()->project_name) == 0)) {
        ESP_LOGE(TAG, "%s, and no stock firmware to fall back to", why);
        return;
    }
    ESP_LOGE(TAG, "%s - booting the stock firmware in '%s'", why, factory->label);
    if (esp_ota_set_boot_partition(factory) == ESP_OK) esp_restart();
}

static void set_boot_fails(uint8_t n)
{
    nvs_handle_t h;
    if (nvs_open("af_boot", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "bootfail", n);
    nvs_commit(h);
    nvs_close(h);
}

static void boot_guard(esp_reset_reason_t rr)
{
    bool crash = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT ||
                 rr == ESP_RST_BROWNOUT;
    uint8_t fails = 0;
    nvs_handle_t h;
    // own namespace: settings::load() treats an empty "axeforge" namespace as a first boot
    if (nvs_open("af_boot", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "bootfail", &fails);
        nvs_close(h);
    }
    fails = crash ? fails + 1 : 0;
    if (fails >= BOOT_FAIL_LIMIT) {
        set_boot_fails(0);
        fall_back_to_stock("crashed during startup 4 times in a row");
    }
    set_boot_fails(fails);
    if (fails) ESP_LOGW(TAG, "crash restart %u of %d before falling back to stock", fails, BOOT_FAIL_LIMIT);

    static esp_timer_handle_t s_boot_timer = nullptr;
    esp_timer_create_args_t ta = {};
    ta.callback = [](void *) {
        set_boot_fails(0);
        if (s_boot_timer) {
            esp_timer_delete(s_boot_timer);
            s_boot_timer = nullptr;
        }
    };
    ta.name = "bootok";
    if (esp_timer_create(&ta, &s_boot_timer) == ESP_OK) esp_timer_start_once(s_boot_timer, BOOT_HEALTHY_S * 1000000LL);
}
#endif

static void *json_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

extern "C" void app_main(void)
{
    // JSON trees go to PSRAM. One /api/status answer is about 600 small nodes; in
    // internal RAM they took what little was free for a moment on every poll, and
    // an Ethernet send in that moment found none for its DMA buffer (BS-1).
    static cJSON_Hooks hooks = {json_alloc, heap_caps_free};
    cJSON_InitHooks(&hooks);
    logbuf::init();  // first, so the web console shows the whole boot
    // the SV2 Noise code dumps handshake key material at INFO; never let that reach the web console
    esp_log_level_set("sv2_noise", ESP_LOG_WARN);

    static const char *reasons[] = {"unknown", "power-on", "external", "software", "panic", "int-wdt", "task-wdt",
                                    "wdt", "deep-sleep", "brownout", "sdio", "usb", "jtag", "efuse", "pwr-glitch", "cpu-lockup"};
    esp_reset_reason_t rr = esp_reset_reason();
    snprintf(g_state.reset_reason, sizeof(g_state.reset_reason), "%s", rr < 16 ? reasons[rr] : "other");
    ESP_LOGW(TAG, "reset reason: %s", g_state.reset_reason);
    // RTC memory is only kept over a software restart; anything else leaves junk
    if (rr == ESP_RST_SW && web::previous_restart()[0]) ESP_LOGW(TAG, "previous restart: %s", web::previous_restart());
    else if (rr != ESP_RST_SW) web::previous_restart();  // read once so stale RTC contents are cleared
    if (monitor::last_emergency()[0])
        ESP_LOGW(TAG, "last emergency (%lu since power-on): %s", (unsigned long) monitor::emergency_count(), monitor::last_emergency());
    esp_err_t err = nvs_flash_init();
#if AF_HEX_FAMILY || AF_BITAXE_FAMILY
    // This NVS also holds AxeOS's settings and the board identity: never erase it.
    if (err != ESP_OK) fall_back_to_stock("settings storage unreadable");
#elif AF_KEEP_STOCK_NVS
    // shares NVS with the stock firmware's settings: never erase it
    if (err != ESP_OK) ESP_LOGE(TAG, "NVS init failed (%s), running on defaults", esp_err_to_name(err));
#else
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
#endif
    settings::load();
    {
        nvs_handle_t h;
        if (nvs_open("axeforge", NVS_READWRITE, &h) == ESP_OK) {
            size_t len = sizeof(g_state.reset_counts);
            bool changed = false;
            if (nvs_get_blob(h, "rstcnt", &g_state.reset_counts, &len) != ESP_OK || len != sizeof(g_state.reset_counts)) {
                g_state.reset_counts = {};
                changed = true;
            }
            if (rr == ESP_RST_POWERON) { g_state.reset_counts.poweron++; changed = true; }
            else if (rr == ESP_RST_BROWNOUT) { g_state.reset_counts.brownout++; changed = true; }
            else if (rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT) { g_state.reset_counts.wdt++; changed = true; }
            else if (rr == ESP_RST_PANIC) { g_state.reset_counts.panic++; changed = true; }
            if (changed) {
                nvs_set_blob(h, "rstcnt", &g_state.reset_counts, sizeof(g_state.reset_counts));
                nvs_commit(h);
            }
            nvs_close(h);
        }
    }
    crashlog::boot(rr);  // before the History names this boot
    incidents::load(g_state.reset_reason, rr == ESP_RST_SW ? web::previous_restart() : "");
    Settings &cfg = settings::get();
    ota_guard::boot(rr);  // before the stock fallback: a bad update goes back to the last AxeForge
#if AF_HEX_FAMILY || AF_BITAXE_FAMILY
    boot_guard(rr);       // after ota_guard and crashlog so OTA rollback and safe mode run first
#endif
    stats::load();
    proofs::load();
    dust::load();
    health::load();
    voltfloor::load();
    energy::load();
    otp::load();
    asic::set_vr_freq(cfg.vr_hz, false);  // used by the chip init below
    if (cfg.autotune && cfg.tuned_freq) asic::set_chip_offsets(cfg.chip_off, false);  // the tuner's per-chip clocks
    layout_store::load();

#if AF_HAS_LCD
    display::start();
#endif

    board::Error e = board::init_hardware();
#if !AF_HAS_LCD
    display::start();  // the OLED shares the I2C bus that init_hardware() brings up
#endif
    purifier::start();  // Bitair: the panel's mode decides whether the chips may start
    bool held_off = e == board::Error::None && purifier::want_off();
    if (held_off) monitor::start_paused();
    monitor::start();  // telemetry + fans + emergency cut-off, before any power-up
    wifi::start();
    const bool safe = crashlog::safe_mode();
    if (safe) incidents::add(incidents::Fault, "Safe mode: it kept crashing at start-up");
    if (!safe || !cfg.wifi_ssid[0]) eth::start();  // Ethernet stays when it is the only way in
    // captive DNS starts lazily inside wifi.cpp only when SetupAP turns on
    notify::start();
    bap::start();
    swarm::start();
    netping::start();
    web::start();
    weather::start_sntp();  // always sync time (even in safe mode) for 2FA/OTP, HTTPS updates and V1-TLS
    if (!safe) {
        weather::start();
        mempool::start();
        price::start();
        solar::start();
        plug::start();
        mqtt::start();
        proxy::start();
    }
    fwupdate::start();
    netpoller::start();
    events::on_settings(events::DOM_ETH, [](uint32_t) { wifi::eth_changed(); });
    events::on_settings(events::DOM_POOLS, [](uint32_t) { pools::reconfigure(); });
    events::on_settings(events::DOM_TUNING, [](uint32_t) { if (settings::get().autotune) tuner::restart(); });

    if (e != board::Error::None) {
        g_state.status = SysStatus::Fault;
        snprintf(g_state.fault, sizeof(g_state.fault), "%s", board::error_text(e));
        ESP_LOGE(TAG, "hardware init failed: %s", g_state.fault);
        incidents::add(incidents::Fault, "Start-up failed: %s", g_state.fault);
        // No power-up now, but the pool, miner and tuner tasks still start: when
        // the monitor's retry brings the chips up later they must find work (a
        // BS-1 came up 30 s after boot and then mined nothing, no pool connected).
        pools::start();
        miner::start();
        tuner::start();
        return;  // web UI and display stay up so the user can see why
    }

    uint16_t freq = cfg.freq_mhz, mv = cfg.core_mv;
    if (cfg.autotune && cfg.tuned_freq) {
        freq = cfg.tuned_freq;
        mv = cfg.tuned_mv;
    }
    if (held_off) {
        ESP_LOGW(TAG, "purifier %s: chips stay off until it's switched on", purifier::mode_name());
        g_state.status = SysStatus::Paused;
    } else {
        ESP_LOGI(TAG, "powering ASICs at %u MHz / %u mV", freq, mv);
        e = board::power_up(freq, mv);
    }
    if (e != board::Error::None) {
        // the monitor retries a few times; mining tasks idle until power is up
        g_state.status = SysStatus::Fault;
        snprintf(g_state.fault, sizeof(g_state.fault), "%s", board::error_text(e));
        ESP_LOGE(TAG, "power up failed: %s", g_state.fault);
    }

    pools::start();
    miner::start();
    tuner::start();
    ESP_LOGI(TAG, "boot done: internal RAM free %u, largest DMA block %u, PSRAM free %u",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
