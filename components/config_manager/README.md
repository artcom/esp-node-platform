# config_manager

ACMS config client. Fetches two JSON documents over HTTP, caches each in NVS (namespace
`runtime_cfg`) and reports which values changed, so the app can apply them live or reboot. It
runs no task of its own: the app fetches at boot and on a relevant `onConfigurationChange`
broadcast.

## Where a value comes from

Freshest ACMS fetch, else the NVS cache of the last good fetch, else the compiled-in default the
app passes to `config_manager_init()`. A document that omits a field keeps its previous value.
A failed fetch never blanks out what is already known.

No service URL is compiled in. The ACMS base URL and the bootstrapConfig path come with the
node's assignment ([node_provisioning](../node_provisioning/README.md)). The broker URI and the
log server URL have no default: they stay empty until bootstrapConfig arrives
(`config_manager_has_broker_uri()`, `config_manager_has_log_server_url()`).

## The two documents

`GET {acms_base_url}/{path}`, no authentication. The base URL points at the acms-api service with
the git branch as last segment (`.../services/acms-api/main`).

**bootstrapConfig**, shared by all nodes, path from the assignment (e.g. `bootstrapConfig`):

```json
{
  "tcpBrokerUri": "tcp://broker:1883",
  "topics": { "onConfigurationChange": "services/acms/onConfigurationChange" },
  "espNodes": {
    "log": { "serverUrl": "http://logs:8082/logs", "ntpServer": "pool.ntp.org",
             "timezone": "CET-1CEST,M3.5.0,M10.5.0/3" },
    "<node_type>": { "appConfigPath": "content/{exhibit}/<nodeType>{sensorId}" }
  }
}
```

`tcp://` is translated to `mqtt://` for esp-mqtt. `{exhibit}` and `{sensorId}` are filled from
the assignment, so the config repo owns its layout. Without `appConfigPath` no appConfig is
fetched.

**appConfig**, one per node:

```json
{
  "mqttTopicBase": "exhibitA/sensors/proximity/1",
  "sensor": {
    "zoneResolutionCm": 20,
    "maxDistanceGates": 2,
    "noPresenceTimeoutSec": 2,
    "bluetoothEnabled": true,
    "movingSensitivity":     [30, 30, 40, 30, 20, 15, 15, 15, 15],
    "stationarySensitivity": [0, 0, 40, 40, 30, 30, 20, 20, 20]
  }
}
```

The node picks its document by the assigned `sensor_id`, so appConfig carries no id of its own.
The sensitivity arrays need exactly `CONFIG_MANAGER_GATE_COUNT` (9) entries. The `sensor` block is LD2410-specific; it moves into the
module with `node_app` (E4).

## Change detection

`config_manager_fetch()` fills `config_manager_fetch_result_t` field by field:

| Changed | Typical app reaction |
|---|---|
| `broker_changed`, `config_change_topic_changed`, `topic_base_changed` | Reboot: esp-mqtt and topic strings are fixed for the process lifetime |
| `sensor_tuning_changed` | Apply live to the module |
| `log_config_changed` | `log_manager_set_server_url()` / `_set_ntp_server()` / `_set_timezone()` live |

`config_manager_is_relevant(path)` checks one entry of a broadcast
`{"changedFiles": [...]}` against the two watched paths. A broadcast names repo files, so the
path matches as is, with `.json`, or with `/index.json`. Matching is exact: a node never reacts to
another node's appConfig. Any match re-fetches both documents; only real field changes cause
action. Do the fetch on its own task, not in the MQTT event handler, or the HTTP round trip
blocks MQTT keepalive.

## Known gaps

- No periodic re-fetch. A broadcast missed during an MQTT disconnect leaves the node on stale
  config until the next reboot or relevant broadcast.
- The request shape (`{base}/{path}`, no auth) is not confirmed against the ACMS API docs.
- The arrays are plain JSON; the acms-ui template editor has no array field type.
