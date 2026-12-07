#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "eth_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Label kept from the first partition tables: OTA cannot rename it on nodes in the field. */
#define NODE_PROVISIONING_PARTITION      "identity"
#define NODE_IDENTITY_EXHIBIT_MAX        24
#define NODE_IDENTITY_SENSOR_ID_MAX      16
#define NODE_ASSIGNMENT_URL_MAX          127
#define NODE_ASSIGNMENT_PATH_MAX         95
#define NODE_IDENTITY_UNASSIGNED_EXHIBIT "unprovisioned"

typedef struct {
    char exhibit[NODE_IDENTITY_EXHIBIT_MAX + 1];
    char sensor_id[NODE_IDENTITY_SENSOR_ID_MAX + 1];
} node_identity_t;

/* What the deployment assigns to a node over the network. Everything else
 * (broker, appConfig path, config change topic) comes from the
 * bootstrapConfig at acms_base_url/acms_path_bootstrap. */
typedef struct {
    node_identity_t identity;
    char            acms_base_url[NODE_ASSIGNMENT_URL_MAX + 1];
    char            acms_path_bootstrap[NODE_ASSIGNMENT_PATH_MAX + 1];  /* e.g. "bootstrapConfig" */
} node_assignment_t;

/**
 * Reads the static address written once by USB (scripts/flash_node.sh)
 * into namespace "network" of the provisioning partition.
 *
 * Returns false when the partition or the namespace is missing, e.g. on a
 * bench board. The caller then passes NULL to eth_manager_init() and the
 * node asks DHCP.
 */
bool node_provisioning_load_static_address(eth_static_address_t *address);

/**
 * Reads the assignment from namespace "assignment" of the provisioning
 * partition, written over HTTP by the deployment (PUT /assignment).
 *
 * Without an assignment the node runs as exhibit "unprovisioned" with its
 * Ethernet MAC as sensor_id, so its MQTT client id stays unique, and with
 * an empty acms_base_url.
 *
 * An assignment stored before acms_path_bootstrap existed keeps its identity
 * and loads with an empty acms_path_bootstrap: the node runs on its cached
 * ACMS config until provision.yml assigns the path.
 */
void node_provisioning_load_assignment(node_assignment_t *assignment);

/* Complete assignment, as PUT /assignment must send it (acms_path_bootstrap
 * required: not empty, no leading '/', printable, max NODE_ASSIGNMENT_PATH_MAX). */
bool node_provisioning_is_valid_assignment(const node_assignment_t *assignment);

/**
 * Validates and writes the assignment. Returns ESP_ERR_INVALID_ARG for
 * values node_provisioning_is_valid_assignment() rejects. Takes effect on
 * the next boot.
 */
esp_err_t node_provisioning_store_assignment(const node_assignment_t *assignment);

#ifdef __cplusplus
}
#endif
