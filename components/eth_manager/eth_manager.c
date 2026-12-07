/**
 * eth_manager — Ethernet initialisation and state tracking.
 *
 * Board-specific configuration for Olimex ESP32-PoE-ISO (LAN8720A):
 * If you use a different board, update the ETH_PHY_* defines below.
 */

#include "eth_manager.h"

#include <string.h>
#include <stdint.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "esp_event.h"
#include "esp_eth.h"
#include "esp_eth_phy_lan87xx.h"
#include "esp_netif.h"
#include "driver/gpio.h"

/* ── Board pin configuration (Olimex ESP32-PoE-ISO / LAN8720A) ──────
 * Adapt these for a different board or PHY.                          */
#define ETH_PHY_ADDR        0
#define ETH_PHY_RST_GPIO    (-1)   /* no external reset on Olimex PoE */
#define ETH_PHY_MDC_GPIO    23
#define ETH_PHY_MDIO_GPIO   18
#define ETH_PHY_POWER_GPIO  12     /* GPIO12 enables LAN8720A power   */
#define ETH_RMII_CLK_GPIO   17     /* EMAC_CLK_OUT_180 on GPIO17      */

static const char *TAG = "eth_manager";

/* ── Private state ───────────────────────────────────────────────── */

static EventGroupHandle_t s_event_group;
#define ETH_GOT_IP_BIT  BIT0

static bool               s_connected  = false;
static char               s_device_id[32] = {0};
static esp_eth_handle_t   s_eth_handle = NULL;

/* ── Event handler ───────────────────────────────────────────────── */

static void eth_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    if (base == ETH_EVENT) {
        switch (id) {
        case ETHERNET_EVENT_START:
            ESP_LOGI(TAG, "Ethernet started");
            break;
        case ETHERNET_EVENT_CONNECTED: {
            eth_speed_t speed = ETH_SPEED_MAX;
            eth_duplex_t duplex = ETH_DUPLEX_HALF;
            esp_eth_ioctl(s_eth_handle, ETH_CMD_G_SPEED, &speed);
            esp_eth_ioctl(s_eth_handle, ETH_CMD_G_DUPLEX_MODE, &duplex);
            ESP_LOGI(TAG, "Ethernet link up (%s, %s duplex)",
                     speed == ETH_SPEED_100M ? "100Mbps" : "10Mbps",
                     duplex == ETH_DUPLEX_FULL ? "full" : "half");
            break;
        }
        case ETHERNET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "Ethernet link down");
            s_connected = false;
            break;
        case ETHERNET_EVENT_STOP:
            ESP_LOGI(TAG, "Ethernet stopped");
            break;
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_connected = true;
        xEventGroupSetBits(s_event_group, ETH_GOT_IP_BIT);
    }
}

static void use_static_address(esp_netif_t *netif, const eth_static_address_t *address)
{
    esp_err_t err = esp_netif_dhcpc_stop(netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_ERROR_CHECK(err);
    }

    esp_netif_ip_info_t ip_info = {
        .ip      = address->ip,
        .netmask = address->netmask,
        .gw      = address->gateway,
    };
    ESP_ERROR_CHECK(esp_netif_set_ip_info(netif, &ip_info));

    esp_netif_dns_info_t dns_info = {
        .ip.u_addr.ip4 = address->dns,
        .ip.type       = ESP_IPADDR_TYPE_V4,
    };
    ESP_ERROR_CHECK(esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns_info));

    ESP_LOGI(TAG, "Static address " IPSTR ", netmask " IPSTR ", gateway " IPSTR ", DNS " IPSTR,
             IP2STR(&address->ip), IP2STR(&address->netmask),
             IP2STR(&address->gateway), IP2STR(&address->dns));
}

/* ── Public API ──────────────────────────────────────────────────── */

void eth_manager_init(const eth_static_address_t *static_address)
{
    ESP_LOGI(TAG, "Initialising Ethernet (Olimex ESP32-PoE, LAN8720A)...");

    s_event_group = xEventGroupCreate();

    /* Enable PHY power via GPIO12 */
    gpio_config_t phy_pwr = {
        .pin_bit_mask = (1ULL << ETH_PHY_POWER_GPIO),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&phy_pwr);
    gpio_set_level(ETH_PHY_POWER_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(100));

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_cfg.smi_gpio.mdc_num  = ETH_PHY_MDC_GPIO;
    emac_cfg.smi_gpio.mdio_num = ETH_PHY_MDIO_GPIO;
    emac_cfg.clock_config.rmii.clock_mode = EMAC_CLK_OUT;
    emac_cfg.clock_config.rmii.clock_gpio = ETH_RMII_CLK_GPIO;
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr       = ETH_PHY_ADDR;
    phy_cfg.reset_gpio_num = ETH_PHY_RST_GPIO;
    esp_eth_phy_t *phy = esp_eth_phy_new_lan87xx(&phy_cfg);

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_cfg, &s_eth_handle));

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&netif_cfg);
    ESP_ERROR_CHECK(esp_netif_attach(netif,
                    esp_eth_new_netif_glue(s_eth_handle)));

    if (static_address) {
        use_static_address(netif, static_address);
    } else {
        ESP_LOGI(TAG, "No static address — asking DHCP");
    }

    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID,
                                               &eth_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                               &eth_event_handler, NULL));
    ESP_ERROR_CHECK(esp_eth_start(s_eth_handle));

    /* Build device ID from last 3 bytes of MAC */
    uint8_t mac_addr[6];
    esp_eth_ioctl(s_eth_handle, ETH_CMD_G_MAC_ADDR, mac_addr);
    snprintf(s_device_id, sizeof(s_device_id),
             "esp32-poe-%02X%02X%02X",
             mac_addr[3], mac_addr[4], mac_addr[5]);
    /* Named "board" deliberately: this is derived from the MAC and is NOT
     * the sensor identity (NVS sensor_id / MQTT client id), which app_main logs
     * separately. Calling both "device id" cost real debugging time once. */
    ESP_LOGI(TAG, "Board: %s (MAC-derived)", s_device_id);
}

bool eth_manager_wait_for_ip(uint32_t timeout_ms)
{
    EventBits_t bits = xEventGroupWaitBits(s_event_group, ETH_GOT_IP_BIT,
                                           pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & ETH_GOT_IP_BIT) != 0;
}

bool eth_manager_is_connected(void)
{
    return s_connected;
}

void eth_manager_get_device_id(char *buf, size_t len)
{
    strncpy(buf, s_device_id, len);
    buf[len - 1] = '\0';
}
