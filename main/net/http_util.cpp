#include "http_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "mdns.h"

static const char *TAG = "http";
static portMUX_TYPE s_mdns_mux = portMUX_INITIALIZER_UNLOCKED;

namespace http {

static esp_http_client_handle_t init_client(const char *url, int timeout_ms, bool keep_alive)
{
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms = timeout_ms;
    cfg.buffer_size = 2048;
    cfg.keep_alive_enable = keep_alive;
    return esp_http_client_init(&cfg);
}

static char *read_resp(esp_http_client_handle_t c, const char *url, size_t max_len, bool quiet)
{
    if (esp_http_client_fetch_headers(c) < 0) {
        if (!quiet) ESP_LOGW(TAG, "header read failed for %.*s", (int) strcspn(url, "?"), url);
        return NULL;
    }
    int status = esp_http_client_get_status_code(c);
    char *buf = NULL;
    if (status == 200) {
        int64_t cl = esp_http_client_get_content_length(c);
        size_t alloc_len = (cl > 0 && (size_t) cl + 1 < max_len) ? (size_t) cl + 1 : max_len;
        buf = (char *) heap_caps_malloc(alloc_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!buf) buf = (char *) malloc(alloc_len);
        size_t total = 0;
        int n = 0;
        while (buf && total < alloc_len - 1 && (n = esp_http_client_read(c, buf + total, alloc_len - 1 - total)) > 0)
            total += n;
        if (buf && n < 0) {
            free(buf);
            buf = NULL;
        } else if (buf) {
            buf[total] = 0;
        }
        if (total == alloc_len - 1) esp_http_client_flush_response(c, NULL);
    } else if (!quiet) {
        ESP_LOGW(TAG, "HTTP %d for %.*s", status, (int) strcspn(url, "?"), url);
    }
    return buf;
}

char *get(const char *url, size_t max_len, int timeout_ms, bool quiet, const char *bearer)
{
    esp_http_client_handle_t c = init_client(url, timeout_ms, false);
    if (!c) {  // the URL did not parse or has no host
        if (!quiet) ESP_LOGW(TAG, "invalid URL: %s", url);
        return NULL;
    }
    esp_http_client_set_header(c, "Accept-Encoding", "identity");
    if (bearer && bearer[0]) {
        char auth[240];
        snprintf(auth, sizeof(auth), "Bearer %s", bearer);
        esp_http_client_set_header(c, "Authorization", auth);  // copied
    }
    char *buf = NULL;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        buf = read_resp(c, url, max_len, quiet);
    } else {
        if (!quiet) ESP_LOGW(TAG, "request failed: %.*s", (int) strcspn(url, "?"), url);
    }
    esp_http_client_cleanup(c);
    return buf;
}

int post(const char *url, const char *body, size_t len, const char *ctype, int timeout_ms, bool quiet)
{
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms = timeout_ms;
    cfg.buffer_size = 2048;
    cfg.method = HTTP_METHOD_POST;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        if (!quiet) ESP_LOGW(TAG, "invalid URL: %s", url);
        return -1;
    }
    if (ctype) esp_http_client_set_header(c, "Content-Type", ctype);
    esp_http_client_set_header(c, "X-AxeForge", "1");
    int status = -1;
    if (esp_http_client_open(c, (int) len) == ESP_OK) {
        size_t off = 0;
        bool ok = true;
        while (off < len) {
            size_t chunk = len - off;
            if (chunk > 4096) chunk = 4096;
            int w = esp_http_client_write(c, body + off, (int) chunk);
            if (w <= 0) {
                ok = false;
                break;
            }
            off += (size_t) w;
        }
        if (ok) {
            if (esp_http_client_fetch_headers(c) >= 0)
                status = esp_http_client_get_status_code(c);
        }
    } else if (!quiet) {
        ESP_LOGW(TAG, "POST failed: %.*s", (int) strcspn(url, "?"), url);
    }
    esp_http_client_cleanup(c);
    return status;
}

Session::~Session() { reset(); }

void Session::reset()
{
    if (m_h) {
        esp_http_client_cleanup((esp_http_client_handle_t) m_h);
        m_h = nullptr;
    }
}

char *Session::get(const char *url, size_t max_len, int timeout_ms, bool quiet, const char *bearer)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        const bool reused = (m_h != nullptr);
        esp_http_client_handle_t c = (esp_http_client_handle_t) m_h;
        if (!c) {
            c = init_client(url, timeout_ms, true);
            if (!c) {
                if (!quiet) ESP_LOGW(TAG, "invalid URL: %s", url);
                return NULL;
            }
            esp_http_client_set_header(c, "Accept-Encoding", "identity");
            if (bearer && bearer[0]) {
                char auth[240];
                snprintf(auth, sizeof(auth), "Bearer %s", bearer);
                esp_http_client_set_header(c, "Authorization", auth);
            }
            m_h = c;
        } else {
            if (esp_http_client_set_url(c, url) != ESP_OK) {
                reset();
                if (!quiet) ESP_LOGW(TAG, "invalid URL: %s", url);
                return NULL;
            }
            esp_http_client_set_timeout_ms(c, timeout_ms);
            if (bearer && bearer[0]) {
                char auth[240];
                snprintf(auth, sizeof(auth), "Bearer %s", bearer);
                esp_http_client_set_header(c, "Authorization", auth);
            } else {
                esp_http_client_delete_header(c, "Authorization");
            }
        }
        if (esp_http_client_open(c, 0) == ESP_OK) {
            char *buf = read_resp(c, url, max_len, quiet);
            if (buf) return buf;
            reset();  // non-200 or read/EOF error: drop socket and retry if reused
            if (!reused) return NULL;
            continue;
        }
        reset();
        if (!reused) break;  // fresh connection failed: don't retry
    }
    if (!quiet) ESP_LOGW(TAG, "request failed: %.*s", (int) strcspn(url, "?"), url);
    return NULL;
}

void ensure_mdns(const char *hostname)
{
    static bool s_started = false;
    if (!hostname || !hostname[0]) return;
    portENTER_CRITICAL(&s_mdns_mux);
    bool already = s_started;
    if (!already) s_started = true;
    portEXIT_CRITICAL(&s_mdns_mux);
    if (already) return;
    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(hostname);
        mdns_instance_name_set(hostname);
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    } else {
        portENTER_CRITICAL(&s_mdns_mux);
        s_started = false;
        portEXIT_CRITICAL(&s_mdns_mux);
    }
}
} // namespace http
