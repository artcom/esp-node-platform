#pragma once

#include <stdint.h>
#include "esp_err.h"
#include "ota_manager.h"
#include "node_provisioning.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t                 port;           /* e.g. 80 */
    const char              *update_uri;     /* e.g. "/ota/update" */
    const char              *info_uri;       /* e.g. "/ota/info" */
    const char              *assignment_uri; /* e.g. "/assignment" */
    ota_status_cb_t          status_cb;      /* set to mqtt_manager_publish_status; may be NULL */
    const node_assignment_t *assignment;     /* running assignment, reported by GET <info_uri> */
} ota_http_server_config_t;

/**
 * Start an HTTP server that accepts a firmware binary pushed via
 * POST <update_uri> (raw application/octet-stream body, no multipart wrapping).
 *
 * A deployment server pushes an update with e.g.:
 *   curl -X POST --data-binary @firmware.bin http://<device-ip>:<port><update_uri>
 *
 * On a successful upload the device writes the body straight to the
 * inactive OTA partition (via ota_manager), responds 200 OK, and reboots.
 * The next boot runs ota_manager_rollback_check()'s self-test as usual —
 * a failed self-test rolls back automatically.
 *
 * Only one upload may be in progress at a time; a POST received while
 * another is still streaming is rejected with 409 Conflict.
 *
 * GET <info_uri> returns what the node runs, so a deployment server can
 * check before a push and wait for the new image to be confirmed after it:
 *   {"project_name":"my-node-app","version":"v1.0.0","image_state":"valid",
 *    "exhibit":"lobby","sensor_id":"1","acms_base_url":"http://acms/main",
 *    "acms_path_bootstrap":"bootstrapConfig"}
 * image_state is one of new, pending_verify, valid, invalid, aborted,
 * undefined (serial-flashed, never updated over the air).
 * acms_path_bootstrap is "" for an assignment stored before it existed.
 *
 * PUT <assignment_uri> with {"exhibit":"lobby","sensor_id":"1",
 * "acms_base_url":"http://acms/main","acms_path_bootstrap":"bootstrapConfig"}
 * stores a new assignment (see node_provisioning) and reboots into it.
 * Invalid or missing values get 400.
 *
 * Must be called after Ethernet has an IP address. Safe to call once;
 * call after eth_manager_init() / esp_netif_init().
 */
esp_err_t ota_http_server_start(const ota_http_server_config_t *config);

#ifdef __cplusplus
}
#endif
