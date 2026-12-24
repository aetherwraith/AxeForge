#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// Pure C++ network helpers with no ESP-IDF/lwIP dependencies (host-testable).
namespace net_util {

// Strict decimal dotted-quad IPv4 parser. Rejects leading zeros ("010.x"),
// shorthand ("1.2"), hex, whitespace, and 0.0.0.0.
// Writes network-byte-order IPv4 to *out_net (matching lwIP ip4_addr_t::addr) if non-null.
inline bool parse_ipv4(const char *s, uint32_t *out_net = nullptr, uint32_t *out_host = nullptr)
{
    if (!s || !*s) return false;
    uint8_t b[4] = {};
    const char *p = s;
    for (int i = 0; i < 4; i++) {
        if (*p < '0' || *p > '9') return false;
        if (*p == '0' && p[1] >= '0' && p[1] <= '9') return false;  // reject octal / leading zero
        int v = 0, digits = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p++ - '0');
            if (++digits > 3 || v > 255) return false;
        }
        b[i] = (uint8_t) v;
        if (i < 3) {
            if (*p != '.') return false;
            p++;
        }
    }
    if (*p != '\0') return false;
    uint32_t host = ((uint32_t) b[0] << 24) | ((uint32_t) b[1] << 16) | ((uint32_t) b[2] << 8) | b[3];
    if (!host) return false;
    if (out_net) memcpy(out_net, b, 4);
    if (out_host) *out_host = host;
    return true;
}

} // namespace net_util
