# mqtt_manager

MQTT client lifecycle, status publishing and one optional subscription for config-change
broadcasts.

```c
void mqtt_manager_init(const mqtt_manager_config_t *config);  // idempotent, after Ethernet init
bool mqtt_manager_is_started(void);
bool mqtt_manager_wait_for_connection(uint32_t timeout_ms);   // 0: non-blocking check
void mqtt_manager_publish_status(const char *state, int progress, const char *error);
int  mqtt_manager_publish_fast(const char *topic, const char *data, int len);
int  mqtt_manager_publish_reliable(const char *topic, const char *data, int len, bool retain);
int  mqtt_manager_publish_exactly_once(const char *topic, const char *data, int len);
int  mqtt_manager_publish_exactly_once_retained(const char *topic, const char *data, int len);
```

| Function | QoS | Use for |
|---|---|---|
| `publish_fast` | 0 | sensor streams, 10 to 125 Hz |
| `publish_reliable` | 1, optional retain | status, alerts |
| `publish_exactly_once` | 2 | discrete events where a loss and a duplicate are both wrong |
| `publish_exactly_once_retained` | 2, retained | current state, e.g. version |

esp-mqtt runs its own connect and backoff loop, so starting the client before the link is up is
fine: it connects when the link appears.

## Topics it publishes

- `topic_version`, retained: firmware version, on connect.
- `topic_status`: OTA and device status, on connect and during an OTA upload:

  ```json
  {"device_id":"exhibitA-sensors-proximity-1","firmware_version":"v1.0.0",
   "state":"receiving","progress":60,"free_heap":261016,"uptime_ms":45230}
  ```

  `state`: `idle`, `ota_starting`, `receiving`, `rebooting`, `error`.

## Config-change subscription

With `topic_config_change` set, every message on it goes raw to `config_change_cb`.
mqtt_manager does not parse it; see
[config_manager](../config_manager/README.md#change-detection). OTA never arrives over MQTT.
