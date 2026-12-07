#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Called when a message arrives on topic_config_change. `payload` is the
 * raw (not null-terminated) message body, valid only for the duration of
 * the call — the callback must copy it if needed beyond that. mqtt_manager
 * does not parse the payload; it's just a JSON blob to the caller
 * (typically {"changedFiles": [...]} from an ACMS-style broadcast).
 */
typedef void (*mqtt_config_change_cb_t)(const char *payload, size_t len);

typedef struct {
    const char               *broker_uri;            /* e.g. "mqtt://192.168.1.10:1883" */
    const char               *device_id;              /* copied internally                */
    const char               *firmware_version;       /* must come from main.c            */
    const char               *topic_status;
    const char               *topic_version;
    const char               *topic_config_change;     /* optional; NULL = don't subscribe   */
    mqtt_config_change_cb_t   config_change_cb;        /* optional; ignored if topic is NULL */
} mqtt_manager_config_t;

/**
 * Initialise and start the MQTT client.
 * Must be called after Ethernet has an IP address.
 * Safe to call multiple times — subsequent calls are no-ops.
 */
void mqtt_manager_init(const mqtt_manager_config_t *config);

/**
 * Returns true if mqtt_manager_init() has been called.
 */
bool mqtt_manager_is_started(void);

/**
 * Block until the broker connection is established or timeout_ms elapses.
 * Pass 0 for a non-blocking check.
 * Returns true if connected.
 */
bool mqtt_manager_wait_for_connection(uint32_t timeout_ms);

/**
 * Publish an OTA/device status message to topic_status.
 * state:    "idle" | "ota_starting" | "receiving" | "rebooting" | "error"
 * progress: 0-100
 * error:    optional error string, may be NULL
 * Safe to call before MQTT is ready — silently ignored in that case.
 */
void mqtt_manager_publish_status(const char *state, int progress,
                                 const char *error);

/**
 * Publish a message optimised for high-rate sensor data.
 *
 * - QoS 0 (fire-and-forget), not retained
 * - Synchronous TCP write — data leaves the NIC in the same tick
 * On local Ethernet (<1 ms RTT) each packet is ACKed before the next
 * publish, so Nagle's algorithm never buffers. Works without any extra config.
 *
 * Ideal for: sensor streams at 10–125 Hz, real-time telemetry.
 * Tip: build payloads with snprintf() into a stack buffer (zero heap allocs).
 *
 * @param topic  MQTT topic string
 * @param data   payload (null-terminated string)
 * @param len    payload length, or 0 to use strlen(data)
 * @return       message id (0 for QoS 0) on success, -1 on failure
 */
int mqtt_manager_publish_fast(const char *topic, const char *data, int len);

/**
 * Publish a message where delivery confirmation matters.
 *
 * - QoS 1 — broker sends PUBACK; client retransmits if no ACK
 * - Optional retain — new subscribers get the last value
 *
 * Ideal for: status changes, alerts, config updates (< 1 Hz).
 *
 * @param topic   MQTT topic string
 * @param data    payload (null-terminated string)
 * @param len     payload length, or 0 to use strlen(data)
 * @param retain  true to set the MQTT retain flag
 * @return        message id (> 0) on success, -1 on failure
 */
int mqtt_manager_publish_reliable(const char *topic, const char *data,
                                  int len, bool retain);

/**
 * Publish a message that must arrive exactly once.
 *
 * - QoS 2 — PUBREC/PUBREL/PUBCOMP handshake; the message stays in the
 *   client outbox until PUBCOMP, retransmitted if no ACK arrives
 * - Not retained
 *
 * Ideal for: discrete events and status changes (< 1 Hz) where both a
 * lost and a duplicated message would be wrong.
 *
 * @param topic  MQTT topic string
 * @param data   payload (null-terminated string)
 * @param len    payload length, or 0 to use strlen(data)
 * @return       message id (> 0) on success, -1 on failure
 */
int mqtt_manager_publish_exactly_once(const char *topic, const char *data,
                                      int len);

/**
 * Same as mqtt_manager_publish_exactly_once(), with the MQTT retain flag
 * set — new subscribers get the last value.
 *
 * Ideal for: values that describe the node's current state (e.g. version).
 */
int mqtt_manager_publish_exactly_once_retained(const char *topic,
                                               const char *data, int len);

#ifdef __cplusplus
}
#endif
