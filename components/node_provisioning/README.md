# node_provisioning

Owns the provisioning NVS partition (label `identity`, kept because OTA cannot rename a partition
on field nodes). Two namespaces:

| Namespace | Holds | Written by |
|---|---|---|
| `network` | static IP, netmask, gateway, DNS | USB, once per node (the app's `flash_node.sh`) |
| `assignment` | `exhibit`, `sensor_id`, ACMS base URL, bootstrapConfig path | `PUT /assignment` ([ota_http_server](../ota_http_server/README.md)), from the deployment |

```c
bool      node_provisioning_load_static_address(eth_static_address_t *address);  // false: use DHCP
void      node_provisioning_load_assignment(node_assignment_t *assignment);
bool      node_provisioning_is_valid_assignment(const node_assignment_t *assignment);
esp_err_t node_provisioning_store_assignment(const node_assignment_t *assignment); // effective next boot
```

Without an assignment the node runs as exhibit `unprovisioned` with its MAC as `sensor_id`: a
unique MQTT client id, no ACMS URL, still reachable over HTTP for OTA and assignment. A USB flash
erases the assignment.

## Provisioning vs deployment

A node is set up in two steps, and only the first needs physical access:

- **Provisioning, by USB, once per node.** Flash firmware, partition table and the node's static
  address (namespace `network`). The node boots as `unprovisioned` at that address, reachable for
  OTA. Without the `network` namespace `eth_manager` uses DHCP.
- **Deployment, over HTTP, any time.** A deployment tool compares the wanted assignment with
  `GET /ota/info` and sends `PUT /assignment` where they differ. The node validates, stores and
  reboots into it, so moving a node is a change in the deployment's inventory plus another run.

No MQTT or ACMS URL is compiled in: the ACMS URL comes with the assignment, the broker URI from
ACMS `bootstrapConfig`. Until both are known the node runs without ACMS and MQTT but answers
over HTTP.
