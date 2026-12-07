# eth_manager

Ethernet bring-up and link state: internal EMAC with a LAN87xx PHY, pinout of the Olimex
ESP32-PoE-ISO (pins at the top of `eth_manager.c`).

```c
void eth_manager_init(const eth_static_address_t *static_address);  // NULL: DHCP
bool eth_manager_wait_for_ip(uint32_t timeout_ms);                  // the "got IP" bit latches
bool eth_manager_is_connected(void);
void eth_manager_get_device_id(char *buf, size_t len);              // "esp32-poe-AABBCC"
```

Call after `esp_netif_init()` and `esp_event_loop_create_default()`.

The device id comes from the MAC and names the physical board. It is not the node's identity
(that is the assignment, see [node_provisioning](../node_provisioning/README.md)). The boot log
says `Board: esp32-poe-AABBCC (MAC-derived)` to keep the two apart.
