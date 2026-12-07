/**
 * mqtt_manager — MQTT client for outbound status publishing, plus an
 * optional single inbound subscription for config-change
 * notifications (topic_config_change / config_change_cb). OTA itself
 * still arrives via ota_http_server (a deployment server POSTs the
 * firmware directly) — this is not a return to MQTT-triggered OTA.
 */

#include "mqtt_manager.h"

#include <string.h>
#include <stdlib.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "esp_system.h"
#include "mqtt_client.h"
#include "cJSON.h"

static const char *TAG = "mqtt_manager";

/* ── Private state ───────────────────────────────────────────────── */

static EventGroupHandle_t        s_event_group;
#define MQTT_CONNECTED_BIT  BIT0

static esp_mqtt_client_handle_t  s_client      = NULL;
static bool                      s_started     = false;

/* Internal copy of config (strings are literals from main.c except
 * device_id which is strncpy'd into s_device_id below).             */
static mqtt_manager_config_t     s_cfg;
static char                      s_device_id[64];

/* ── Helpers ─────────────────────────────────────────────────────── */

static void publish_version(void)
{
    mqtt_manager_publish_exactly_once_retained(s_cfg.topic_version,
                                               s_cfg.firmware_version, 0);
}

/* ── Event handler ───────────────────────────────────────────────── */

static void mqtt_event_handler(void *arg, esp_event_base_t base,
                                int32_t id, void *data)
{
    esp_mqtt_event_handle_t ev = data;

    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Connected to broker");
        xEventGroupSetBits(s_event_group, MQTT_CONNECTED_BIT);
        if (s_cfg.topic_config_change && s_cfg.config_change_cb) {
            esp_mqtt_client_subscribe(s_client, s_cfg.topic_config_change, 1);
            ESP_LOGI(TAG, "Subscribed to %s", s_cfg.topic_config_change);
        }
        publish_version();
        mqtt_manager_publish_status("idle", 0, NULL);
        break;

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Disconnected from broker");
        xEventGroupClearBits(s_event_group, MQTT_CONNECTED_BIT);
        break;

    case MQTT_EVENT_DATA:
        if (s_cfg.config_change_cb && s_cfg.topic_config_change &&
            ev->topic_len > 0 &&
            strncmp(ev->topic, s_cfg.topic_config_change, ev->topic_len) == 0) {
            s_cfg.config_change_cb(ev->data, ev->data_len);
        }
        break;

    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT error");
        break;

    default:
        break;
    }
}

/* ── Public API ──────────────────────────────────────────────────── */

void mqtt_manager_init(const mqtt_manager_config_t *config)
{
    if (s_started) return; /* idempotent */

    s_event_group = xEventGroupCreate();

    /* Copy config; strncpy device_id into our own buffer */
    s_cfg = *config;
    strncpy(s_device_id, config->device_id, sizeof(s_device_id));
    s_device_id[sizeof(s_device_id) - 1] = '\0';
    s_cfg.device_id = s_device_id;

    ESP_LOGI(TAG, "Connecting to %s as %s", config->broker_uri, s_device_id);

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri    = s_cfg.broker_uri,
        .credentials.client_id = s_device_id,
        .task.priority         = 10,
        .buffer.size           = 2048,
        .network.timeout_ms    = 1000,
    };

    s_client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                   mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_client);

    s_started = true;
}

bool mqtt_manager_is_started(void)
{
    return s_started;
}

bool mqtt_manager_wait_for_connection(uint32_t timeout_ms)
{
    if (!s_started) return false;
    if (timeout_ms == 0) {
        /* Non-blocking check */
        return (xEventGroupGetBits(s_event_group) & MQTT_CONNECTED_BIT) != 0;
    }
    EventBits_t bits = xEventGroupWaitBits(s_event_group, MQTT_CONNECTED_BIT,
                                           pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & MQTT_CONNECTED_BIT) != 0;
}

void mqtt_manager_publish_status(const char *state, int progress,
                                 const char *error)
{
    if (!s_client) return; /* called before MQTT is ready — ignore */

    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "device_id",        s_device_id);
    cJSON_AddStringToObject(json, "firmware_version", s_cfg.firmware_version);
    cJSON_AddStringToObject(json, "state",            state);
    cJSON_AddNumberToObject(json, "progress",         progress);
    if (error) cJSON_AddStringToObject(json, "error", error);
    cJSON_AddNumberToObject(json, "free_heap",
                            (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(json, "uptime_ms",
                            (double)(xTaskGetTickCount() * portTICK_PERIOD_MS));

    char *str = cJSON_PrintUnformatted(json);
    if (str) {
        mqtt_manager_publish_exactly_once(s_cfg.topic_status, str, 0);
        free(str);
    }
    cJSON_Delete(json);
}

int mqtt_manager_publish_fast(const char *topic, const char *data, int len)
{
    if (!s_client) return -1;
    return esp_mqtt_client_publish(s_client, topic, data, len, 0, 0);
}

int mqtt_manager_publish_reliable(const char *topic, const char *data,
                                  int len, bool retain)
{
    if (!s_client) return -1;
    return esp_mqtt_client_publish(s_client, topic, data, len, 1, retain ? 1 : 0);
}

int mqtt_manager_publish_exactly_once(const char *topic, const char *data,
                                      int len)
{
    if (!s_client) return -1;
    return esp_mqtt_client_publish(s_client, topic, data, len, 2, 0);
}

int mqtt_manager_publish_exactly_once_retained(const char *topic,
                                               const char *data, int len)
{
    if (!s_client) return -1;
    return esp_mqtt_client_publish(s_client, topic, data, len, 2, 1);
}
