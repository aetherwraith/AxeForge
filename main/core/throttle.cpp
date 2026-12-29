#include "throttle.h"

#include "freertos/FreeRTOS.h"
#include "core/boost.h"
#include "core/quiet.h"
#include "core/sched.h"
#include "core/settings.h"
#include "core/state.h"
#include "hw/purifier.h"
#include "net/price.h"
#include "net/solar.h"
#include "net/swarm.h"

namespace throttle {

uint8_t heater_pct()
{
    const Settings &c = settings::get();
    const WeatherState &w = g_state.weather;
    // no weather, or none for 3 hours: full power, as without heater mode
    if (!c.heater_on || !w.valid || g_state.uptime_s - w.updated_s > 3 * 3600) return 100;
    const uint8_t eco = c.heater_eco_pct < 30 ? 30 : c.heater_eco_pct > 100 ? 100 : c.heater_eco_pct;
    const float cold = c.heater_cold_c, warm = c.heater_warm_c;
    if (warm <= cold || w.temp <= cold) return 100;
    if (w.temp >= warm) return eco;
    // in between: from full at `cold` down to `eco` at `warm`
    return (uint8_t) (100 - (100 - eco) * (w.temp - cold) / (warm - cold));
}

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static const char *s_why = "";

uint8_t pct()
{
    if (boost::active()) {
        portENTER_CRITICAL(&s_mux);
        s_why = "";
        portEXIT_CRITICAL(&s_mux);
        return 100;
    }
    uint8_t best = 100;
    const char *why = "";
    if (quiet::active()) {
        uint8_t q = settings::get().quiet_clock_pct;
        q = q < 50 ? 50 : q > 100 ? 100 : q;
        if (q < best) best = q, why = "Quiet hours";
    }
    const uint8_t s = solar::clock_pct();
    if (s < best) best = s, why = "Solar";
    const uint8_t h = heater_pct();
    if (h < best) best = h, why = "Heater";
    const uint8_t f = swarm::fleet_clock_pct();
    if (f < best) best = f, why = "Fleet";
    const uint8_t w = sched::clock_pct();
    if (w < best) best = w, why = "Schedule";
    portENTER_CRITICAL(&s_mux);
    s_why = why;
    portEXIT_CRITICAL(&s_mux);
    return best;
}

const char *why()
{
    portENTER_CRITICAL(&s_mux);
    const char *w = s_why;
    portEXIT_CRITICAL(&s_mux);
    return w;
}

bool want_pause(const char **reason)
{
    if (purifier::want_off()) {
        if (reason) *reason = "purifier";
        return true;
    }
    if (boost::active()) {
        if (reason) *reason = "";
        return false;
    }
    if (price::want_pause()) {
        if (reason) *reason = "price";
        return true;
    }
    if (solar::want_pause()) {
        if (reason) *reason = "solar";
        return true;
    }
    if (sched::want_pause()) {
        if (reason) *reason = "schedule";
        return true;
    }
    if (reason) *reason = "";
    return false;
}

}
