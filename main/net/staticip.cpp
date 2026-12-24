#include "staticip.h"

#include <initializer_list>
#include "esp_log.h"
#include "esp_netif_net_stack.h"
#include "lwip/etharp.h"
#include "lwip/inet.h"
#include "lwip/ip4_addr.h"

#include "core/incidents.h"
#include "core/settings.h"
#include "core/state.h"

static const char *TAG = "ip";

#define GIVE_UP_S 60

static struct {
    esp_netif_t *netif;
    volatile bool fixed;     // running on the fixed address
    volatile bool checking;  // up, and the router hasn't answered yet
    volatile uint32_t since_s;
} s_l[2];

static const char *NAME[2] = {"Wi-Fi", "Ethernet"};

static bool parse(const char *s, uint32_t *out)
{
    ip4_addr_t a;
    // ip4addr_aton also takes "1.2" and hex: ask for the four plain numbers
    int dots = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '.') dots++;
        else if (*p < '0' || *p > '9') return false;
    }
    if (dots != 3 || !ip4addr_aton(s, &a) || !a.addr) return false;
    *out = a.addr;
    return true;
}

// On lwIP's own task: has the router's MAC address been learned? If not, ask.
static esp_err_t ask_router(void *arg)
{
    auto *l = (decltype(&s_l[0])) arg;
    struct netif *n = (struct netif *) esp_netif_get_netif_impl(l->netif);
    if (!n) return ESP_FAIL;
    struct eth_addr *mac;
    const ip4_addr_t *ip;
    if (etharp_find_addr(n, netif_ip4_gw(n), &mac, &ip) >= 0) return ESP_OK;
    etharp_request(n, netif_ip4_gw(n));
    return ESP_ERR_NOT_FOUND;
}

namespace staticip {

const char *check(const char *wifi, const char *eth, const char *mask, const char *gw, const char *dns)
{
    if (!wifi[0] && !eth[0]) return nullptr;
    uint32_t w = 0, e = 0, m, g, d;
    if (wifi[0] && !parse(wifi, &w)) return "The Wi-Fi address isn't a valid IPv4 address.";
    if (eth[0] && !parse(eth, &e)) return "The Ethernet address isn't a valid IPv4 address.";
    if (w && w == e) return "Wi-Fi and Ethernet need different addresses.";
    if (!parse(mask, &m)) return "The network mask isn't valid (usually 255.255.255.0).";
    const uint32_t hm = ntohl(m);
    if ((~hm & (~hm + 1)) || ~hm < 3) return "The network mask isn't valid (usually 255.255.255.0).";
    if (!parse(gw, &g)) return "A fixed address needs the router's address too.";
    if (dns[0] && !parse(dns, &d)) return "The DNS address isn't a valid IPv4 address.";
    for (uint32_t a : {w, e}) {
        if (!a) continue;
        if ((a & m) != (g & m)) return "The fixed address and the router aren't in the same network.";
        if (a == g) return "The fixed address can't be the router's own.";
        const uint32_t host = ntohl(a) & ~hm;
        if (!host || host == ~hm) return "That address is the network's own or its broadcast address.";
    }
    return nullptr;
}

void apply(Link l, esp_netif_t *netif)
{
    const Settings &c = settings::get();
    const char *ip = l == Wifi ? c.ip_wifi : c.ip_eth;
    s_l[l].netif = netif;
    if (!ip[0] || check(l == Wifi ? ip : "", l == Ethernet ? ip : "", c.ip_mask, c.ip_gw, c.ip_dns)) return;
    esp_netif_ip_info_t info = {};
    parse(ip, &info.ip.addr);
    parse(c.ip_mask, &info.netmask.addr);
    parse(c.ip_gw, &info.gw.addr);
    esp_netif_dhcpc_stop(netif);
    if (esp_netif_set_ip_info(netif, &info) != ESP_OK) {
        esp_netif_dhcpc_start(netif);
        ESP_LOGE(TAG, "%s: couldn't set %s, using DHCP", NAME[l], ip);
        return;
    }
    // the router is the DNS server in most homes; 1.1.1.1 as the spare
    esp_netif_dns_info_t dns = {};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    if (!c.ip_dns[0] || !parse(c.ip_dns, &dns.ip.u_addr.ip4.addr)) dns.ip.u_addr.ip4.addr = info.gw.addr;
    esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns);
    dns.ip.u_addr.ip4.addr = ESP_IP4TOADDR(1, 1, 1, 1);
    esp_netif_set_dns_info(netif, ESP_NETIF_DNS_BACKUP, &dns);
    s_l[l].fixed = true;
    ESP_LOGI(TAG, "%s: fixed address %s", NAME[l], ip);
}

void got_ip(Link l)
{
    if (!s_l[l].fixed) return;
    s_l[l].since_s = g_state.uptime_s;
    s_l[l].checking = true;
}

void tick()
{
    for (int i = 0; i < 2; i++) {
        auto &l = s_l[i];
        if (!l.checking) continue;
        if (!esp_netif_is_netif_up(l.netif)) {  // the link went again: that says nothing about the address
            l.checking = false;
            continue;
        }
        if (esp_netif_tcpip_exec(ask_router, &l) == ESP_OK) {
            l.checking = false;
            ESP_LOGI(TAG, "%s: the router answers on the fixed address", NAME[i]);
        } else if (g_state.uptime_s - l.since_s >= GIVE_UP_S) {
            l.checking = false;
            l.fixed = false;
            ESP_LOGW(TAG, "%s: the router doesn't answer on the fixed address, back to DHCP until the next restart", NAME[i]);
            incidents::add(incidents::Fault, "%s: fixed address didn't work, using DHCP", NAME[i]);
            esp_netif_dhcpc_start(l.netif);
        }
    }
}

bool in_use(Link l) { return s_l[l].fixed; }

}
