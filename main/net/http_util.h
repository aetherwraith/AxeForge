#pragma once
#include <stddef.h>
#include <string.h>

namespace http {
// GET over HTTP(S) with the built-in CA bundle. Returns a NUL-terminated heap
// buffer (caller frees) or NULL on failure/non-200. `quiet` skips the warning
// log, for callers that expect misses (swarm polling of offline miners). `bearer`
// is sent as the Authorization header (Home Assistant).
char *get(const char *url, size_t max_len, int timeout_ms = 8000, bool quiet = false, const char *bearer = nullptr);
// POST with X-AxeForge: 1 header. Returns HTTP status code or -1 on error.
int post(const char *url, const char *body, size_t len, const char *ctype = "application/json",
         int timeout_ms = 8000, bool quiet = false);
inline int post_axeforge(const char *url, const char *body, int timeout_ms = 5000)
{
    return post(url, body ? body : "", body ? strlen(body) : 0, "application/json", timeout_ms, true);
}
// Keep-alive GET session for sequential requests to the same host.
class Session {
  public:
    ~Session();
    void reset();
    char *get(const char *url, size_t max_len, int timeout_ms = 8000, bool quiet = false, const char *bearer = nullptr);
  private:
    void *m_h = nullptr;
};
// Idempotent mDNS init + _http._tcp service registration.
void ensure_mdns(const char *hostname);
}
