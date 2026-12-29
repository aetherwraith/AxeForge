#include "events.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "events";

namespace {
struct Sub {
    uint32_t mask;
    events::SettingsFn fn;
};
constexpr int MAX_SUBS = 16;
Sub s_subs[MAX_SUBS];
int s_n = 0;
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
}

namespace events {

void on_settings(uint32_t mask, SettingsFn fn)
{
    if (!mask || !fn) return;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < s_n; i++) {
        if (s_subs[i].fn == fn) {
            s_subs[i].mask |= mask;
            portEXIT_CRITICAL(&s_mux);
            return;
        }
    }
    if (s_n < MAX_SUBS) {
        s_subs[s_n++] = {mask, fn};
    } else {
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGW(TAG, "subscriber table full (%d)", MAX_SUBS);
        return;
    }
    portEXIT_CRITICAL(&s_mux);
}

void publish_settings(uint32_t changed_mask)
{
    if (!changed_mask) return;
    Sub snap[MAX_SUBS];
    int n = 0;
    portENTER_CRITICAL(&s_mux);
    n = s_n;
    for (int i = 0; i < n; i++) snap[i] = s_subs[i];
    portEXIT_CRITICAL(&s_mux);
    for (int i = 0; i < n; i++) {
        if (snap[i].mask & changed_mask) snap[i].fn(changed_mask);
    }
}

} // namespace events
