#include "sched.h"

#include <string.h>
#include <time.h>
#include "core/boost.h"
#include "core/settings.h"
#include "net/weather.h"

namespace sched {

char now()
{
    const Settings &c = settings::get();
    if (!c.sched_on || strlen(c.sched) != 168 || boost::active()) return 'n';
    struct tm t;
    if (!weather::local_time(&t)) return 'n';  // no clock yet: mine as usual
    const int day = (t.tm_wday + 6) % 7;     // tm_wday 0 is Sunday; Monday first here
    const char v = c.sched[day * 24 + t.tm_hour];
    return v == 'e' || v == 'o' ? v : 'n';
}

uint8_t clock_pct()
{
    if (now() != 'e') return 100;
    const uint8_t p = settings::get().sched_eco_pct;
    return p < 30 ? 30 : p > 100 ? 100 : p;
}

bool want_pause() { return now() == 'o'; }

}
