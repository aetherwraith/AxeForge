#pragma once
#include "esp_netif.h"

// Fixed addresses for Wi-Fi and Ethernet (Settings::ip_*). A wrong address or
// router entry must not lock anyone out: when the router doesn't answer on the
// fixed address within a minute, that connection goes back to DHCP until the
// next restart, and the History says so.
namespace staticip {
enum Link { Wifi, Ethernet };
void apply(Link l, esp_netif_t *netif);  // before the link comes up
void got_ip(Link l);                     // the link has its address: start checking the router
void tick();                             // monitor, once a second
bool in_use(Link l);
// Checks what the web form sends: both addresses may be empty (DHCP). NULL when
// fine, else what is wrong.
const char *check(const char *wifi, const char *eth, const char *mask, const char *gw, const char *dns);
}
