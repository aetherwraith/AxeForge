#pragma once
#include <stdint.h>

// Local LAN Stratum V1 mini-proxy (port 3334).
// Lets other LAN miners connect to this AxeForge node and share its active
// upstream pool (V1, V1-TLS, or V2) with per-client extranonce2 prefixing.
namespace proxy {
void start();
uint8_t client_count();
uint32_t shares_forwarded();
} // namespace proxy
