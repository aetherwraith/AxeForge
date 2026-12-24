#include "crashlog.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_cpu_utils.h"
#include "esp_debug_helpers.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_private/panic_internal.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "nvs.h"
#include "xtensa_context.h"

#include "core/state.h"

static const char *TAG = "crash";

#define NOTE_MAGIC 0x43525331
#define START_S 120    // a crash this soon after boot counts as a start-up crash
#define SAFE_AFTER 3
#define BT_DEPTH 14

struct Note {
    uint32_t magic;
    uint32_t up_s;
    uint32_t pc;
    uint32_t addr;      // the bad address, for a load or store fault
    uint32_t t;         // unix time, 0 without a clock
    uint32_t internal;  // internal RAM left when it happened
    uint32_t bt[BT_DEPTH];
    char task[16];
    char reason[96];
    char version[24];
    char elf[17];       // which build: addr2line needs the matching .elf
};
static RTC_NOINIT_ATTR Note s_note;  // written by the panic handler
static RTC_NOINIT_ATTR struct {
    uint32_t magic, count;
} s_loop;

static Note s_last;                  // the last crash on record
static char s_summary[56] = "";
static bool s_safe = false;
static volatile uint32_t s_free_internal = 0;  // cached outside the panic handler (no heap locks in panic)

extern "C" void __real_esp_panic_handler(panic_info_t *info);
extern "C" void __wrap_esp_panic_handler(panic_info_t *info);

// Runs in the panic handler: no locks, no heap, no logging.
extern "C" void __wrap_esp_panic_handler(panic_info_t *info)
{
    static bool s_in = false;
    if (!s_in && info && info->frame) {  // a crash in here must not come back here
        s_in = true;
        Note &n = s_note;
        n.magic = 0;
        memset(&n, 0, sizeof(n));
        const XtExcFrame *f = (const XtExcFrame *) info->frame;
        n.up_s = (uint32_t) (esp_timer_get_time() / 1000000);
        n.pc = (uint32_t) f->pc;
        n.addr = (uint32_t) f->excvaddr;
        n.internal = s_free_internal;
        const char *why = g_panic_abort && g_panic_abort_details ? g_panic_abort_details : info->reason;
        if (why) strncpy(n.reason, why, sizeof(n.reason) - 1);
        TaskHandle_t t = xTaskGetCurrentTaskHandleForCore(info->core);
        if (t && esp_ptr_byte_accessible(t)) strncpy(n.task, pcTaskGetName(t), sizeof(n.task) - 1);
        esp_backtrace_frame_t b = {};
        b.pc = (uint32_t) f->pc;
        b.sp = (uint32_t) f->a1;
        b.next_pc = (uint32_t) f->a0;
        b.exc_frame = f;
        for (int i = 0; i < BT_DEPTH; i++) {
            n.bt[i] = esp_cpu_process_stack_pc(b.pc);
            if (!esp_stack_ptr_is_sane(b.sp) || !b.next_pc) break;
            if (!esp_backtrace_get_next_frame(&b)) break;
        }
        n.magic = NOTE_MAGIC;
    }
    __real_esp_panic_handler(info);
}

namespace crashlog {

void boot(esp_reset_reason_t rr)
{
    const bool crash = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT;
    const bool noted = crash && s_note.magic == NOTE_MAGIC;
    if (s_loop.magic != NOTE_MAGIC || !crash) {
        s_loop.magic = NOTE_MAGIC;
        s_loop.count = 0;
    }
    nvs_handle_t h;
    if (noted) {
        s_last = s_note;
        s_last.task[sizeof(s_last.task) - 1] = s_last.reason[sizeof(s_last.reason) - 1] = 0;
        snprintf(s_last.version, sizeof(s_last.version), "%s", esp_app_get_description()->version);
        esp_app_get_elf_sha256(s_last.elf, sizeof(s_last.elf));
        const time_t now = time(nullptr);
        s_last.t = now > 1700000000 ? (uint32_t) now : 0;
        if (nvs_open("af_boot", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_blob(h, "crash", &s_last, sizeof(s_last));
            nvs_commit(h);
            nvs_close(h);
        }
        snprintf(s_summary, sizeof(s_summary), "in %s after %lu s", s_last.task[0] ? s_last.task : "?", (unsigned long) s_last.up_s);
        ESP_LOGE(TAG, "last run crashed %s: %s, pc 0x%08lx, %lu bytes of internal RAM free", s_summary, s_last.reason,
                 (unsigned long) s_last.pc, (unsigned long) s_last.internal);
    } else if (nvs_open("af_boot", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(s_last);
        if (nvs_get_blob(h, "crash", &s_last, &n) != ESP_OK || n != sizeof(s_last) || s_last.magic != NOTE_MAGIC)
            memset(&s_last, 0, sizeof(s_last));
        nvs_close(h);
    }
    if (crash) {
        // a late crash is a new story, not one more turn of a start-up loop
        if (noted && s_note.up_s >= START_S) s_loop.count = 0;
        s_loop.count++;
        if (s_loop.count >= SAFE_AFTER) {
            s_safe = true;
            ESP_LOGE(TAG, "%lu crashes in a row at start-up: safe mode", (unsigned long) s_loop.count);
        }
    }
    s_note.magic = 0;
}

void tick()
{
    s_free_internal = (uint32_t) heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (s_loop.count && g_state.uptime_s >= START_S) s_loop.count = 0;  // this start went well
}

bool safe_mode() { return s_safe; }
const char *summary() { return s_summary; }

cJSON *json()
{
    cJSON *r = cJSON_CreateObject();
    if (s_last.magic != NOTE_MAGIC) return r;
    char hex[12], bt[BT_DEPTH * 11 + 1] = "";
    cJSON_AddNumberToObject(r, "t", s_last.t);
    cJSON_AddNumberToObject(r, "up", s_last.up_s);
    cJSON_AddStringToObject(r, "task", s_last.task);
    cJSON_AddStringToObject(r, "reason", s_last.reason);
    snprintf(hex, sizeof(hex), "0x%08lx", (unsigned long) s_last.pc);
    cJSON_AddStringToObject(r, "pc", hex);
    snprintf(hex, sizeof(hex), "0x%08lx", (unsigned long) s_last.addr);
    cJSON_AddStringToObject(r, "addr", hex);
    size_t n = 0;
    for (int i = 0; i < BT_DEPTH && s_last.bt[i] && n < sizeof(bt) - 1; i++) {
        int w = snprintf(bt + n, sizeof(bt) - n, "%s0x%08lx", i ? " " : "", (unsigned long) s_last.bt[i]);
        if (w > 0) n += (size_t) w < sizeof(bt) - n ? (size_t) w : sizeof(bt) - 1 - n;
    }
    cJSON_AddStringToObject(r, "backtrace", bt);
    cJSON_AddNumberToObject(r, "freeInternal", s_last.internal);
    cJSON_AddStringToObject(r, "version", s_last.version);
    cJSON_AddStringToObject(r, "elf", s_last.elf);
    return r;
}

}
