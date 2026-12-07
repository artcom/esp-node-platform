/**
 * ota_http_server — accepts a firmware binary pushed via HTTP POST and
 * streams it straight into the inactive OTA partition via ota_manager, and
 * reports what the node runs via HTTP GET.
 */

#include "ota_http_server.h"
#include "log_manager.h"

#include <stdbool.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ota_http_server";

#define RECV_BUF_SIZE            4096
#define ASSIGNMENT_BODY_MAX_SIZE 512

static ota_http_server_config_t s_cfg;
static httpd_handle_t           s_server = NULL;
static bool                     s_upload_in_progress = false;

static const char *running_image_state_name(void)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK) {
        return "undefined";
    }
    switch (state) {
        case ESP_OTA_IMG_NEW:            return "new";
        case ESP_OTA_IMG_PENDING_VERIFY: return "pending_verify";
        case ESP_OTA_IMG_VALID:          return "valid";
        case ESP_OTA_IMG_INVALID:        return "invalid";
        case ESP_OTA_IMG_ABORTED:        return "aborted";
        default:                         return "undefined";
    }
}

static void reboot_after_response(void)
{
    vTaskDelay(pdMS_TO_TICKS(500)); /* let the response + status publish flush */
    log_manager_flush_now(LOG_MANAGER_FLUSH_TIMEOUT_MS);
    esp_restart();
}

static esp_err_t ota_info_handler(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();

    cJSON *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "project_name", app->project_name);
    cJSON_AddStringToObject(info, "version", app->version);
    cJSON_AddStringToObject(info, "image_state", running_image_state_name());
    cJSON_AddStringToObject(info, "exhibit", s_cfg.assignment->identity.exhibit);
    cJSON_AddStringToObject(info, "sensor_id", s_cfg.assignment->identity.sensor_id);
    cJSON_AddStringToObject(info, "acms_base_url", s_cfg.assignment->acms_base_url);
    cJSON_AddStringToObject(info, "acms_path_bootstrap", s_cfg.assignment->acms_path_bootstrap);
    char *body = cJSON_PrintUnformatted(info);
    cJSON_Delete(info);

    if (!body) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return ESP_OK;
}

static esp_err_t ota_upload_handler(httpd_req_t *req)
{
    if (s_upload_in_progress) {
        ESP_LOGW(TAG, "Rejecting upload — one is already in progress");
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "OTA already in progress\n");
        return ESP_OK;
    }

    if (req->content_len == 0) {
        httpd_resp_set_status(req, "411 Length Required");
        httpd_resp_sendstr(req, "Content-Length is required\n");
        return ESP_OK;
    }

    s_upload_in_progress = true;
    size_t total = req->content_len;
    ESP_LOGI(TAG, "OTA upload starting: %u bytes", (unsigned)total);
    if (s_cfg.status_cb) s_cfg.status_cb("ota_starting", 0, NULL);

    esp_err_t err = ota_manager_begin();
    if (err != ESP_OK) {
        s_upload_in_progress = false;
        if (s_cfg.status_cb) s_cfg.status_cb("error", 0, esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to begin OTA");
        return ESP_OK;
    }

    static char buf[RECV_BUF_SIZE];
    size_t received = 0;
    int    last_pct = -1;

    while (received < total) {
        size_t to_read = (total - received) < RECV_BUF_SIZE ? (total - received) : RECV_BUF_SIZE;
        int r = httpd_req_recv(req, buf, to_read);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue; /* retry */
            }
            ESP_LOGE(TAG, "httpd_req_recv failed: %d", r);
            ota_manager_abort();
            s_upload_in_progress = false;
            if (s_cfg.status_cb) s_cfg.status_cb("error", 0, "recv failed");
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Upload interrupted");
            return ESP_OK;
        }

        err = ota_manager_write(buf, (size_t)r);
        if (err != ESP_OK) {
            ota_manager_abort();
            s_upload_in_progress = false;
            if (s_cfg.status_cb) s_cfg.status_cb("error", 0, esp_err_to_name(err));
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Flash write failed");
            return ESP_OK;
        }

        received += (size_t)r;
        int pct = (int)((received * 100) / total);
        if (pct / 10 > last_pct / 10) {
            last_pct = pct;
            ESP_LOGI(TAG, "OTA progress: %d%%", pct);
            if (s_cfg.status_cb) s_cfg.status_cb("receiving", pct, NULL);
        }
    }

    err = ota_manager_end();
    s_upload_in_progress = false;
    if (err != ESP_OK) {
        if (s_cfg.status_cb) s_cfg.status_cb("error", 0, esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to finalise OTA");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "OTA upload complete — rebooting");
    if (s_cfg.status_cb) s_cfg.status_cb("rebooting", 100, NULL);
    httpd_resp_sendstr(req, "OK - rebooting\n");
    reboot_after_response();
    return ESP_OK; /* unreached */
}

static bool receive_body(httpd_req_t *req, char *body, size_t body_size)
{
    size_t received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, body + received, req->content_len - received);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return false;
        }
        received += (size_t)r;
    }
    body[received] = '\0';
    return received < body_size;
}

static bool copy_json_string(const cJSON *json, const char *key, char *value, size_t value_size)
{
    const cJSON *item = cJSON_GetObjectItem(json, key);
    if (!cJSON_IsString(item) || strlen(item->valuestring) >= value_size) {
        return false;
    }
    strcpy(value, item->valuestring);
    return true;
}

static bool parse_assignment(const char *body, node_assignment_t *assignment)
{
    cJSON *json = cJSON_Parse(body);
    if (!json) {
        return false;
    }
    bool complete =
        copy_json_string(json, "exhibit", assignment->identity.exhibit,
                         sizeof(assignment->identity.exhibit)) &&
        copy_json_string(json, "sensor_id", assignment->identity.sensor_id,
                         sizeof(assignment->identity.sensor_id)) &&
        copy_json_string(json, "acms_base_url", assignment->acms_base_url,
                         sizeof(assignment->acms_base_url)) &&
        copy_json_string(json, "acms_path_bootstrap", assignment->acms_path_bootstrap,
                         sizeof(assignment->acms_path_bootstrap));
    cJSON_Delete(json);
    return complete && node_provisioning_is_valid_assignment(assignment);
}

static esp_err_t assignment_handler(httpd_req_t *req)
{
    if (s_upload_in_progress) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "OTA in progress\n");
        return ESP_OK;
    }
    if (req->content_len == 0 || req->content_len >= ASSIGNMENT_BODY_MAX_SIZE) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body must be a JSON object below 512 bytes");
        return ESP_OK;
    }

    char body[ASSIGNMENT_BODY_MAX_SIZE];
    if (!receive_body(req, body, sizeof(body))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body incomplete");
        return ESP_OK;
    }

    node_assignment_t assignment = {0};
    if (!parse_assignment(body, &assignment)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Needs exhibit and sensor_id (A-Z a-z 0-9 _ -, max 24/16) "
                            "and acms_base_url (http:// or https://) "
                            "and acms_path_bootstrap (no leading /, max 95)");
        return ESP_OK;
    }

    esp_err_t err = node_provisioning_store_assignment(&assignment);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Storing the assignment failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        return ESP_OK;
    }

    ESP_LOGI(TAG, "New assignment stored — rebooting");
    httpd_resp_sendstr(req, "OK - rebooting\n");
    reboot_after_response();
    return ESP_OK; /* unreached */
}

esp_err_t ota_http_server_start(const ota_http_server_config_t *config)
{
    s_cfg = *config;

    httpd_config_t httpd_cfg = HTTPD_DEFAULT_CONFIG();
    httpd_cfg.server_port = config->port;
    httpd_cfg.stack_size  = 8192;

    esp_err_t err = httpd_start(&s_server, &httpd_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t handlers[] = {
        { .uri = config->update_uri, .method = HTTP_POST, .handler = ota_upload_handler },
        { .uri = config->info_uri,   .method = HTTP_GET,  .handler = ota_info_handler },
        { .uri = config->assignment_uri, .method = HTTP_PUT, .handler = assignment_handler },
    };
    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
        err = httpd_register_uri_handler(s_server, &handlers[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "httpd_register_uri_handler %s failed: %s",
                     handlers[i].uri, esp_err_to_name(err));
            return err;
        }
    }

    ESP_LOGI(TAG, "OTA push server listening on port %u, update %s, info %s, assignment %s",
             (unsigned)config->port, config->update_uri, config->info_uri, config->assignment_uri);
    return ESP_OK;
}
