#include "eth.h"

#include "core/board_config.h"

#if AF_NQ_FAMILY && CONFIG_ETH_SPI_ETHERNET_W5500 && !AF_NO_ETH

#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_eth.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"

#include "core/state.h"
#include "hw/tmp451.h"
#include "net/http_util.h"
#include "net/staticip.h"
#include "net/wifi.h"

static const char *TAG = "eth";

#define ETH_HOST SPI3_HOST  // SPI2 belongs to an SPI-wired screen
// the NerdQAxe adapter header; a board with the W5500 on the PCB sets its own
#ifndef AF_ETH_SCLK
#define AF_ETH_SCLK 2
#endif
#ifndef AF_ETH_MOSI
#define AF_ETH_MOSI 12
#endif
#ifndef AF_ETH_MISO
#define AF_ETH_MISO 16
#endif
#ifndef AF_ETH_CS
#define AF_ETH_CS 21
#endif
#ifndef AF_ETH_SPI_MHZ
#define AF_ETH_SPI_MHZ 20
#endif
#define PIN_SCLK ((gpio_num_t) AF_ETH_SCLK)
#define PIN_MOSI ((gpio_num_t) AF_ETH_MOSI)
#define PIN_MISO ((gpio_num_t) AF_ETH_MISO)
#define PIN_CS ((gpio_num_t) AF_ETH_CS)
#define W5500_VERSIONR 0x0039
#define W5500_VERSION 0x04

static bool s_present = false;
static bool s_up = false;
static char s_ip[16] = "";
static esp_eth_handle_t s_eth = NULL;

// One register read in the W5500 frame format: 16-bit address, control byte, data.
static bool probe()
{
    spi_device_interface_config_t dev = {};
    dev.command_bits = 16;
    dev.address_bits = 8;
    dev.mode = 0;
    dev.clock_speed_hz = 1000000;
    dev.spics_io_num = PIN_CS;
    dev.queue_size = 1;
    spi_device_handle_t h;
    if (spi_bus_add_device(ETH_HOST, &dev, &h) != ESP_OK) return false;
    spi_transaction_t t = {};
    t.cmd = W5500_VERSIONR;
    t.addr = 0x00;  // common register block, read
    t.length = 8;
    t.flags = SPI_TRANS_USE_RXDATA;
    bool ok = spi_device_polling_transmit(h, &t) == ESP_OK && t.rx_data[0] == W5500_VERSION;
    spi_bus_remove_device(h);
    return ok;
}

// ESP-IDF's own SPI access hands each frame to the SPI driver where it is, in
// PSRAM, and the driver then takes a DMA-capable copy from the internal heap for
// every send. On a miner short of internal RAM (a BS-1 has 12 kB left) that
// allocation failed now and then: "Failed to allocate priv TX buffer", and the
// frame was lost. This one owns a single DMA buffer from the start and copies
// every frame through it.
#define BOUNCE 1536  // a full frame is 1514 bytes
struct Spi {
    spi_device_handle_t dev;
    SemaphoreHandle_t lock;
    uint8_t *buf;
};

static esp_err_t spi_deinit(void *ctx)
{
    Spi *s = (Spi *) ctx;
    if (s->dev) spi_bus_remove_device(s->dev);
    if (s->lock) vSemaphoreDelete(s->lock);
    heap_caps_free(s->buf);
    delete s;
    return ESP_OK;
}

static void *spi_init(const void *config)
{
    const eth_w5500_config_t *c = (const eth_w5500_config_t *) config;
    Spi *s = new Spi();
    s->buf = (uint8_t *) heap_caps_malloc(BOUNCE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s->lock = xSemaphoreCreateMutex();
    spi_device_interface_config_t dev = *c->spi_devcfg;
    dev.command_bits = 16;  // the W5500's address phase
    dev.address_bits = 8;   // and its control byte
    if (!s->buf || !s->lock || spi_bus_add_device(c->spi_host_id, &dev, &s->dev) != ESP_OK) {
        spi_deinit(s);
        return NULL;
    }
    return s;
}

static esp_err_t spi_xfer(Spi *s, uint32_t cmd, uint32_t addr, const uint8_t *tx, uint8_t *rx, uint32_t len)
{
    if (len > BOUNCE) return ESP_ERR_INVALID_SIZE;
    if (xSemaphoreTake(s->lock, pdMS_TO_TICKS(50)) != pdTRUE) return ESP_ERR_TIMEOUT;
    spi_transaction_t t = {};
    t.cmd = (uint16_t) cmd;
    t.addr = addr;
    t.length = 8 * len;
    if (len <= 4) {  // registers: no buffer at all
        t.flags = tx ? SPI_TRANS_USE_TXDATA : SPI_TRANS_USE_RXDATA;
        if (tx) memcpy(t.tx_data, tx, len);
    } else if (tx) {
        memcpy(s->buf, tx, len);
        t.tx_buffer = s->buf;
    } else {
        t.rx_buffer = s->buf;
    }
    const esp_err_t err = spi_device_polling_transmit(s->dev, &t);
    if (err == ESP_OK && rx) memcpy(rx, len <= 4 ? t.rx_data : s->buf, len);
    xSemaphoreGive(s->lock);
    return err;
}

static esp_err_t spi_read(void *ctx, uint32_t cmd, uint32_t addr, void *data, uint32_t len)
{
    return spi_xfer((Spi *) ctx, cmd, addr, NULL, (uint8_t *) data, len);
}

static esp_err_t spi_write(void *ctx, uint32_t cmd, uint32_t addr, const void *data, uint32_t len)
{
    return spi_xfer((Spi *) ctx, cmd, addr, (const uint8_t *) data, NULL, len);
}

// The adapter has no reset line, so it keeps its state, and the frames it goes on
// receiving, over a restart of the ESP32. Closed first, the next boot finds it idle.
static void on_restart()
{
    if (s_eth) esp_eth_stop(s_eth);
}

static void on_event(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == ETH_EVENT && id == ETHERNET_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "cable connected");
    } else if (base == ETH_EVENT && id == ETHERNET_EVENT_DISCONNECTED) {
        ESP_LOGW(TAG, "cable disconnected");
        s_up = false;
        s_ip[0] = 0;
        wifi::eth_changed();
    } else if (base == IP_EVENT && id == IP_EVENT_ETH_GOT_IP) {
        auto *ev = (ip_event_got_ip_t *) data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_up = true;
        staticip::got_ip(staticip::Ethernet);
        ESP_LOGW(TAG, "Ethernet up, ip %s", s_ip);
        http::ensure_mdns(g_state.hostname);
        wifi::eth_changed();
    }
}

namespace eth {

void start()
{
    // on the NerdQX and NerdOctaxe-γ GPIO2 (and 12) select the die-sensor mux
    if (AF_TMP451_MUXES && tmp451::chips() > 0) return;

    spi_bus_config_t bus = {};
    bus.sclk_io_num = PIN_SCLK;
    bus.mosi_io_num = PIN_MOSI;
    bus.miso_io_num = PIN_MISO;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    if (spi_bus_initialize(ETH_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return;
    if (!probe()) {
        spi_bus_free(ETH_HOST);
        gpio_reset_pin(PIN_SCLK);
        gpio_reset_pin(PIN_MOSI);
        gpio_reset_pin(PIN_CS);
        ESP_LOGI(TAG, "no Ethernet adapter");
        return;
    }
    ESP_LOGW(TAG, "W5500 Ethernet adapter found");
    s_present = true;

    spi_device_interface_config_t dev = {};
    dev.mode = 0;
    dev.clock_speed_hz = AF_ETH_SPI_MHZ * 1000 * 1000;
    dev.spics_io_num = PIN_CS;
    dev.queue_size = 20;
    eth_w5500_config_t w5500 = ETH_W5500_DEFAULT_CONFIG(ETH_HOST, &dev);
    w5500.int_gpio_num = -1;
    w5500.poll_period_ms = 1;  // no interrupt line on the adapter
    w5500.custom_spi_driver.config = &w5500;
    w5500.custom_spi_driver.init = spi_init;
    w5500.custom_spi_driver.deinit = spi_deinit;
    w5500.custom_spi_driver.read = spi_read;
    w5500.custom_spi_driver.write = spi_write;
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.reset_gpio_num = -1;
    esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500, &mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_cfg);
    esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t h = NULL;
    if (!mac || !phy || esp_eth_driver_install(&cfg, &h) != ESP_OK) {
        if (mac) mac->del(mac);
        if (phy) phy->del(phy);
        s_present = false;
        ESP_LOGE(TAG, "Ethernet driver failed to start");
        return;
    }
    uint8_t addr[6];
    esp_read_mac(addr, ESP_MAC_ETH);  // the W5500 has no address of its own
    esp_eth_ioctl(h, ETH_CMD_S_MAC_ADDR, addr);

    esp_netif_config_t ncfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&ncfg);
    esp_netif_set_hostname(netif, g_state.hostname);
    esp_netif_attach(netif, esp_eth_new_netif_glue(h));
    esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_event, NULL);
    staticip::apply(staticip::Ethernet, netif);
    s_eth = h;
    esp_register_shutdown_handler(on_restart);
    esp_eth_start(h);
}

bool present() { return s_present; }
bool up() { return s_up; }
const char *ip() { return s_ip; }

}

#else
namespace eth {
void start() {}
bool present() { return false; }
bool up() { return false; }
const char *ip() { return ""; }
}
#endif
