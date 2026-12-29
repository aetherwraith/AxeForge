#include "monitor.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "asic/bm13xx.h"
#include "core/board.h"
#include "core/board_config.h"
#include "core/dust.h"
#include "core/energy.h"
#include "core/fancurve.h"
#include "core/gates.h"
#include "core/crashlog.h"
#include "core/incidents.h"
#include "core/ota_guard.h"
#include "core/psu.h"
#include "core/quiet.h"
#include "core/health.h"
#include "core/report.h"
#include "core/sched.h"
#include "core/throttle.h"
#include "core/voltfloor.h"
#include "core/settings.h"
#include "core/tuner.h"
#include "core/state.h"
#include "hw/purifier.h"
#include "hw/sensors.h"
#include "mining/miner.h"
#include "mining/proofs.h"
#include "net/notify.h"
#include "net/price.h"
#include "net/solar.h"
#include "net/swarm.h"
#include "net/plug.h"
#include "net/wifi.h"

static const char *TAG = "monitor";

#define VR_FAN_TARGET_C AF_VR_FAN_TARGET_C  // per board, 65 C unless board_config.h says otherwise
#define COOLDOWN_HYST_C 20.0f
#define RECOVERY_FREQ_DROP 50
#define MAX_FAULT_RETRIES 3
#define SLOW_RETRY_S 600  // supply and silent-chip faults, once the quick retries are used
#define MAX_OVERHEAT_RETRIES 3
#define MAX_RESUME_TRIES 5   // power-ups after a price pause before it counts as a fault
#define RESUME_WAIT_S 60
#define RECOVERY_WAIT_S 30  // between recovery attempts, so a failing power-up is not hammered
#define SENSOR_LOSS_S 3  // consecutive failed temperature reads before cutting power
// Over-temperature and over-power cut-offs need this many consecutive readings:
// a single corrupted sensor read must not shut the miner down.
#define CRIT_CONFIRM_S 2
// Powered, past start-up, and the core reads under half its set voltage this long:
// the regulator dropped out (a tripped domain, say) while everything else looks fine.
#define VOUT_SETTLE_S 10
#define VOUT_LOST_S 5
// A fan driven at least this hard but turning slower than this, for this long, has
// stalled. Only fans seen spinning since boot count: a fan that is not fitted reads
// 0 rpm too, and must not keep a one-fan miner from running.
#define FAN_STALL_MIN_DUTY 30.0f
#define FAN_STALL_RPM 300
#define FAN_STALL_S 10
// Fans need more to start than to run: some stop at the 30% floor from a cold
// start. Both get a burst at 100% after every power-up, a fan that reads stopped
// gets one before it counts as stalled, and a fan that came back from a kick runs
// a step higher for the rest of the session.
#define FAN_START_KICK_S 5
#define FAN_KICK_S 4
#define FAN_FLOOR_STEP 10
#define FAN_FLOOR_MAX 60
// Within this many degrees of the tuner's ceiling the fans go to 100%, whatever the
// fan target says: the tuner must never back off for heat while cooling is left.
#define FAN_BOOST_MARGIN_C 3.0f

// Small PI controller; output is fan duty in percent.
struct FanPI {
    float integral = 0;
    float update(float temp, float target, float min_pct)
    {
        if (temp <= 0) return 100;  // sensor lost: fail safe
        float err = temp - target;
        integral += err * 0.5f;
        if (integral < -40) integral = -40;
        if (integral > 100) integral = 100;
        float out = 50 + err * 6.0f + integral;
        if (out < min_pct) out = min_pct;
        if (out > 100) out = 100;
        return out;
    }
};

// The last emergency, with the readings that caused it. Kept in RTC memory, so it
// survives software restarts and crashes (not a power cut) and the next boot can
// still say what happened.
#define EMERGENCY_NOTE_MAGIC 0x454d4752
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    uint32_t count;
    char text[220];
} s_note;

static void emergency(SysStatus status, const char *why);
// the clock and voltage running when the last power cut came: a retry never starts above it
static uint16_t s_cut_freq = 0, s_cut_mv = 0;
// the last cut was for chips that went silent, not for heat, power, a fan or a sensor
static bool s_chip_fault = false;

// The watchdog's answer to a silent chain (the "flatline", see miner.cpp): power
// the chips down and up again at the same clock and voltage, as a restart does,
// without counting it as a fault or stepping the clock down. Three in an hour
// means something else is wrong: then it is a fault like any other.
#define CHAIN_RESTARTS_PER_HOUR 3
static bool restart_chain()
{
    static uint32_t when[CHAIN_RESTARTS_PER_HOUR] = {};
    static int next = 0;
    const uint32_t now = g_state.uptime_s;
    int recent = 0;
    for (uint32_t t : when)
        if (t && now - t < 3600) recent++;
    if (recent >= CHAIN_RESTARTS_PER_HOUR) {
        emergency(SysStatus::Fault, "Chips keep going silent (3 restarts in an hour)");
        s_chip_fault = true;
        return false;
    }
    when[next] = now ? now : 1;
    next = (next + 1) % CHAIN_RESTARTS_PER_HOUR;
    const uint16_t f = board::freq_mhz(), mv = board::core_mv();
    ESP_LOGW(TAG, "watchdog: restarting the chain at %u MHz / %u mV (%s)", f, mv, g_state.wd_last);
    miner::pause(true);
    board::shutdown();
    vTaskDelay(pdMS_TO_TICKS(2000));
    board::Error e = board::power_up(f, mv);
    if (e != board::Error::None) {
        emergency(SysStatus::Fault, board::error_text(e));
        s_chip_fault = e == board::Error::NoChips || e == board::Error::ChipMissing;
        return false;
    }
    g_state.wd_chain++;
    incidents::add(incidents::Watchdog, "Chips restarted: %s", g_state.wd_last);
    miner::pause(false);
    notify::post(NOTIFY_FAULT, "watchdog restarted the chips: %s", g_state.wd_last);
    return true;
}

static void emergency(SysStatus status, const char *why)
{
    // whatever else was pending belongs to the power-up being cut now
    g_state.chip_stall = 0;
    g_state.no_hash = false;
    s_chip_fault = false;
    ESP_LOGE(TAG, "EMERGENCY: %s", why);
    if (s_note.magic != EMERGENCY_NOTE_MAGIC) s_note.count = 0;
    s_note.count++;
    snprintf(s_note.text, sizeof(s_note.text),
             "%s | chip %.1fC, VR %.1fC, %.1f W, %.2f V in, %.2f V / %.1f A out, %u MHz @ %u mV, up %lus",
             why, g_state.chip_temp_max, g_state.vr_temp, g_state.pin, g_state.vin, g_state.vout, g_state.iout,
             board::freq_mhz(), board::core_mv(), (unsigned long) g_state.uptime_s);
    s_note.magic = EMERGENCY_NOTE_MAGIC;
    ESP_LOGE(TAG, "readings: %s", s_note.text);
    board::log_regulator(why);
    if (board::is_powered()) {
        s_cut_freq = board::freq_mhz();
        s_cut_mv = board::core_mv();
    }
    miner::pause(true);
    board::shutdown();
    g_state.status = status;
    snprintf(g_state.fault, sizeof(g_state.fault), "%s", why);
    incidents::add(incidents::Fault, "Power cut: %s", why);
    notify::post(NOTIFY_FAULT, "power cut: %s (chip %.0f C, VR %.0f C, %.0f W)", why, g_state.chip_temp_max,
                 g_state.vr_temp, g_state.pin);
}

static bool s_start_paused = false;

static void monitor_task(void *)
{
    FanPI asic_pi, vr_pi;
    int tick = 0;
    int fault_retries = 0;
    int healthy_s = 0;        // mining without a fault since the last retry
    bool input_fault = false; // the last fault was the regulator's input (a supply dip)
    int slow_wait = 0;
    int overheat_retries = 0, recovery_wait = 0;
    int sensor_bad = 0;
    int crit_chip = 0, crit_vr = 0, crit_power = 0;
    int powered_s = 0, vout_low = 0;
    int stall[2] = {0, 0};
    int kick[2] = {0, 0};            // seconds left at 100% for this fan
    bool kicked[2] = {false, false}; // this stop already had its kick
    float fan_floor[2] = {(float) settings::get().fan_floor_pct[0], (float) settings::get().fan_floor_pct[1]};
    float base_rpm[2] = {0, 0};
    int bear_low[2] = {0, 0};
    bool bear_warned[2] = {false, false};
    bool was_powered = false;
    uint8_t last_duty[2] = {255, 255};
    uint8_t pause_duty[2] = {255, 255};
    bool price_paused = s_start_paused;  // chips off on purpose: price limit, or the Bitair's panel
    int purge_s = 0;
    int resume_fails = 0, resume_wait = 0;
    char why[64];

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        g_state.uptime_s++;
        // The fault retries are for this fault, not for the miner's life: after an
        // hour of normal mining the budget is full again. Without this, a 12 V dip
        // days later (a BS-1 in the field) found it spent and left the miner off.
        if (g_state.status == SysStatus::Mining) {
            input_fault = false;
            if (++healthy_s >= 3600 && fault_retries) {
                fault_retries = 0;
                ESP_LOGI(TAG, "an hour without faults: the fault retries are available again");
            }
        } else {
            healthy_s = 0;
        }
        // NVS flushes run on the low-priority nvs_flush worker so SPI flash erase
        // never stalls priority-15 thermal/power safety monitoring.
        g_state.quiet = quiet::active();
        board::read_telemetry();
        {
            // Power-normalized thermal resistance (R_th, C/W @ 25C ref) & VRM buck efficiency
            const bool pwr = board::is_powered();
            const float pout = (pwr && !isnan(g_state.vout) && !isnan(g_state.iout) && g_state.vout > 0.3f && g_state.iout > 0.5f)
                                   ? g_state.vout * g_state.iout
                                   : 0.0f;
            if (pwr && pout > 1.0f && !isnan(g_state.pin) && g_state.pin > pout * 0.95f) {
                float eff = fminf(100.0f, 100.0f * pout / g_state.pin);
                float loss = fmaxf(0.0f, g_state.pin - pout);
                g_state.vrm_eff_pct = g_state.vrm_eff_pct > 0 ? g_state.vrm_eff_pct * 0.8f + eff * 0.2f : eff;
                g_state.vrm_loss_w = g_state.vrm_loss_w > 0 ? g_state.vrm_loss_w * 0.8f + loss * 0.2f : loss;
            } else if (!pwr) {
                g_state.vrm_eff_pct = 0;
                g_state.vrm_loss_w = 0;
            }
            const float load_w = pout > 1.0f ? pout : ((!isnan(g_state.pin) && g_state.pin > 1.0f) ? g_state.pin : 0.0f);
            if (pwr && g_state.temp_ok && load_w > 2.0f && g_state.chip_temp_max > 25.0f) {
                float rth = (g_state.chip_temp_max - 25.0f) / load_w;
                g_state.rth_cw = g_state.rth_cw > 0 ? g_state.rth_cw * 0.8f + rth * 0.2f : rth;
            } else if (!pwr) {
                g_state.rth_cw = 0;
            }
        }
        psu::tick();
        ota_guard::tick();
        crashlog::tick();
        wifi::tick();
        energy::tick();
        if (g_state.uptime_s % 60 == 0) {
            dust::tick_minute();
            report::tick_minute();
            health::tick_minute();
            plug::tick_minute();
        }
        Settings &cfg = settings::get();
        const board::Limits &lim = board::limits();
        bool sensors_ok = g_state.temp_ok && g_state.vr_temp_ok;

        // A header counts as connected once its fan has been seen spinning; an
        // empty header reads 0 rpm and must not trip the stall check.
        for (int i = 0; i < 2; i++) {
            if (g_state.fan_rpm[i] >= FAN_STALL_RPM && !g_state.fan_present[i]) {
                g_state.fan_present[i] = true;
                ESP_LOGI(TAG, "fan %d connected (%u rpm)", i + 1, g_state.fan_rpm[i]);
            }
        }
        if (g_state.uptime_s == 60) {
            for (int i = 0; i < 2; i++)
                if (!g_state.fan_present[i]) ESP_LOGW(TAG, "fan header %d: nothing connected (0 rpm since boot)", i + 1);
        }

        if (!board::is_powered()) {
            powered_s = vout_low = 0;
            was_powered = false;
            last_duty[0] = last_duty[1] = 255;
        }
        if (board::is_powered()) {
            if (!was_powered) kick[0] = kick[1] = FAN_START_KICK_S;  // start from a firm spin
            was_powered = true;
            // a lost sensor reads as -1 here, which the PI treats as "full fan"
            float floor_a = fmaxf(cfg.fan_min_pct, fan_floor[0]);
            float a;
            float chip_ceil = gates::effective_chip_ceil();
            float vr_ceil = gates::effective_vr_ceil();
            float pi_tgt = cfg.fan_target_c;
            if (cfg.autotune && pi_tgt > chip_ceil - 2.0f) pi_tgt = chip_ceil - 2.0f;
            a = asic_pi.update(g_state.temp_ok ? g_state.chip_temp_max : -1, pi_tgt, floor_a);
            float v = vr_pi.update(g_state.vr_temp_ok ? g_state.vr_temp : -1, VR_FAN_TARGET_C,
                                   fmaxf(cfg.fan_min_pct, fan_floor[1]));
            const bool shared_vr_fan =
#if AF_HEX_FAMILY
                true;
#else
                !g_state.fan_present[1];
#endif
            float duty[2] = {shared_vr_fan && v > a ? v : a, v > a ? v : a};
            // manual headers hold their duty, except when the miner needs the air:
            // lost sensors and the last few degrees before a ceiling always mean 100 %
            for (int i = 0; i < 2; i++)
                if (cfg.fan_mode[i] == 1) duty[i] = sensors_ok ? cfg.fan_manual[i] : 100;
            // a curve follows the hottest chip; the VR header keeps its own loop's
            // duty when that asks for more, and never drops below the learned stall floor
            for (int i = 0; i < 2; i++) {
                if (cfg.fan_mode[i] != 2) continue;
                float c = sensors_ok && g_state.temp_ok ? fancurve::duty(cfg.fan_curve, g_state.chip_temp_max) : 100;
                if (isnan(c)) continue;  // unreadable curve: the temperature loop stays
                float fl = fmaxf(cfg.fan_min_pct, fan_floor[i]);
                if (c < fl) c = fl;
                duty[i] = (i == 1 || shared_vr_fan) && v > c ? v : c;
            }
            // quiet hours cap the fans; the boosts below still win near a ceiling
            if (g_state.quiet && sensors_ok)
                for (int i = 0; i < 2; i++)
                    if (duty[i] > quiet::fan_cap_pct()) duty[i] = quiet::fan_cap_pct();
            if (g_state.chip_temp_max >= chip_ceil - FAN_BOOST_MARGIN_C) duty[0] = duty[1] = 100;
            if (g_state.vr_temp >= vr_ceil - FAN_BOOST_MARGIN_C) {
                duty[1] = 100;
                if (shared_vr_fan) duty[0] = 100;
            }
            // Bitair: the fan the purifier panel asked for is the least it gets
            float panel = purifier::fan_floor_pct();
            for (int i = 0; i < 2; i++) {
                if (kick[i] > 0 || g_state.uptime_s < g_state.fan_test_until) duty[i] = 100;
                if (duty[i] < panel) duty[i] = panel;
                uint8_t d = (uint8_t) duty[i];
                if (d != last_duty[i]) {
                    fan::set_pct(i, duty[i]);
                    last_duty[i] = d;
                }
                g_state.fan_duty[i] = d;
            }
            g_state.fan_pct = (uint8_t) duty[0];

            // ---- hard limits: these cut power, no questions asked ----
            if (g_state.chip_stall) {
                // 1-based, like the ASIC numbers on the screen and in the web UI
                snprintf(why, sizeof(why), "ASIC %d stopped hashing", g_state.chip_stall);
                // the point it stopped at becomes this miner's voltage floor, and the
                // chip's stops are counted for the weak-chip warning
                voltfloor::note_failure(board::freq_mhz(), board::core_mv());
                health::chip_stopped(g_state.chip_stall - 1, board::freq_mhz(), board::core_mv());
                g_state.chip_stall = 0;
                emergency(SysStatus::Fault, why);
                s_chip_fault = true;
                continue;
            }
            if (g_state.no_hash) {
                g_state.no_hash = false;
                emergency(SysStatus::Fault, "No chip is hashing");
                s_chip_fault = true;
                continue;
            }
            if (g_state.no_results) {
                g_state.no_results = false;
                if (!restart_chain()) continue;
            }
            float set_v = board::core_mv() / 1000.0f;
            // a failed read is NAN and doesn't count either way (a busy bus is not a lost rail)
            if (!isnan(g_state.vout))
                vout_low = ++powered_s > VOUT_SETTLE_S && set_v > 0 && g_state.vout < 0.5f * set_v ? vout_low + 1 : 0;
            if (vout_low >= VOUT_LOST_S) {
                snprintf(why, sizeof(why), "Core voltage lost (%.2f V of %.2f V)", g_state.vout, set_v);
                board::log_regulator(why);  // before the cut-off clears what it says
                vout_low = 0;
                emergency(SysStatus::Fault, why);
                continue;
            }
            if (tick % 5 == 0 && !fan::check()) {
                // controller reset itself: force PWM duty to be re-applied next tick
                last_duty[0] = last_duty[1] = 255;
            }
            // With one temperature sensor, a dead fan over the far chips would only
            // show up once they were already too hot.
            int stalled = -1;
            for (int i = 0; i < 2; i++) {
                bool slow = g_state.fan_present[i] && duty[i] >= FAN_STALL_MIN_DUTY && g_state.fan_rpm[i] < FAN_STALL_RPM;
                if (kick[i] > 0) {
                    kick[i]--;
                    if (kicked[i] && !slow) {
                        // the kick brought it back: it was stopping at its floor, so raise that
                        fan_floor[i] = fminf(fmaxf(fan_floor[i], (float) cfg.fan_min_pct) + FAN_FLOOR_STEP, FAN_FLOOR_MAX);
                        cfg.fan_floor_pct[i] = (uint8_t) fan_floor[i];
                        settings::save_later();
                        ESP_LOGW(TAG, "fan %d turns again after a kick (%u rpm): floor saved at %.0f%%", i + 1,
                                 g_state.fan_rpm[i], fan_floor[i]);
                        kicked[i] = false;
                        kick[i] = 0;
                    }
                    stall[i] = 0;
                    continue;
                }
                if (slow && !kicked[i]) {
                    ESP_LOGW(TAG, "fan %d reads %u rpm at %.0f%%: 100%% for %d s before calling it stalled", i + 1,
                             g_state.fan_rpm[i], duty[i], FAN_KICK_S);
                    kick[i] = FAN_KICK_S;
                    kicked[i] = true;
                    stall[i] = 0;
                    continue;
                }
                if (!slow) kicked[i] = false;  // turning normally: the next stop gets its own kick
                stall[i] = slow ? stall[i] + 1 : 0;
                if (stall[i] >= FAN_STALL_S) stalled = i;
                if (g_state.fan_present[i] && duty[i] >= 50 && g_state.fan_rpm[i] >= FAN_STALL_RPM) {
                    float norm = g_state.fan_rpm[i] * (100.0f / duty[i]);
                    if (base_rpm[i] <= 0) base_rpm[i] = norm;
                    else if (norm < base_rpm[i] * 0.75f) {
                        if (++bear_low[i] >= 30 && !bear_warned[i]) {
                            bear_warned[i] = true;
                            notify::post(NOTIFY_MAINTENANCE, "fan %d RPM dropped >25%% (%u rpm at %.0f%%): check bearing",
                                         i + 1, g_state.fan_rpm[i], duty[i]);
                        }
                    } else {
                        bear_low[i] = 0;
                        base_rpm[i] = base_rpm[i] * 0.99f + norm * 0.01f;
                    }
                }
            }
            if (stalled >= 0) {
                snprintf(why, sizeof(why), "Fan %d stalled (%u rpm at %.0f%%)", stalled + 1, g_state.fan_rpm[stalled],
                         duty[stalled]);
                stall[0] = stall[1] = 0;
                emergency(SysStatus::Fault, why);  // shutdown also runs both fans at 100%
                continue;
            }
            sensor_bad = sensors_ok ? 0 : sensor_bad + 1;
            if (sensor_bad >= SENSOR_LOSS_S) {
                snprintf(why, sizeof(why), "%s temperature sensor not responding", g_state.temp_ok ? "VR" : "Chip");
                sensor_bad = 0;
                emergency(SysStatus::Fault, why);
                continue;
            }
            crit_chip = g_state.chip_temp_max >= CONFIG_AF_CRIT_CHIP_TEMP ? crit_chip + 1 : 0;
            crit_vr = g_state.vr_temp >= lim.vr_crit_c ? crit_vr + 1 : 0;
            crit_power = g_state.pin > lim.max_power_w * 1.15f ? crit_power + 1 : 0;
            if (crit_chip >= CRIT_CONFIRM_S) {
                snprintf(why, sizeof(why), "Chip %.0fC >= %dC", g_state.chip_temp_max, CONFIG_AF_CRIT_CHIP_TEMP);
                crit_chip = crit_vr = crit_power = 0;
                emergency(SysStatus::Overheat, why);
                continue;
            }
            if (crit_vr >= CRIT_CONFIRM_S) {
                snprintf(why, sizeof(why), "VR %.0fC >= %.0fC", g_state.vr_temp, lim.vr_crit_c);
                crit_chip = crit_vr = crit_power = 0;
                emergency(SysStatus::Overheat, why);
                continue;
            }
            if (crit_power >= CRIT_CONFIRM_S) {
                snprintf(why, sizeof(why), "Power %.0fW over limit", g_state.pin);
                crit_chip = crit_vr = crit_power = 0;
                emergency(SysStatus::Fault, why);
                continue;
            }
            if (++tick % 2 == 0) {
                board::Error e = board::check_faults();
                if (e != board::Error::None) {
                    emergency(SysStatus::Fault, board::error_text(e));
                    input_fault = e == board::Error::PsuFault;
                    continue;
                }
            }
            const char *pause_why = "";
            if (throttle::want_pause(&pause_why) &&
                g_state.status != SysStatus::Overheat &&
                g_state.status != SysStatus::Fault) {
                if (strcmp(pause_why, "purifier") == 0) ESP_LOGW(TAG, "purifier %s: chips off until it's switched on", purifier::mode_name());
                else if (strcmp(pause_why, "price") == 0) ESP_LOGW(TAG, "electricity price above the limit: chips off until it drops");
                else if (strcmp(pause_why, "solar") == 0) ESP_LOGW(TAG, "not enough solar surplus: chips off until there is");
                else ESP_LOGW(TAG, "schedule: chips off until it ends");
                if (strcmp(pause_why, "solar") != 0)
                    incidents::add(incidents::Pause, "%s",
                                   strcmp(pause_why, "purifier") == 0 ? "Chips off: purifier switched off"
                                   : strcmp(pause_why, "price") == 0  ? "Chips off: electricity price above the limit"
                                                                      : "Chips off: schedule");
                price_paused = true;
                purge_s = 45;  // 45 s post-shutdown heat-soak fan purge before idle spindown
                miner::pause(true);
                board::shutdown();
                last_duty[0] = last_duty[1] = 255;
                pause_duty[0] = pause_duty[1] = 255;
                g_state.fan_duty[0] = g_state.fan_duty[1] = 255;  // shutdown forced 100%; force next loop to re-apply
                g_state.status = SysStatus::Paused;
                continue;
            }
            if (g_state.status != SysStatus::Overheat && g_state.status != SysStatus::Fault) {
                if (wifi::in_setup_mode()) g_state.status = SysStatus::SetupAP;
                else if (!wifi::connected()) g_state.status = SysStatus::Connecting;
                else g_state.status = g_state.pool_connected ? SysStatus::Mining : SysStatus::Connecting;
            }
        } else if (price_paused) {
            // chips off: 45 s heat-soak purge at 50 %, then cool-down air until <45C/50C
            float d = g_state.chip_temp_max > 45 || g_state.vr_temp > 50 ? 40 : 0;
            if (purge_s > 0) {
                purge_s--;
                if (d < 50) d = 50;
            }
            if (purifier::mode() == purifier::Mode::Unknown && purifier::want_off()) d = purifier::fan_floor_pct();
            for (int i = 0; i < 2; i++) {
                uint8_t ud = (uint8_t) d;
                if (ud != pause_duty[i]) {
                    fan::set_pct(i, d);
                    pause_duty[i] = ud;
                }
                g_state.fan_duty[i] = ud;
            }
            g_state.fan_pct = (uint8_t) d;
            g_state.status = wifi::in_setup_mode() ? SysStatus::SetupAP : SysStatus::Paused;
            if (resume_wait > 0) {
                resume_wait--;
            } else if (!throttle::want_pause()) {
                uint16_t f = cfg.autotune && cfg.tuned_freq ? cfg.tuned_freq : cfg.freq_mhz;
                uint16_t mv = cfg.autotune && cfg.tuned_mv ? cfg.tuned_mv : cfg.core_mv;
                ESP_LOGI(TAG, "%s: powering up at %u MHz", purifier::mode_name()[0] ? "purifier on" : "pause over (price, solar or schedule)", f);
                board::Error e = board::power_up(f, mv);
                snprintf(g_state.fault, sizeof(g_state.fault), "%s", e == board::Error::None ? "" : board::error_text(e));
                if (e == board::Error::None) {
                    price_paused = false;
                    pause_duty[0] = pause_duty[1] = 255;
                    last_duty[0] = last_duty[1] = 255;
                    resume_fails = 0;
                    g_state.status = SysStatus::Connecting;
                    miner::pause(false);
                } else if (++resume_fails < MAX_RESUME_TRIES) {
                    ESP_LOGW(TAG, "power-up after the price pause failed (%d/%d), again in %d s", resume_fails,
                             MAX_RESUME_TRIES, RESUME_WAIT_S);
                    resume_wait = RESUME_WAIT_S;
                } else {
                    // the fault retries take it from here, with their own budget: the
                    // ones used earlier in a long uptime must not leave it off for good
                    price_paused = false;
                    pause_duty[0] = pause_duty[1] = 255;
                    last_duty[0] = last_duty[1] = 255;
                    resume_fails = 0;
                    fault_retries = 0;
                    g_state.status = SysStatus::Fault;
                }
            }
        } else if (g_state.status == SysStatus::Overheat && overheat_retries < MAX_OVERHEAT_RETRIES) {
            if (g_state.fan_duty[0] != 100 || g_state.fan_duty[1] != 100) {
                fan::set_pct(0, 100);
                fan::set_pct(1, 100);
                g_state.fan_duty[0] = g_state.fan_duty[1] = 100;
            }
            // wait until well below the trip point, then restart lower
            if (sensors_ok && g_state.chip_temp_max < CONFIG_AF_CRIT_CHIP_TEMP - COOLDOWN_HYST_C &&
                g_state.vr_temp < lim.vr_crit_c - COOLDOWN_HYST_C && ++recovery_wait >= RECOVERY_WAIT_S) {
                recovery_wait = 0;
                overheat_retries++;
                uint16_t f = board::clamp_freq((cfg.tuned_freq ? cfg.tuned_freq : cfg.freq_mhz) - RECOVERY_FREQ_DROP);
                uint16_t mv = cfg.tuned_mv ? cfg.tuned_mv : cfg.core_mv;
                memset(cfg.chip_off, 0, sizeof(cfg.chip_off));
                asic::set_chip_offsets(cfg.chip_off, false);
                ESP_LOGW(TAG, "cooled down, restarting at %u MHz (%d/%d)", f, overheat_retries, MAX_OVERHEAT_RETRIES);
                // Set hold BEFORE power_up so tuner never races to raise clocks while power is coming up
                tuner::hold(f);
                if (board::power_up(f, mv) == board::Error::None) {
                    // only a point that actually came up becomes the new tuned point
                    if (cfg.autotune) {
                        cfg.tuned_freq = f;
                        cfg.tuned_mv = mv;
                        settings::save_later();
                    }
                    g_state.status = SysStatus::Mining;
                    g_state.fault[0] = 0;
                    miner::pause(false);
                }
            }
        } else if (g_state.status == SysStatus::Fault &&
                   (fault_retries < MAX_FAULT_RETRIES || ((input_fault || s_chip_fault) && ++slow_wait >= SLOW_RETRY_S))) {
            // An input fault is the supply, not the miner: a dip passes. Chips that went
            // silent can come back too: a Naja Duo stayed off for 7 hours after its three
            // quick retries and came up fine on the next restart. Both keep trying every SLOW_RETRY_S; heat, power, fan, sensor
            // and regulator faults stay off.
            static int wait = 0;
            if (fault_retries >= MAX_FAULT_RETRIES || ++wait >= 30) {
                wait = 0;
                slow_wait = 0;
                if (fault_retries < MAX_FAULT_RETRIES) fault_retries++;
                else ESP_LOGW(TAG, "%s fault: trying again (every %d min)", input_fault ? "input" : "chip", SLOW_RETRY_S / 60);
                ESP_LOGW(TAG, "retrying after fault (%d/%d)", fault_retries, MAX_FAULT_RETRIES);
                uint16_t f = cfg.tuned_freq ? cfg.tuned_freq : cfg.freq_mhz;
                uint16_t mv = cfg.tuned_mv ? cfg.tuned_mv : cfg.core_mv;
                // A search runs below the saved start point (it starts at stock): a chip
                // that stopped at 600 MHz / 1150 mV was brought back at 700 MHz / 1280 mV
                // and the chain came up short (a NerdQaxe++ rev6.1). Back down from the
                // clock that failed, not from a higher one, and keep the higher of the
                // two voltages: that chip had stopped for want of voltage.
                if (s_cut_freq && f > s_cut_freq) {
                    f = s_cut_freq;
                    if (s_cut_mv > mv) mv = s_cut_mv;
                }
                uint16_t lower = board::clamp_freq(f - RECOVERY_FREQ_DROP);
                // The saved point itself may be what fails (#89: 0 chips at 450 MHz /
                // 1.2 V on a Naja Duo, on every boot). From the second retry on, use
                // the board's stock point, and keep it, so a restart comes up too.
                // (not after a supply dip: the saved point had nothing to do with it)
                const bool stock = !input_fault && fault_retries >= 2 && (lower != AF_STOCK_FREQ_MHZ || mv != AF_STOCK_MV);
                if (stock) {
                    lower = AF_STOCK_FREQ_MHZ;
                    mv = AF_STOCK_MV;
                    memset(cfg.chip_off, 0, sizeof(cfg.chip_off));
                    asic::set_chip_offsets(cfg.chip_off, false);
                    ESP_LOGW(TAG, "falling back to the stock point %u MHz / %u mV", lower, mv);
                }
                tuner::hold(lower);
                if (board::power_up(lower, mv) == board::Error::None) {
                    if (stock) {
                        cfg.freq_mhz = lower;
                        cfg.core_mv = mv;
                        cfg.tuned_freq = cfg.tuned_mv = 0;
                        settings::save_later();
                    }
                    g_state.status = SysStatus::Mining;
                    g_state.fault[0] = 0;
                    incidents::add(incidents::Fault, "Back up at %u MHz / %u mV after the fault", lower, mv);
                    miner::pause(false);
                }
            }
        }
    }
}

namespace board {
// boards without a regulator that reports its own status
__attribute__((weak)) void log_regulator(const char *) {}
}

// Dedicated low-priority internal-RAM worker for deferred NVS commits requested
// by PSRAM-stack tasks (flash erase disables cache, so internal stack is required).
static void nvs_flush_task(void *)
{
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        settings::flush();
        tuner::flush_profile();
        swarm::flush();
        incidents::flush();
        proofs::flush();
    }
}

namespace monitor {
const char *last_emergency() { return s_note.magic == EMERGENCY_NOTE_MAGIC ? s_note.text : ""; }
uint32_t emergency_count() { return s_note.magic == EMERGENCY_NOTE_MAGIC ? s_note.count : 0; }
void start_paused() { s_start_paused = true; }
void start()
{
    xTaskCreatePinnedToCore(nvs_flush_task, "nvs_flush", 3072, NULL, 2, NULL, 0);
    xTaskCreatePinnedToCore(monitor_task, "monitor", 4096, NULL, 15, NULL, 0);
}
}
