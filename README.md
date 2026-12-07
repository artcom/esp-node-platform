# esp-node-platform

ESP-IDF components every Ethernet node app is built on: network, MQTT, remote config, logging,
OTA and node provisioning. Hardware add-ons (sensors, actuators) live in
[esp-node-modules](https://github.com/artcom/esp-node-modules).

Requires ESP-IDF v6.1 or newer.

## Components

| Component | Purpose |
|---|---|
| [`eth_manager`](components/eth_manager/README.md) | Ethernet bring-up and link state, static address or DHCP (internal EMAC + LAN87xx PHY, Olimex ESP32-PoE-ISO pinout) |
| [`mqtt_manager`](components/mqtt_manager/README.md) | MQTT client for status publishing, plus one optional subscription for config-change notifications |
| [`config_manager`](components/config_manager/README.md) | Fetches bootstrap and app config over HTTP from the assigned ACMS URL, caches it in NVS, falls back to compiled-in defaults (no broker or log server default). bootstrapConfig (path from the assignment) supplies the broker, the config change topic (`topics.onConfigurationChange`), the log server, NTP server and timezone (`espNodes.log`, shared by all nodes) and the app config path (`espNodes.<node type>.appConfigPath`, placeholders `{exhibit}`, `{sensorId}`), so the config repo owns them |
| [`log_manager`](components/log_manager/README.md) | Captures every `esp_log` line, timestamps it (SNTP), uploads batches over HTTP to the log server from bootstrapConfig `espNodes.log.serverUrl`, holding them until it is known |
| [`ota_manager`](components/ota_manager/README.md) | Streaming OTA write, self-test and rollback on first boot |
| [`ota_http_server`](components/ota_http_server/README.md) | HTTP endpoints to upload a firmware image, report the running version and assignment, and store a new assignment (needs `ota_manager`, `log_manager`, `node_provisioning`) |
| [`node_provisioning`](components/node_provisioning/README.md) | Owns the provisioning NVS partition (label `identity`): static address (written by USB) and assignment (exhibit, sensor id, ACMS URL, bootstrapConfig path; written over HTTP) |

## Use in an app

Add each component you need to the app's `main/idf_component.yml`, pinned to a tag of this repo:

```yaml
dependencies:
  eth_manager:
    git: https://github.com/artcom/esp-node-platform.git
    path: components/eth_manager
    version: v5.1.1
```

Components that depend on each other (`ota_http_server` on `ota_manager` and `log_manager`, `ota_manager`
on `log_manager`, `ota_http_server` and `node_provisioning` on `eth_manager`) need their dependencies listed in the app as well.

## Versioning

One tag for the whole repo (`vMAJOR.MINOR.PATCH`). All components of one app should use the same tag.

Until the first installation goes into production, a breaking change (C API or the ACMS config
format the nodes read) bumps MINOR and a fix bumps PATCH. At go-live one release is declared
stable; from then on breaking changes bump MAJOR.

## Development

`test_app/` builds every component from this checkout; CI runs it on each push:

```sh
. ~/.espressif/tools/activate_idf_v6.1.sh
cd test_app && idf.py build
```

## License

MIT, see [LICENSE](LICENSE).
