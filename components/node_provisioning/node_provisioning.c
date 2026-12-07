#include "node_provisioning.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "node_provisioning";

#define NETWORK_NAMESPACE    "network"
#define ASSIGNMENT_NAMESPACE "assignment"
#define IPV4_TEXT_MAX        15

static bool is_acms_path(const char *value);
static bool is_valid_identity_and_url(const node_assignment_t *assignment);

static esp_err_t open_provisioning_namespace(const char *namespace_name, nvs_open_mode_t mode,
                                             nvs_handle_t *handle)
{
    esp_err_t err = nvs_flash_init_partition(NODE_PROVISIONING_PARTITION);
    if (err != ESP_OK) {
        return err;
    }
    return nvs_open_from_partition(NODE_PROVISIONING_PARTITION, namespace_name, mode, handle);
}

static esp_err_t read_string(nvs_handle_t handle, const char *key, char *value, size_t value_size)
{
    size_t length = value_size;
    return nvs_get_str(handle, key, value, &length);
}

static esp_err_t read_ipv4(nvs_handle_t handle, const char *key, esp_ip4_addr_t *address)
{
    char text[IPV4_TEXT_MAX + 1];
    esp_err_t err = read_string(handle, key, text, sizeof(text));
    if (err != ESP_OK) {
        return err;
    }
    return esp_netif_str_to_ip4(text, address);
}

bool node_provisioning_load_static_address(eth_static_address_t *address)
{
    nvs_handle_t handle;
    esp_err_t err = open_provisioning_namespace(NETWORK_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        err = read_ipv4(handle, "ip", &address->ip);
        if (err == ESP_OK) err = read_ipv4(handle, "netmask", &address->netmask);
        if (err == ESP_OK) err = read_ipv4(handle, "gateway", &address->gateway);
        if (err == ESP_OK) err = read_ipv4(handle, "dns", &address->dns);
        nvs_close(handle);
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "No static address in partition \"%s\" (%s) — using DHCP. "
                      "Flash this node once by USB with scripts/flash_node.sh",
                 NODE_PROVISIONING_PARTITION, esp_err_to_name(err));
        return false;
    }
    return true;
}

static esp_err_t read_assignment(node_assignment_t *assignment)
{
    nvs_handle_t handle;
    esp_err_t err = open_provisioning_namespace(ASSIGNMENT_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = read_string(handle, "exhibit", assignment->identity.exhibit,
                      sizeof(assignment->identity.exhibit));
    if (err == ESP_OK) {
        err = read_string(handle, "sensor_id", assignment->identity.sensor_id,
                          sizeof(assignment->identity.sensor_id));
    }
    if (err == ESP_OK) {
        err = read_string(handle, "acms_base_url", assignment->acms_base_url,
                          sizeof(assignment->acms_base_url));
    }
    bool has_bootstrap_path = false;
    if (err == ESP_OK) {
        /* Optional: assignments from before esp-node-platform v4.0.0 lack it. */
        esp_err_t path_err = read_string(handle, "acms_bootstrap", assignment->acms_path_bootstrap,
                                         sizeof(assignment->acms_path_bootstrap));
        has_bootstrap_path = path_err == ESP_OK;
        if (path_err == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "Assignment has no ACMS bootstrap path — running on cached ACMS config. "
                          "Assign it with provision.yml from esp-deployment");
        } else if (path_err != ESP_OK) {
            err = path_err;
        }
    }
    nvs_close(handle);

    if (err != ESP_OK) {
        return err;
    }
    if (!has_bootstrap_path) {
        assignment->acms_path_bootstrap[0] = '\0';
    }
    bool valid = is_valid_identity_and_url(assignment)
              && (!has_bootstrap_path || is_acms_path(assignment->acms_path_bootstrap));
    return valid ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static void fill_unassigned(node_assignment_t *assignment)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_ETH);

    memset(assignment, 0, sizeof(*assignment));
    strncpy(assignment->identity.exhibit, NODE_IDENTITY_UNASSIGNED_EXHIBIT,
            sizeof(assignment->identity.exhibit) - 1);
    snprintf(assignment->identity.sensor_id, sizeof(assignment->identity.sensor_id),
             "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void node_provisioning_load_assignment(node_assignment_t *assignment)
{
    memset(assignment, 0, sizeof(*assignment));

    esp_err_t err = read_assignment(assignment);
    if (err == ESP_OK) {
        return;
    }

    fill_unassigned(assignment);
    ESP_LOGW(TAG, "No assignment in partition \"%s\" (%s) — running as %s/%s without ACMS. "
                  "Assign it with provision.yml from esp-deployment",
             NODE_PROVISIONING_PARTITION, esp_err_to_name(err),
             assignment->identity.exhibit, assignment->identity.sensor_id);
}

static bool is_identity_value(const char *value, size_t max_length)
{
    size_t length = strnlen(value, max_length + 1);
    if (length == 0 || length > max_length) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        if (!isalnum((unsigned char)value[i]) && value[i] != '_' && value[i] != '-') {
            return false;
        }
    }
    return true;
}

static bool is_http_url(const char *value)
{
    size_t length = strnlen(value, NODE_ASSIGNMENT_URL_MAX + 1);
    if (length > NODE_ASSIGNMENT_URL_MAX) {
        return false;
    }
    bool has_http_scheme = strncmp(value, "http://", 7) == 0 || strncmp(value, "https://", 8) == 0;
    if (!has_http_scheme) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        if (!isgraph((unsigned char)value[i])) {
            return false;
        }
    }
    return true;
}

static bool is_acms_path(const char *value)
{
    size_t length = strnlen(value, NODE_ASSIGNMENT_PATH_MAX + 1);
    if (length == 0 || length > NODE_ASSIGNMENT_PATH_MAX || value[0] == '/') {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        if (!isgraph((unsigned char)value[i])) {
            return false;
        }
    }
    return true;
}

static bool is_valid_identity_and_url(const node_assignment_t *assignment)
{
    return is_identity_value(assignment->identity.exhibit, NODE_IDENTITY_EXHIBIT_MAX)
        && is_identity_value(assignment->identity.sensor_id, NODE_IDENTITY_SENSOR_ID_MAX)
        && is_http_url(assignment->acms_base_url);
}

bool node_provisioning_is_valid_assignment(const node_assignment_t *assignment)
{
    return is_valid_identity_and_url(assignment) && is_acms_path(assignment->acms_path_bootstrap);
}

esp_err_t node_provisioning_store_assignment(const node_assignment_t *assignment)
{
    if (!node_provisioning_is_valid_assignment(assignment)) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = open_provisioning_namespace(ASSIGNMENT_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(handle, "exhibit", assignment->identity.exhibit);
    if (err == ESP_OK) err = nvs_set_str(handle, "sensor_id", assignment->identity.sensor_id);
    if (err == ESP_OK) err = nvs_set_str(handle, "acms_base_url", assignment->acms_base_url);
    if (err == ESP_OK) err = nvs_set_str(handle, "acms_bootstrap", assignment->acms_path_bootstrap);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Assigned %s/%s, ACMS %s %s", assignment->identity.exhibit,
                 assignment->identity.sensor_id, assignment->acms_base_url,
                 assignment->acms_path_bootstrap);
    }
    return err;
}
