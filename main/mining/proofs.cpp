#include "proofs.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"

#include "core/settings.h"
#include "core/state.h"

static const char *TAG = "proofs";

namespace {

constexpr uint32_t PROOF_MAGIC = 0x41465056u;  // "AFPV"
constexpr int MAX_PROOFS = 3;

struct Entry {
    uint32_t magic;
    uint32_t time_s;
    uint32_t height;
    uint32_t nonce;
    uint32_t version;
    uint32_t ntime;
    uint32_t nbits;
    double diff;
    uint8_t pool;
    int8_t chip;
    uint8_t is_block;
    uint8_t pad;
    uint8_t header[80];
    uint8_t hash_be[32];
    char job_id[40];
    char en2[33];
    char host[48];
};

EXT_RAM_BSS_ATTR Entry s_entries[MAX_PROOFS];
int s_n = 0;
volatile bool s_dirty = false;
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

bool ranks_higher(const Entry &a, const Entry &b)
{
    if (a.is_block != b.is_block) return a.is_block > b.is_block;
    return a.diff > b.diff;
}

} // namespace

namespace proofs {

void load()
{
    nvs_handle_t h;
    if (nvs_open("axeforge", NVS_READONLY, &h) != ESP_OK) return;
    Entry tmp[MAX_PROOFS];
    size_t sz = sizeof(tmp);
    if (nvs_get_blob(h, "proofs", tmp, &sz) == ESP_OK && sz > 0 && sz <= sizeof(tmp) && sz % sizeof(Entry) == 0) {
        int count = (int) (sz / sizeof(Entry));
        int valid = 0;
        for (int i = 0; i < count; i++) {
            if (tmp[i].magic == PROOF_MAGIC) s_entries[valid++] = tmp[i];
        }
        s_n = valid;
    }
    nvs_close(h);
}

void flush()
{
    if (!s_dirty) return;
    Entry snap[MAX_PROOFS];
    int n = 0;
    portENTER_CRITICAL(&s_mux);
    s_dirty = false;
    n = s_n;
    for (int i = 0; i < n; i++) snap[i] = s_entries[i];
    portEXIT_CRITICAL(&s_mux);

    nvs_handle_t h;
    if (nvs_open("axeforge", NVS_READWRITE, &h) != ESP_OK) return;
    if (n > 0) {
        esp_err_t e = nvs_set_blob(h, "proofs", snap, (size_t) n * sizeof(Entry));
        if (e == ESP_OK) nvs_commit(h);
        else ESP_LOGW(TAG, "proof vault write failed: %s", esp_err_to_name(e));
    }
    nvs_close(h);
}

void record(const Work &w, uint32_t nonce, uint32_t version, const uint8_t hash_le[32], double diff,
            bool is_block, int chip, uint32_t height)
{
    if (diff < 1.0) return;
    Entry e = {};
    e.magic = PROOF_MAGIC;
    time_t now = time(nullptr);
    e.time_s = now > 1700000000 ? (uint32_t) now : 0;
    e.height = height;
    e.nonce = nonce;
    e.version = version;
    e.ntime = w.ntime;
    e.nbits = w.nbits;
    e.diff = diff;
    e.pool = (uint8_t) w.pool;
    e.chip = (int8_t) chip;
    e.is_block = is_block ? 1 : 0;
    build_header(w, nonce, version, e.header);
    for (int i = 0; i < 32; i++) e.hash_be[i] = hash_le[31 - i];
    snprintf(e.job_id, sizeof(e.job_id), "%s", w.job_id);
    snprintf(e.en2, sizeof(e.en2), "%s", w.extranonce2);
    if (w.pool >= 0 && w.pool < AF_MAX_POOLS)
        snprintf(e.host, sizeof(e.host), "%s", settings::get().pools[w.pool].url);

    bool stored = false;
    portENTER_CRITICAL(&s_mux);
    // Avoid duplicating identical header
    bool dup = false;
    for (int i = 0; i < s_n; i++) {
        if (memcmp(s_entries[i].header, e.header, 80) == 0) {
            dup = true;
            break;
        }
    }
    if (!dup) {
        int pos = s_n;
        while (pos > 0 && ranks_higher(e, s_entries[pos - 1])) pos--;
        if (pos < MAX_PROOFS) {
            if (s_n < MAX_PROOFS) s_n++;
            for (int i = s_n - 1; i > pos; i--) s_entries[i] = s_entries[i - 1];
            s_entries[pos] = e;
            s_dirty = true;
            stored = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);

    if (stored)
        ESP_LOGI(TAG, "vaulted %s proof: diff %.0f height %lu pool %d", is_block ? "BLOCK" : "best-share",
                 diff, (unsigned long) height, w.pool + 1);
}

cJSON *json()
{
    Entry snap[MAX_PROOFS];
    int n = 0;
    portENTER_CRITICAL(&s_mux);
    n = s_n;
    for (int i = 0; i < n; i++) snap[i] = s_entries[i];
    portEXIT_CRITICAL(&s_mux);

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        const Entry &e = snap[i];
        cJSON *o = cJSON_CreateObject();
        char hdr_hex[161], hash_hex[65];
        work::bin2hex(e.header, 80, hdr_hex);
        work::bin2hex(e.hash_be, 32, hash_hex);
        cJSON_AddBoolToObject(o, "isBlock", e.is_block != 0);
        cJSON_AddNumberToObject(o, "diff", e.diff);
        cJSON_AddNumberToObject(o, "height", e.height);
        cJSON_AddNumberToObject(o, "time", e.time_s);
        cJSON_AddNumberToObject(o, "pool", e.pool);
        cJSON_AddStringToObject(o, "host", e.host);
        cJSON_AddNumberToObject(o, "chip", e.chip);
        cJSON_AddStringToObject(o, "jobId", e.job_id);
        cJSON_AddStringToObject(o, "en2", e.en2);
        cJSON_AddStringToObject(o, "hash", hash_hex);
        cJSON_AddStringToObject(o, "headerHex", hdr_hex);
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

} // namespace proofs
