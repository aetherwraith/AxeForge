#include "boost.h"

#include "esp_log.h"
#include "core/state.h"

static const char *TAG = "boost";
static volatile uint32_t s_until = 0;  // uptime

namespace boost {

void start(int hours)
{
    if (hours > 12) hours = 12;
    s_until = hours > 0 ? g_state.uptime_s + hours * 3600 : 0;
    if (hours > 0) ESP_LOGW(TAG, "full power for %d h", hours);
    else ESP_LOGW(TAG, "off");
}

bool active() { return s_until > g_state.uptime_s; }
uint32_t remaining_s()
{
    uint32_t u = s_until, now = g_state.uptime_s;
    return u > now ? u - now : 0;
}

}
