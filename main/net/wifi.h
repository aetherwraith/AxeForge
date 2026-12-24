#pragma once
#include "cJSON.h"

// STA mode with saved credentials; falls back to an open setup AP
// ("AxeForge-XXXX", 192.168.4.1) when none are saved or the connection fails.
namespace wifi {
void start();
void tick();  // the monitor, once a second: a new network that doesn't work goes back to the old one
void network_edited();  // the saved network is about to change: this start no longer judges it
bool connected();
bool in_setup_mode();
// 802.11w on the current Wi-Fi link: 1 protected management frames in use, 0 not
// (the access point doesn't offer them), -1 not connected or not known.
int pmf();
// Ethernet came up or went down: the setup network closes while a cable gives an
// address, and the shown IP follows whichever link is up.
void eth_changed();
// Networks in range, strongest first: [{"ssid","rssi","secure"}]. Blocks ~2-3 s.
cJSON *scan();
}
