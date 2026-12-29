#include "netpoller.h"

#include <limits.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

static const char *TAG = "netpoller";

namespace {

struct Job {
    const char *name;
    netpoller::StepFn fn;
    int64_t next_ms;
};

constexpr int MAX_JOBS = 16;
Job s_jobs[MAX_JOBS];
int s_n = 0;
uint32_t s_pending = 0;
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
TaskHandle_t s_task = nullptr;

int64_t now_ms() { return esp_timer_get_time() / 1000; }

void poller_task(void *)
{
    while (true) {
        int64_t now = now_ms();
        int64_t soonest = INT64_MAX;
        bool ran_any = false;

        int n;
        portENTER_CRITICAL(&s_mux);
        n = s_n;
        portEXIT_CRITICAL(&s_mux);

        for (int i = 0; i < n; i++) {
            const uint32_t bit = 1u << i;
            bool woken = false;
            int64_t due;
            netpoller::StepFn fn;

            portENTER_CRITICAL(&s_mux);
            if (s_pending & bit) {
                s_pending &= ~bit;
                woken = true;
            }
            due = s_jobs[i].next_ms;
            fn = s_jobs[i].fn;
            portEXIT_CRITICAL(&s_mux);

            now = now_ms();
            if (woken || now >= due) {
                uint32_t wait_ms = fn(woken);
                int64_t next = (wait_ms == netpoller::SLEEP_FOREVER) ? INT64_MAX : now_ms() + (int64_t) wait_ms;
                portENTER_CRITICAL(&s_mux);
                s_jobs[i].next_ms = next;
                portEXIT_CRITICAL(&s_mux);
                ran_any = true;
                if (next < soonest) soonest = next;
            } else if (due < soonest) {
                soonest = due;
            }
        }

        // If any wake arrived while we were running jobs, loop immediately
        uint32_t pend;
        portENTER_CRITICAL(&s_mux);
        pend = s_pending;
        portEXIT_CRITICAL(&s_mux);
        if (pend) continue;

        TickType_t wait_ticks;
        if (soonest == INT64_MAX) {
            wait_ticks = pdMS_TO_TICKS(10000);
        } else {
            int64_t diff = soonest - now_ms();
            if (diff <= 0) {
                if (!ran_any) vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            if (diff > 10000) diff = 10000;
            wait_ticks = pdMS_TO_TICKS((uint32_t) diff);
            if (wait_ticks == 0) wait_ticks = 1;
        }
        ulTaskNotifyTake(pdTRUE, wait_ticks);
    }
}

} // namespace

namespace netpoller {

int add(const char *name, StepFn fn, uint32_t initial_delay_ms)
{
    if (!fn) return -1;
    int id = -1;
    int64_t next = (initial_delay_ms == SLEEP_FOREVER) ? INT64_MAX : now_ms() + (int64_t) initial_delay_ms;
    portENTER_CRITICAL(&s_mux);
    if (s_n < MAX_JOBS) {
        id = s_n++;
        s_jobs[id] = {name, fn, next};
        if (initial_delay_ms == 0) s_pending |= (1u << id);
    }
    portEXIT_CRITICAL(&s_mux);
    if (id < 0) {
        ESP_LOGW(TAG, "job table full (%d), could not add %s", MAX_JOBS, name ? name : "?");
        return -1;
    }
    if (s_task && initial_delay_ms == 0) xTaskNotifyGive(s_task);
    return id;
}

void wake(int id)
{
    if (id < 0 || id >= MAX_JOBS) return;
    portENTER_CRITICAL(&s_mux);
    s_pending |= (1u << id);
    portEXIT_CRITICAL(&s_mux);
    if (s_task) xTaskNotifyGive(s_task);
}

void start()
{
    if (s_task) return;
    // PSRAM stack: pure HTTP/HTTPS/JSON clients, never SPI flash writes
    if (xTaskCreatePinnedToCoreWithCaps(poller_task, "netpoller", 10240, NULL, 3, &s_task, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        xTaskCreatePinnedToCore(poller_task, "netpoller", 10240, NULL, 3, &s_task, 0);
}

} // namespace netpoller
