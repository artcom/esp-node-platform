#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "esp_netif_ip_addr.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    esp_ip4_addr_t ip;
    esp_ip4_addr_t netmask;
    esp_ip4_addr_t gateway;
    esp_ip4_addr_t dns;
} eth_static_address_t;

/**
 * Initialise the Ethernet MAC/PHY, register event handlers, start the
 * driver, and derive the device ID from the MAC address.
 *
 * static_address set: the node uses it and runs no DHCP client.
 * static_address NULL: the node asks DHCP for its address.
 *
 * Must be called after esp_netif_init() and esp_event_loop_create_default().
 * Board-specific pin configuration is at the top of eth_manager.c.
 */
void eth_manager_init(const eth_static_address_t *static_address);

/**
 * Block until an IP address is assigned or timeout_ms elapses.
 * Returns true if an IP was obtained within the timeout.
 */
bool eth_manager_wait_for_ip(uint32_t timeout_ms);

/**
 * Returns true if Ethernet currently has an IP address.
 * Safe to call from any task.
 */
bool eth_manager_is_connected(void);

/**
 * Write the device ID string (e.g. "esp32-poe-AABBCC") into buf.
 * buf must be at least 32 bytes.
 * Safe to call after eth_manager_init() returns.
 */
void eth_manager_get_device_id(char *buf, size_t len);

#ifdef __cplusplus
}
#endif
