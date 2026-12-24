#pragma once
#include <stdint.h>
#include "cJSON.h"
#include "esp_system.h"

// What crashed, kept over the restart. The panic handler is wrapped (see
// main/CMakeLists.txt): it notes the task, the reason and the call stack in RTC
// memory, which survives everything but a power cut, and the next boot stores it
// in flash for the web page and the support file. No USB cable needed.
//
// It also counts crashes that come within START_S of booting. After SAFE_AFTER of
// them in a row the miner starts in safe mode: Ethernet (when Wi-Fi is saved) and
// the extras stay off, so it can be reached and updated instead of looping.
namespace crashlog {
void boot(esp_reset_reason_t rr);  // after nvs_flash_init
void tick();                       // monitor, once a second
bool safe_mode();
const char *summary();             // "abort in w5500_tsk after 6 s", "" when this boot didn't follow a crash
cJSON *json();                     // the last crash on record, {} when there is none
}
