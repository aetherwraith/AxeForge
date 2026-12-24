#include "tuner.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "asic/bm13xx.h"
#include "core/board.h"
#include "core/gates.h"
#include "core/psu.h"
#include "core/quiet.h"
#include "core/throttle.h"
#include "core/voltfloor.h"
#include "core/settings.h"
#include "core/state.h"
#include "mining/miner.h"

static const char *TAG = "tuner";

#define FREQ_STEP 12            // MHz per climb step (ramped in 6.25 MHz PLL steps)
#define MV_STEP 10              // mV per voltage bump
#define MAX_MV_BUMPS 4          // voltage bumps allowed at one frequency before giving up
#define WARMUP_S 120            // let temps settle after a change
#define WINDOW_S 300            // measurement window
#define WATCH_WINDOW_S 600      // rolling check once locked
#define MAX_ERR_PCT 1.0f        // hw error rate that still counts as stable
#define WATCH_MAX_ERR_PCT 2.0f
#define WORST_CHIP_PCT 2.0f     // any one chip, while climbing
#define WATCH_WORST_CHIP_PCT 3.0f  // any one chip, once locked (chips without a sensor drift first)
#define MIN_EFFICIENCY 0.92f    // measured / theoretical hashrate
#define THERMAL_MARGIN_C 2.0f   // stop climbing this close to the ceiling
#define TRIM_MARGIN_MV 10       // added back after voltage trim
#define CHIP_STEP 12            // MHz per per-chip raise
#define CHIP_MAX_MHZ 48         // no chip more than this above the chain clock
#define EFF_WORSE_STEPS 2       // efficiency goal: stop climbing after this many worse steps
#define EFF_MARGIN 0.01f        // a J/TH difference smaller than this is window noise, not a trend

enum Goal : uint8_t { GOAL_HASHRATE = 0, GOAL_POWER_CAP = 1, GOAL_EFFICIENCY = 2 };

enum class Verdict { Stable, Errors, Thermal, Power, Aborted };

struct Result {
    Verdict verdict;
    float ghs, err, worst_chip, tmax, vrmax, pmax, pavg;
    float chip_w;  // average regulator output power: what the chips draw, without the fans
};

struct VfPoint {
    uint16_t freq;
    uint16_t mv;
    float ghs;
    float watts;
    float jth;
    float err_pct;
};
#define MAX_VF_POINTS 16
static VfPoint s_vf[MAX_VF_POINTS];
static int s_vf_n = 0;
static portMUX_TYPE s_vf_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_sweep_req = false;
static volatile bool s_sweeping = false;
static volatile bool s_vf_dirty = false;

static void load_profile()
{
    nvs_handle_t h;
    if (nvs_open("axeforge", NVS_READONLY, &h) != ESP_OK) return;
    size_t sz = sizeof(s_vf);
    if (nvs_get_blob(h, "vfprof", s_vf, &sz) == ESP_OK && sz > 0 && sz <= sizeof(s_vf) && sz % sizeof(VfPoint) == 0)
        s_vf_n = (int) (sz / sizeof(VfPoint));
    nvs_close(h);
}

// The highest readings of this search and what ended its climb, for the headroom
// readout on the Tuning page (a lock restored at boot has neither). Power counts only
// from stable windows, so a failing step past the lock doesn't widen the proposed
// envelope; temperatures count from every window, since a thermal wall is one that failed.
static void peaks(const Result &r)
{
    TunerState &t = g_state.tuner;
    if (r.verdict == Verdict::Stable && r.pmax > t.peak_w) t.peak_w = r.pmax;
    if (r.tmax > t.peak_chip_c) t.peak_chip_c = r.tmax;
    if (r.vrmax > t.peak_vr_c) t.peak_vr_c = r.vrmax;
}

// a climb that starts again (aborted, or retried lower) measures from scratch
static void fresh_readout()
{
    TunerState &t = g_state.tuner;
    t.wall = TunerWall::None;
    t.wall_freq = t.wall_mv = 0;
    t.wall_watch = false;
    t.peak_w = t.peak_chip_c = t.peak_vr_c = 0;
}

static void wall(TunerWall w, uint16_t f, uint16_t mv, bool watch = false)
{
    g_state.tuner.wall = w;
    g_state.tuner.wall_watch = watch;
    g_state.tuner.wall_freq = f;
    g_state.tuner.wall_mv = mv;
}

static TunerWall verdict_wall(Verdict v)
{
    switch (v) {
    case Verdict::Thermal: return TunerWall::Thermal;
    case Verdict::Power: return TunerWall::Power;
    default: return TunerWall::Errors;
    }
}

static volatile bool s_restart = false;
static volatile uint16_t s_hold = 0;  // clock cap after a fault retry, 0 = none

// The clock actually run for a requested one, after any fault hold. Everything the
// tuner records goes through this, so it never saves a point it didn't measure.
static uint16_t held(uint16_t f)
{
    uint16_t h = s_hold;
    return h && f > h ? h : f;
}

static const char *verdict_text(Verdict v)
{
    switch (v) {
    case Verdict::Stable: return "stable";
    case Verdict::Errors: return "hw errors";
    case Verdict::Thermal: return "thermal limit";
    case Verdict::Power: return "power limit";
    case Verdict::Aborted: return "aborted";
    }
    return "?";
}

static void note(const char *fmt, float a = 0, float b = 0)
{
    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), fmt, a, b);
    ESP_LOGI(TAG, "%s", g_state.tuner.note);
}

// quiet hours, solar and heater pause the search and the watch; the tuned point stays saved
static bool should_abort()
{
    // Fault: the chips are cut, or being brought back up by the monitor's retry (powered
    // before they are counted); a search measuring then saw a chain that wasn't running
    return s_restart || !settings::get().autotune || !board::is_powered() || throttle::pct() < 100 ||
           g_state.status == SysStatus::Fault;
}

// The input power the tuner may use: the board's limit, or the user's cap below it.
static float power_ceiling()
{
    const Settings &cfg = settings::get();
    float lim = gates::max_power();
    if (cfg.tune_goal == GOAL_POWER_CAP && cfg.power_cap_w > 0 && cfg.power_cap_w < lim) lim = cfg.power_cap_w;
    return lim;
}

// From the chips' own power where the regulator reports it: input power also
// carries the fans, whose speed changes between steps more than one clock step does.
static float joules_per_th(const Result &r)
{
    float w = r.chip_w > 0 ? r.chip_w : r.pavg;
    return r.ghs > 0 ? w / (r.ghs / 1000.0f) : 1e9f;
}

// Applies per-chip offsets, keeps them in the settings (saved by the caller) and
// counts them in the expected hashrate the stability check compares against.
static void set_offsets(const int8_t *off)
{
    Settings &cfg = settings::get();
    if (off != cfg.chip_off) memcpy(cfg.chip_off, off, sizeof(cfg.chip_off));
    asic::set_chip_offsets(cfg.chip_off, board::is_powered());
    g_state.expected_ghs =
        (board::freq_mhz() * g_state.chips_detected + asic::offset_total()) * (float) asic::SMALL_CORES / 1000.0f;
}

static bool any_offset()
{
    for (int i = 0; i < AF_NUM_ASICS; i++)
        if (settings::get().chip_off[i]) return true;
    return false;
}

static void clear_offsets()
{
    int8_t zero[AF_NUM_ASICS] = {};
    set_offsets(zero);
}

// Applies a point in a safe order: voltage up before frequency up,
// frequency down before voltage down.
static bool apply(uint16_t freq, uint16_t mv)
{
    freq = board::clamp_freq(held(freq));
    mv = board::clamp_mv(voltfloor::lift(freq, mv));  // never below what this miner has shown it needs
    g_state.tuner.trial_freq = freq;
    g_state.tuner.trial_mv = mv;
    bool ok = true;
    if (mv > board::core_mv()) ok &= board::set_core_mv(mv);
    if (freq != board::freq_mhz()) ok &= board::set_freq_mhz(freq);
    if (mv < board::core_mv()) ok &= board::set_core_mv(mv);
    return ok;
}

static float chip_ceiling()
{
    uint8_t c = settings::get().tuner_chip_c;
    return (c >= 40 && c < CONFIG_AF_MAX_CHIP_TEMP) ? (float) c : (float) CONFIG_AF_MAX_CHIP_TEMP;
}

static float vr_ceiling()
{
    uint8_t c = settings::get().tuner_vr_c;
    float board_vr = board::limits().vr_ceil_c;
    return (c >= 50 && (float) c < board_vr) ? (float) c : board_vr;
}

static Result measure(int warmup_s, int window_s, float max_err, float max_chip_err)
{
    Result r = {Verdict::Stable, 0, 0, 0, 0, 0, 0, 0, 0};
    const float t_ceil = chip_ceiling();
    const float vr_ceil = vr_ceiling();
    const float p_ceil = power_ceiling();
    const int total = warmup_s + window_s;
    int hot = 0, watts = 0;
    double psum = 0, csum = 0;
    int pn = 0, cn = 0;

    for (int t = 0; t < total; t++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (should_abort()) {
            r.verdict = Verdict::Aborted;
            return r;
        }
        if (t == warmup_s) miner::reset_window();
        g_state.tuner.progress = (uint8_t) (100 * (t + 1) / total);

        if (g_state.chip_temp_max > r.tmax) r.tmax = g_state.chip_temp_max;
        if (g_state.vr_temp > r.vrmax) r.vrmax = g_state.vr_temp;
        if (g_state.pin > r.pmax) r.pmax = g_state.pin;
        if (t >= warmup_s) {
            if (!isnan(g_state.pin) && g_state.pin > 0) {
                psum += g_state.pin;
                pn++;
            }
            float cw = g_state.vout * g_state.iout;
            if (!isnan(cw) && g_state.vout > 0.3f && g_state.iout > 0.1f) {
                csum += cw;
                cn++;
            }
        }

        // fail fast on clear limit violations (sustained, not single spikes)
        // no reading counts as too hot: never climb blind
        bool blind = !g_state.temp_ok || !g_state.vr_temp_ok;
        hot = (blind || g_state.chip_temp_max > t_ceil || g_state.vr_temp > vr_ceil) ? hot + 1 : 0;
        watts = (g_state.pin > p_ceil) ? watts + 1 : 0;
        if (hot >= 10) {
            r.verdict = Verdict::Thermal;
            return r;
        }
        if (watts >= 10) {
            r.verdict = Verdict::Power;
            return r;
        }
        if (t >= warmup_s + 60) {
            float ghs, err;
            miner::window_stats(&ghs, &err);
            if (err > max_err * 4) {
                r.ghs = ghs;
                r.err = err;
                r.verdict = Verdict::Errors;
                return r;
            }
        }
    }
    miner::window_stats(&r.ghs, &r.err);
    r.pavg = pn ? (float) (psum / pn) : 0;
    r.chip_w = cn > pn / 2 ? (float) (csum / cn) : 0;  // only if the regulator reported most of the window
    r.worst_chip = miner::window_worst_chip_err();
    float eff = g_state.expected_ghs > 0 ? r.ghs / g_state.expected_ghs : 0;
    // the weakest chip fails first; an average over four chips can hide it
    if (r.err > max_err || r.worst_chip > max_chip_err || eff < MIN_EFFICIENCY) r.verdict = Verdict::Errors;
    return r;
}

static void lock_point(uint16_t freq, uint16_t mv, float ghs)
{
    freq = held(freq);
    Settings &cfg = settings::get();
    cfg.tuned_freq = freq;
    cfg.tuned_mv = mv;
    settings::save_later();
    g_state.tuner.best_freq = freq;
    g_state.tuner.best_mv = mv;
    g_state.tuner.best_ghs = ghs;
    const int chips = g_state.chips_detected < AF_NUM_ASICS ? g_state.chips_detected : AF_NUM_ASICS;
    const float max_f = (float) board::limits().max_freq_mhz;
    const float per_w = (chips > 0 && g_state.pin > 0) ? g_state.pin / chips : 0.0f;
    for (int i = 0; i < chips; i++) {
        float cf = (float) (freq + cfg.chip_off[i]);
        float cg = miner::window_chip_ghs(i);
        if (cg <= 0 && ghs > 0) cg = ghs / chips;
        float ce = miner::window_chip_err(i);
        g_state.tuner.chip_jth[i] = (per_w > 0 && cg > 0) ? per_w / (cg / 1000.0f) : 0.0f;
        float f_pts = max_f > 0 ? 70.0f * (cf / max_f) : 0.0f;
        if (f_pts > 70.0f) f_pts = 70.0f;
        float v_pts = mv < 1300 ? (1300.0f - mv) * (20.0f / 300.0f) : 0.0f;
        if (v_pts > 20.0f) v_pts = 20.0f;
        float e_pts = ce < 1.0f ? (1.0f - ce) * 10.0f : 0.0f;
        int sc = (int) (f_pts + v_pts + e_pts + 0.5f);
        g_state.tuner.chip_score[i] = (uint8_t) (sc < 1 ? 1 : sc > 100 ? 100 : sc);
    }
    ESP_LOGI(TAG, "locked %u MHz @ %u mV (%.0f GH/s)", freq, mv, ghs);
}

static bool fan_has_headroom(bool vr_hot = false)
{
    const Settings &c = settings::get();
    if (g_state.quiet) return false;
    if (vr_hot && g_state.fan_present[1]) return c.fan_mode[1] == 0 && g_state.fan_duty[1] < 90;
    return c.fan_mode[0] == 0 && g_state.fan_pct < 90;
}

// Phase 1: climb. Returns false if aborted.
static bool climb(uint16_t &best_f, uint16_t &best_mv, float &best_ghs)
{
    uint16_t f = board::freq_mhz();
    uint16_t mv = board::core_mv();
    int bumps = 0, fan_waits = 0;
    // efficiency goal: hold the voltage (raising it costs more than it gains) and
    // keep the point with the fewest joules per terahash
    const bool eff_goal = settings::get().tune_goal == GOAL_EFFICIENCY;
    float best_jth = 1e9f;
    int worse = 0;

    while (true) {
        g_state.tuner.phase = TunerPhase::Measuring;
        note("Testing %.0f MHz @ %.0f mV", f, mv);
        Result r = measure(WARMUP_S, WINDOW_S, MAX_ERR_PCT, WORST_CHIP_PCT);
        g_state.tuner.steps_done++;
        if (r.verdict == Verdict::Aborted) return false;
        peaks(r);
        ESP_LOGI(TAG, "%u MHz %u mV: %s, %.0f GH/s, err %.2f%% (worst chip %.2f%%), tmax %.1f, vr %.1f, %.0f W", f, mv,
                 verdict_text(r.verdict), r.ghs, r.err, r.worst_chip, r.tmax, r.vrmax, r.pmax);

        if (r.verdict == Verdict::Stable) {
            float jth = joules_per_th(r);
            // a step only counts as better or worse beyond the noise of one window;
            // in between, the climb goes on without counting it either way
            bool better = eff_goal ? jth < best_jth * (1 - EFF_MARGIN) : r.ghs > best_ghs;
            bool clearly_worse = eff_goal && jth > best_jth * (1 + EFF_MARGIN);
            if (eff_goal) ESP_LOGI(TAG, "%u MHz: %.2f J/TH (%s power)", f, jth, r.chip_w > 0 ? "chip" : "input");
            if (better) {
                best_f = f;
                best_mv = mv;
                best_ghs = r.ghs;
                best_jth = jth;
                worse = 0;
                g_state.tuner.best_freq = f;
                g_state.tuner.best_mv = mv;
                g_state.tuner.best_ghs = r.ghs;
            } else if (clearly_worse && ++worse >= EFF_WORSE_STEPS) {
                note("Efficiency peaked at %.0f MHz (%.1f J/TH)", best_f, best_jth);
                wall(TunerWall::Peak, f, mv);
                return true;
            }
            bumps = 0;
            bool near_thermal = r.tmax > chip_ceiling() - THERMAL_MARGIN_C ||
                                r.vrmax > vr_ceiling() - THERMAL_MARGIN_C;
            bool near_power = r.pmax > power_ceiling() * 0.95f;
            bool psu_bad = psu::state().level == psu::Level::Bad;
            bool at_hold = held(f + FREQ_STEP) != f + FREQ_STEP;
            bool vr_hot = r.vrmax > vr_ceiling() - THERMAL_MARGIN_C;
            if (near_thermal && !near_power && !psu_bad && !at_hold && fan_has_headroom(vr_hot) && fan_waits < 2) {
                fan_waits++;
                note("Waiting for fan headroom (%.0f%%)", (float) g_state.fan_pct);
                for (int w = 0; w < 15; w++) {
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    if (should_abort()) return false;
                }
                continue;
            }
            if (near_thermal || near_power || psu_bad || at_hold || f + FREQ_STEP > gates::max_freq()) {
                note(psu_bad ? "PSU droop limit reached" : near_power ? "Power ceiling reached" : near_thermal ? "Thermal ceiling reached"
                                : at_hold                ? "Held after a fault"
                                                         : "Max freq reached");
                wall(psu_bad || near_power ? TunerWall::Power : near_thermal ? TunerWall::Thermal : at_hold ? TunerWall::Hold : TunerWall::Gate, f, mv);
                return true;
            }
            fan_waits = 0;
            f += FREQ_STEP;
            g_state.tuner.phase = TunerPhase::StepUp;
            apply(f, mv);
            continue;
        }

        if (r.verdict == Verdict::Errors && !eff_goal && bumps < MAX_MV_BUMPS && mv + MV_STEP <= gates::max_mv()) {
            // more voltage usually fixes errors at a given clock
            mv = voltfloor::lift(f, mv + MV_STEP);
            bumps++;
            g_state.tuner.phase = TunerPhase::StepUp;
            note("Errors, raising voltage to %.0f mV", mv);
            apply(f, mv);
            continue;
        }

        if (r.verdict == Verdict::Thermal && fan_has_headroom(r.vrmax > vr_ceiling()) && fan_waits < 2) {
            fan_waits++;
            note("Waiting for fan headroom (%.0f%%)", (float) g_state.fan_pct);
            for (int w = 0; w < 15; w++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (should_abort()) return false;
            }
            continue;
        }

        snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Wall: %s at %u MHz", verdict_text(r.verdict), f);
        // errors that more voltage might have fixed, had the voltage limit allowed it: the
        // gate stopped this climb, not the chips
        bool mv_gate = r.verdict == Verdict::Errors && !eff_goal && bumps < MAX_MV_BUMPS;
        wall(mv_gate ? TunerWall::MvGate : verdict_wall(r.verdict), f, mv);
        return true;
    }
}

// Phase 2: lower the voltage at the best frequency while it stays stable.
static bool trim(uint16_t f, uint16_t &mv, float &ghs)
{
    bool trimmed = false;
    uint16_t floor = voltfloor::floor_mv(f);
    uint16_t min_mv = floor > CONFIG_AF_MIN_CORE_MV ? floor : CONFIG_AF_MIN_CORE_MV;
    if (mv < min_mv) mv = min_mv;
    while (mv >= min_mv + MV_STEP) {
        uint16_t trial = mv - MV_STEP;
        g_state.tuner.phase = TunerPhase::Measuring;
        note("Trimming: %.0f MHz @ %.0f mV", f, trial);
        apply(f, trial);
        Result r = measure(WARMUP_S / 2, WINDOW_S, MAX_ERR_PCT, WORST_CHIP_PCT);
        g_state.tuner.steps_done++;
        if (r.verdict == Verdict::Aborted) return false;
        peaks(r);
        if (r.verdict != Verdict::Stable || r.ghs < ghs * 0.98f) break;
        mv = trial;
        ghs = r.ghs;
        trimmed = true;
    }
    // The margin goes back only if the voltage came down; otherwise it would put the
    // lock above the point that was measured (and could push it over the power cap).
    if (trimmed) mv = board::clamp_mv(mv + TRIM_MARGIN_MV);
    apply(f, mv);
    return true;
}

// What one chip should hash at the chain clock plus its offset.
static float chip_expected_ghs(uint16_t f, int off) { return (held(f) + off) * (float) asic::SMALL_CORES / 1000.0f; }

// Takes one chip down a step (watch phase), keeping the chain where it is.
static void lower_chip(int chip, const char *why, int min_off = 0)
{
    Settings &cfg = settings::get();
    int8_t off[AF_NUM_ASICS];
    memcpy(off, cfg.chip_off, sizeof(off));
    int next = off[chip] - CHIP_STEP;
    off[chip] = (int8_t) (next < min_off ? min_off : next);
    set_offsets(off);
    settings::save_later();
    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "%s: chip %d to %+d MHz", why, chip + 1, off[chip]);
    ESP_LOGW(TAG, "%s", g_state.tuner.note);
}

// Hottest chip on a multi-chip board with per-chip die sensors that can be derated
// on its own instead of throttling the whole chain, or -1.
static int hot_chip_to_derate(uint16_t f)
{
    const Settings &cfg = settings::get();
    const int n = g_state.chips_detected < AF_NUM_ASICS ? g_state.chips_detected : AF_NUM_ASICS;
    if (!asic::PER_CHIP_CLOCK || board::is_rev7() || n < 2 || g_state.vr_temp > vr_ceiling()) return -1;
    int hc = -1;
    float tmax = -999.0f, tmin = 999.0f;
    for (int i = 0; i < n; i++) {
        if (!g_state.chip_temp_own[i]) continue;
        float t = g_state.chip_temp[i];
        if (t > tmax) {
            tmax = t;
            hc = i;
        }
        if (t < tmin) tmin = t;
    }
    if (hc < 0) return -1;
    if (tmax - tmin < 2.0f && cfg.chip_off[hc] <= 0) return -1;
    int next_off = cfg.chip_off[hc] - CHIP_STEP;
    if (next_off < -48 || held(f) + next_off < AF_MIN_FREQ_MHZ) return -1;
    return hc;
}

// A raised chip hashing below MIN_EFFICIENCY of its own clock over the last window, or -1.
static int slow_raised_chip(uint16_t f)
{
    const Settings &cfg = settings::get();
    for (int i = 0; i < g_state.chips_detected && i < AF_NUM_ASICS; i++)
        if (cfg.chip_off[i] > 0 && miner::window_chip_ghs(i) < MIN_EFFICIENCY * chip_expected_ghs(f, cfg.chip_off[i]))
            return i;
    return -1;
}

// Phase 2b: per-chip clocks. All chips that can go higher step up together; the
// per-chip error counts say which ones held. A chip that fails goes back one step
// and stays there. Returns false if aborted.
static bool tune_chips(uint16_t f, float &ghs)
{
    Settings &cfg = settings::get();
    if (!asic::PER_CHIP_CLOCK || board::is_rev7() || !cfg.chip_tune || cfg.tune_goal == GOAL_EFFICIENCY ||
        g_state.chips_detected < 2)
        return true;
    const int chips = g_state.chips_detected < AF_NUM_ASICS ? g_state.chips_detected : AF_NUM_ASICS;
    const int fmax = gates::max_freq();
    const float t_ceil = chip_ceiling();
    int8_t off[AF_NUM_ASICS];
    memcpy(off, cfg.chip_off, sizeof(off));
    bool frozen[AF_NUM_ASICS] = {};

    for (int round = 0; round < CHIP_MAX_MHZ / CHIP_STEP; round++) {
        bool raised[AF_NUM_ASICS] = {};
        int n = 0;
        for (int i = 0; i < chips; i++) {
            if (frozen[i] || off[i] + CHIP_STEP > CHIP_MAX_MHZ || held(f) + off[i] + CHIP_STEP > fmax) continue;
            if (g_state.chip_temp_own[i] && g_state.chip_temp[i] >= t_ceil - 2.0f) {
                frozen[i] = true;
                continue;
            }
            off[i] += CHIP_STEP;
            raised[i] = true;
            n++;
        }
        if (!n) break;
        g_state.tuner.phase = TunerPhase::Measuring;
        snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Per-chip: %d chip%s up %d MHz", n, n > 1 ? "s" : "",
                 CHIP_STEP);
        ESP_LOGI(TAG, "%s", g_state.tuner.note);
        set_offsets(off);
        Result r = measure(WARMUP_S / 2, WINDOW_S, MAX_ERR_PCT, 100.0f);  // chips are judged one by one below
        peaks(r);
        g_state.tuner.steps_done++;
        bool stop = r.verdict == Verdict::Thermal || r.verdict == Verdict::Power || r.verdict == Verdict::Aborted;
        int failed = 0;
        for (int i = 0; i < chips; i++) {
            if (!raised[i]) continue;
            float e = miner::window_chip_err(i);
            float ghs = miner::window_chip_ghs(i);
            float want = chip_expected_ghs(f, off[i]);
            // a chip over its own limit fails; with the total over its limit, so does
            // any raised chip above the total limit. A chip that drops work without
            // reporting errors fails on its hashrate.
            bool hot_chip = g_state.chip_temp_own[i] && g_state.chip_temp[i] > t_ceil;
            bool bad = stop || hot_chip || e > WORST_CHIP_PCT || ghs < MIN_EFFICIENCY * want ||
                       (r.verdict == Verdict::Errors && e > MAX_ERR_PCT);
            if (bad) {
                off[i] -= CHIP_STEP;
                frozen[i] = true;
                failed++;
            }
            ESP_LOGI(TAG, "chip %d at +%d MHz: %.0f of %.0f GH/s, %.2f%% errors%s", i + 1, off[i] + (bad ? CHIP_STEP : 0),
                     ghs, want, e, bad ? ", back one step" : "");
        }
        if (r.verdict == Verdict::Errors && !failed) {
            // the total failed without any one chip standing out: undo the round
            for (int i = 0; i < chips; i++)
                if (raised[i]) {
                    off[i] -= CHIP_STEP;
                    frozen[i] = true;
                }
            stop = true;
        }
        if (r.verdict == Verdict::Stable && !failed && r.ghs > ghs) ghs = r.ghs;
        if (stop || failed) set_offsets(off);
        if (r.verdict == Verdict::Aborted) {
            settings::save_later();
            return false;
        }
        if (stop) break;
    }
    set_offsets(off);
    settings::save_later();
    char line[8 * AF_NUM_ASICS + 1] = "";
    for (int i = 0; i < chips; i++)
        snprintf(line + strlen(line), sizeof(line) - strlen(line), "%s%+d", i ? " " : "", off[i]);
    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Per-chip offsets: %s MHz", line);
    ESP_LOGI(TAG, "%s", g_state.tuner.note);
    return true;
}

static void tuner_task(void *)
{
    if (settings::get().autotune) {
        g_state.tuner.phase = TunerPhase::WarmUp;
        snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Waiting for hashrate to settle");
    }
    vTaskDelay(pdMS_TO_TICKS(30000));  // let the pool connection and hashrate settle

    while (true) {
        Settings &cfg = settings::get();
        static uint16_t seen_freq = 0;
        if (cfg.freq_mhz != seen_freq) {  // a new manual clock lifts the cap
            if (seen_freq) s_hold = 0;
            seen_freq = cfg.freq_mhz;
        }
        static uint8_t was_pct = 100;
        const uint8_t pct = throttle::pct();
        if (was_pct < 100 && pct == 100) ESP_LOGI(TAG, "throttle off: back to the normal point");
        if (pct < 100) {
            // Quiet hours, solar or heater: the normal clock, cut down, at the
            // voltage it has now (less clock at the same voltage is always stable).
            // When it ends, the branches below put the normal point back.
            if (board::is_powered()) {
                if (asic::offset_total() != 0) {
                    int8_t zero[AF_NUM_ASICS] = {};
                    asic::set_chip_offsets(zero, true);  // keep per-chip offsets off while throttled
                }
                uint16_t normal = cfg.autotune && cfg.tuned_freq ? cfg.tuned_freq : cfg.freq_mhz;
                uint16_t qf = board::clamp_freq(held((uint16_t) (normal * pct / 100)));
                if (board::freq_mhz() != qf) apply(qf, board::core_mv());
                if (pct != was_pct) ESP_LOGI(TAG, "%s: %u%% of the clock, %u MHz", throttle::why(), pct, qf);
                g_state.tuner.phase = cfg.autotune ? TunerPhase::Locked : TunerPhase::Off;
                if (g_state.quiet)
                    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "%s: %u MHz, fans up to %u%%",
                             throttle::why(), qf, quiet::fan_cap_pct());
                else
                    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "%s: %u MHz (%u%%)", throttle::why(), qf, pct);
            }
            was_pct = pct;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        was_pct = 100;
        if (!cfg.autotune) {
            s_sweep_req = false;
            uint16_t want = s_hold && cfg.freq_mhz > s_hold ? s_hold : cfg.freq_mhz;
            g_state.tuner.phase = TunerPhase::Off;
            snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Manual: %u MHz @ %u mV", cfg.freq_mhz, cfg.core_mv);
            if (asic::offset_total() != 0 && board::is_powered()) {
                // a manual clock means every chip at it; the tuned offsets stay saved
                // and come back with auto-tune
                int8_t zero[AF_NUM_ASICS] = {};
                asic::set_chip_offsets(zero, true);
                g_state.expected_ghs = board::freq_mhz() * g_state.chips_detected * (float) asic::SMALL_CORES / 1000.0f;
            }
            if (board::is_powered() && (board::freq_mhz() != board::clamp_freq(want) ||
                                        board::core_mv() != board::clamp_mv(cfg.core_mv))) {
                apply(cfg.freq_mhz, cfg.core_mv);
            }
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        if (!board::is_powered() || !g_state.pool_connected || g_state.status == SysStatus::Fault) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        if (s_sweep_req) {
            s_sweep_req = false;
            s_sweeping = true;
            VfPoint tmp[MAX_VF_POINTS];
            int tmp_n = 0;
            g_state.tuner.phase = TunerPhase::StepUp;
            if (any_offset()) {
                clear_offsets();
                settings::save_later();
            }
            const uint16_t f_lo = board::clamp_freq(0), f_hi = gates::max_freq();
            const uint16_t step = FREQ_STEP * 4;
            uint16_t mv = board::clamp_mv(cfg.core_mv);
            for (uint16_t f = f_lo; f <= f_hi && tmp_n < MAX_VF_POINTS && !s_restart; f += step) {
                if (psu::state().level == psu::Level::Bad) break;
                uint16_t actual_f = board::clamp_freq(held(f));
                note("V/F sweep: %.0f MHz @ %.0f mV", (float) actual_f, (float) mv);
                apply(actual_f, mv);
                Result r = measure(WARMUP_S / 2, WINDOW_S, MAX_ERR_PCT, WORST_CHIP_PCT);
                if (r.verdict == Verdict::Errors && mv + MV_STEP <= gates::max_mv()) {
                    mv += MV_STEP;
                    apply(actual_f, mv);
                    r = measure(WARMUP_S / 2, WINDOW_S, MAX_ERR_PCT, WORST_CHIP_PCT);
                }
                if (r.verdict == Verdict::Aborted) break;
                if (r.verdict == Verdict::Stable && r.ghs > 1.0f && r.pavg > 0.1f && r.err <= 3.0f) {
                    float jth = r.pavg / (r.ghs / 1000.0f);
                    uint16_t actual_mv = board::core_mv();
                    if (tmp_n == 0 || r.ghs > tmp[tmp_n - 1].ghs)
                        tmp[tmp_n++] = {actual_f, actual_mv, r.ghs, r.pavg, jth, r.err};
                }
                if (r.verdict == Verdict::Thermal || r.verdict == Verdict::Power) break;
                if (actual_f < f) break;  // held below f
            }
            s_sweeping = false;
            if (tmp_n > 0) {
                portENTER_CRITICAL(&s_vf_mux);
                memcpy(s_vf, tmp, (size_t) tmp_n * sizeof(VfPoint));
                s_vf_n = tmp_n;
                portEXIT_CRITICAL(&s_vf_mux);
                s_vf_dirty = true;
                int best_i = tmp_n - 1;
                if (cfg.tune_goal == GOAL_EFFICIENCY) {
                    for (int i = 0; i < tmp_n; i++)
                        if (tmp[i].jth < tmp[best_i].jth) best_i = i;
                } else if (cfg.tune_goal == GOAL_POWER_CAP && cfg.power_cap_w > 0) {
                    best_i = 0;
                    for (int i = 0; i < tmp_n; i++)
                        if (tmp[i].watts <= cfg.power_cap_w && tmp[i].ghs > tmp[best_i].ghs) best_i = i;
                }
                apply(tmp[best_i].freq, tmp[best_i].mv);
                lock_point(tmp[best_i].freq, tmp[best_i].mv, tmp[best_i].ghs);
                note("V/F sweep done: %.0f MHz @ %.0f mV", (float) tmp[best_i].freq, (float) tmp[best_i].mv);
                g_state.tuner.phase = TunerPhase::Locked;
            } else {
                note("V/F sweep aborted");
            }
            continue;
        }

        if (s_restart) {
            s_restart = false;
            cfg.tuned_freq = cfg.tuned_mv = 0;
            clear_offsets();
            settings::save_later();
            g_state.tuner = TunerState();
            // A new search climbs; it never jumps above the board's stock point in
            // one step. A start point above it (typed in, or a stale form, #89) put
            // a Naja Duo straight at 1.2 V and over its power limit.
            // The voltage stays where the chips run now: they ran it at a higher clock,
            // and less clock at the same voltage is stable. Dropping to the stock
            // voltage with the clock stopped a chip within seconds on a NerdQaxe++
            // that needs 1200 mV at 600 MHz, and the chain came back short after.
            uint16_t start_mv = cfg.core_mv < AF_STOCK_MV ? cfg.core_mv : AF_STOCK_MV;
            if (board::is_powered() && board::core_mv() > start_mv) start_mv = board::core_mv();
            apply(cfg.freq_mhz < AF_STOCK_FREQ_MHZ ? cfg.freq_mhz : AF_STOCK_FREQ_MHZ, start_mv);
        }

        uint16_t best_f = board::freq_mhz(), best_mv = board::core_mv();
        float best_ghs = 0;
        bool climbed = false;  // this search measured its own lock; a restored one didn't

        if (!cfg.tuned_freq) {
            if (any_offset()) {  // a new search starts with every chip at the chain clock
                clear_offsets();
                settings::save_later();
            }
            g_state.tuner.phase = TunerPhase::WarmUp;
            note("Starting search from %.0f MHz", best_f);
            fresh_readout();
            if (!climb(best_f, best_mv, best_ghs)) continue;
            climbed = true;
            if (best_ghs <= 0) {
                // Nothing was stable, not even the start point: start lower and climb
                // again, rather than locking a point that was never measured.
                uint16_t lower = board::clamp_freq(best_f - 2 * FREQ_STEP);
                if (lower < best_f) {
                    note("Start point unstable, retrying from %.0f MHz", lower);
                    apply(lower, best_mv);
                    continue;
                }
                note("Unstable even at %.0f MHz", best_f);
                lock_point(best_f, best_mv, 0);
                continue;
            }
            apply(best_f, best_mv);
            if (!trim(best_f, best_mv, best_ghs)) continue;
            lock_point(best_f, best_mv, best_ghs);
            if (!tune_chips(best_f, best_ghs)) continue;
            lock_point(best_f, best_mv, best_ghs);
        } else {
            set_offsets(cfg.chip_off);  // back from manual mode: the saved per-chip clocks again
            apply(cfg.tuned_freq, cfg.tuned_mv);
            best_f = held(cfg.tuned_freq);
            best_mv = board::core_mv();
        }

        // Phase 3: watch. Back off one step if the point stops being stable.
        g_state.tuner.phase = TunerPhase::Locked;
        g_state.tuner.best_freq = best_f;
        g_state.tuner.best_mv = best_mv;
        bool pending_lock = false;
        while (!should_abort()) {
            snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Locked %u MHz @ %u mV", best_f, best_mv);
            Result r = measure(0, WATCH_WINDOW_S, WATCH_MAX_ERR_PCT, WATCH_WORST_CHIP_PCT);
            if (r.verdict == Verdict::Aborted) break;
            peaks(r);
            if (r.verdict == Verdict::Stable) {
                if (pending_lock) {
                    lock_point(best_f, best_mv, r.ghs);
                    pending_lock = false;
                }
                if (r.ghs > 0) g_state.tuner.best_ghs = r.ghs;
                int slow = slow_raised_chip(best_f);
                if (slow >= 0) lower_chip(slow, "Slow");
                if (g_state.tuner.wall == TunerWall::Thermal && (cfg.tuner_chip_c > 0 || cfg.tuner_vr_c > 0) &&
                    r.tmax <= chip_ceiling() - 3.0f && r.vrmax <= vr_ceiling() - 3.0f &&
                    r.pmax <= power_ceiling() * 0.95f) {
                    uint16_t next_f = board::clamp_freq(held(best_f + FREQ_STEP));
                    if (next_f > best_f) {
                        best_f = next_f;
                        snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Cool headroom: stepping up to %u MHz",
                                 best_f);
                        ESP_LOGI(TAG, "%s", g_state.tuner.note);
                        apply(best_f, best_mv);
                        pending_lock = true;  // persist only after it proves stable over a watch window
                    }
                }
                continue;
            }
            pending_lock = false;
            int wc = -1;
            miner::window_worst_chip_err(&wc);
            if (r.verdict == Verdict::Errors && wc >= 0 && wc < AF_NUM_ASICS && cfg.chip_off[wc] > 0) {
                lower_chip(wc, "Drift");  // a raised chip is the likely cause: not the chain
                continue;
            }
            if (r.verdict == Verdict::Thermal) {
                int hc = hot_chip_to_derate(best_f);
                if (hc >= 0) {
                    lower_chip(hc, "Hot", -48);
                    continue;
                }
            }
            g_state.tuner.phase = TunerPhase::Backoff;
            if (climbed || r.verdict == Verdict::Thermal) wall(verdict_wall(r.verdict), best_f, best_mv, true);  // the lock itself failed: that is the wall now
            best_f = board::clamp_freq(best_f - FREQ_STEP);
            snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Drift (%s): backing off to %u MHz",
                     verdict_text(r.verdict), best_f);
            ESP_LOGW(TAG, "%s", g_state.tuner.note);
            apply(best_f, best_mv);
            lock_point(best_f, best_mv, r.ghs);
            g_state.tuner.phase = TunerPhase::Locked;
        }
    }
}

namespace tuner {
void start()
{
    load_profile();
    if (xTaskCreateWithCaps(tuner_task, "tuner", 4096, NULL, 4, NULL, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGE(TAG, "could not start tuner task");
}
void restart()
{
    s_hold = 0;
    s_restart = true;
}
void start_sweep()
{
    s_sweep_req = true;
}
void flush_profile()
{
    if (!s_vf_dirty) return;
    s_vf_dirty = false;
    VfPoint snap[MAX_VF_POINTS];
    int n = 0;
    portENTER_CRITICAL(&s_vf_mux);
    n = s_vf_n;
    memcpy(snap, s_vf, (size_t) n * sizeof(VfPoint));
    portEXIT_CRITICAL(&s_vf_mux);
    nvs_handle_t h;
    if (nvs_open("axeforge", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "vfprof", snap, (size_t) n * sizeof(VfPoint));
    nvs_commit(h);
    nvs_close(h);
}
cJSON *profile_json()
{
    VfPoint snap[MAX_VF_POINTS];
    int n = 0;
    portENTER_CRITICAL(&s_vf_mux);
    n = s_vf_n;
    memcpy(snap, s_vf, (size_t) n * sizeof(VfPoint));
    portEXIT_CRITICAL(&s_vf_mux);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "sweeping", s_sweeping || s_sweep_req);
    cJSON *arr = cJSON_AddArrayToObject(r, "points");
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "freq", snap[i].freq);
        cJSON_AddNumberToObject(o, "mv", snap[i].mv);
        cJSON_AddNumberToObject(o, "ghs", roundf(snap[i].ghs * 10.0f) / 10.0f);
        cJSON_AddNumberToObject(o, "watts", roundf(snap[i].watts * 10.0f) / 10.0f);
        cJSON_AddNumberToObject(o, "jth", roundf(snap[i].jth * 10.0f) / 10.0f);
        cJSON_AddNumberToObject(o, "err", roundf(snap[i].err_pct * 100.0f) / 100.0f);
        cJSON_AddItemToArray(arr, o);
    }
    return r;
}
bool best_for_watts(float max_w, uint16_t &freq, uint16_t &mv)
{
    VfPoint snap[MAX_VF_POINTS];
    int n = 0;
    portENTER_CRITICAL(&s_vf_mux);
    n = s_vf_n;
    memcpy(snap, s_vf, (size_t) n * sizeof(VfPoint));
    portEXIT_CRITICAL(&s_vf_mux);
    int best = -1;
    for (int i = 0; i < n; i++) {
        if (snap[i].watts <= max_w && (best < 0 || snap[i].ghs > snap[best].ghs))
            best = i;
    }
    if (best < 0) return false;
    freq = snap[best].freq;
    mv = snap[best].mv;
    return true;
}

void hold(uint16_t mhz)
{
    s_hold = mhz;
    ESP_LOGW(TAG, "holding at or below %u MHz after a fault", mhz);
}
}
