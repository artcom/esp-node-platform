#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Called by ota_manager to report status during an update.
 * Signature matches mqtt_manager_publish_status so main.c can
 * pass that function directly.
 */
typedef void (*ota_status_cb_t)(const char *state, int progress,
                                const char *error);

/** Function that waits for a network resource with a timeout. */
typedef bool (*wait_fn_t)(uint32_t timeout_ms);

/** Function that initialises MQTT (no parameters, no return). */
typedef void (*init_fn_t)(void);

typedef struct {
    ota_status_cb_t status_cb;  /* set to mqtt_manager_publish_status; may be NULL */
} ota_manager_config_t;

/**
 * Store configuration for later use by ota_manager_rollback_check() and the
 * write session. Must be called before either. Safe to call before MQTT is ready.
 */
void ota_manager_init(const ota_manager_config_t *config);

/**
 * Run the post-OTA self-test on the first boot after an OTA update.
 *
 * If the running partition is in PENDING_VERIFY state:
 *   - Calls wait_for_ip(ETH_CONNECT_TIMEOUT_MS)
 *   - Calls init_mqtt() then wait_for_mqtt(MQTT_CONNECT_TIMEOUT_MS)
 *   - On pass: marks firmware valid (does not return to rollback)
 *   - On fail: marks firmware invalid and reboots (does not return)
 *
 * On a normal (non-OTA) boot this function returns immediately.
 *
 * wait_for_ip  — pass eth_manager_wait_for_ip
 * init_mqtt    — pass your do_mqtt_init() wrapper from main.c
 * wait_for_mqtt — pass mqtt_manager_wait_for_connection
 */
void ota_manager_rollback_check(wait_fn_t  wait_for_ip,
                                init_fn_t  init_mqtt,
                                wait_fn_t  wait_for_mqtt);

/**
 * Streaming OTA write primitives. Intended to be driven by an HTTP upload
 * handler (see ota_http_server) as the firmware body arrives in chunks —
 * call ota_manager_begin() once, ota_manager_write() for each received
 * chunk, then ota_manager_end() to finalise and select the new partition
 * for the next boot. Call ota_manager_abort() instead of ota_manager_end()
 * if the upload fails partway through.
 *
 * Not reentrant — only one OTA write session may be in progress at a time.
 */
esp_err_t ota_manager_begin(void);
esp_err_t ota_manager_write(const void *data, size_t len);
esp_err_t ota_manager_end(void);
void      ota_manager_abort(void);

#ifdef __cplusplus
}
#endif
