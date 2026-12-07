/**
 * config_manager — ACMS config client.
 *
 * Owns the effective runtime config (MQTT broker URI, MQTT topic base,
 * LD2410 tuning, log server URL, NTP server), sourced with this precedence: freshest ACMS fetch >
 * NVS-cached last-known-good > compiled-in default (passed in by main.cpp
 * at config_manager_init() time). The appConfig path comes from
 * bootstrapConfig (espNodes.<node_type>.appConfigPath), so the config repo
 * owns its layout; so does the log config (espNodes.log), shared by every
 * node. Fetching is driven by the caller
 * (main.cpp, on boot and on a relevant onConfigurationChange broadcast) —
 * this module doesn't poll or hold a background task.
 */

#include "config_manager.h"

#include <ctype.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "esp_log.h"
#include "esp_http_client.h"
#include "nvs.h"
#include "cJSON.h"

static const char *TAG = "config_manager";

#define NVS_NAMESPACE      "runtime_cfg"
#define NVS_KEY_BOOTSTRAP    "bootstrap_json"
#define NVS_KEY_APP   "app_json"

#define HTTP_TIMEOUT_MS    5000

typedef struct {
    char    broker_uri[128];
    char    config_change_topic[96];
    char    topic_base[96];
    bool    use_20cm_resolution;
    uint8_t max_distance_gates;
    uint8_t no_presence_timeout_sec;
    bool    bluetooth_enabled;
    uint8_t moving_sensitivity[CONFIG_MANAGER_GATE_COUNT];
    uint8_t stationary_sensitivity[CONFIG_MANAGER_GATE_COUNT];
    char    log_server_url[160];
    char    ntp_server[64];
    char    timezone[64];
} effective_config_t;

static effective_config_t s_cfg;
static char s_acms_base_url[128];
static char s_acms_path_bootstrap[CONFIG_MANAGER_PATH_MAX + 1];
static char s_acms_path_app[CONFIG_MANAGER_PATH_MAX + 1];  /* resolved from bootstrapConfig */
static char s_node_type[32];
static char s_exhibit[32];
static char s_expected_sensor_id[16];

static void copy_string(char *dest, size_t dest_size, const char *src)
{
    strncpy(dest, src ? src : "", dest_size - 1);
    dest[dest_size - 1] = '\0';
}

/* ── appConfig path from bootstrapConfig ────────────────────────────── */

/* Expands {exhibit} and {sensorId} in `path_template` into `out`. Returns
 * false for an unknown placeholder, an empty or too long result, a leading
 * '/' or a non-printable character. */
static bool expand_app_path(const char *path_template, char *out, size_t out_size)
{
    static const struct { const char *name; const char *value; } placeholders[] = {
        { "{exhibit}",  s_exhibit },
        { "{sensorId}", s_expected_sensor_id },
    };

    size_t length = 0;
    const char *p = path_template;
    while (*p) {
        const char *value = NULL;
        size_t name_length = 0;
        if (*p == '{') {
            for (size_t i = 0; i < sizeof(placeholders) / sizeof(placeholders[0]); i++) {
                size_t n = strlen(placeholders[i].name);
                if (strncmp(p, placeholders[i].name, n) == 0) {
                    value = placeholders[i].value;
                    name_length = n;
                    break;
                }
            }
            if (!value) {
                return false;
            }
        }

        const char *chunk = value ? value : p;
        size_t chunk_length = value ? strlen(value) : 1;
        if (length + chunk_length >= out_size) {
            return false;
        }
        memcpy(out + length, chunk, chunk_length);
        length += chunk_length;
        p += value ? name_length : 1;
    }
    out[length] = '\0';

    if (length == 0 || out[0] == '/') {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        if (!isgraph((unsigned char)out[i])) {
            return false;
        }
    }
    return true;
}

/* Sets s_acms_path_app from bootstrapConfig's espNodes.<node_type>.appConfigPath.
 * Without a usable entry the path is cleared, so no stale document is fetched. */
static void resolve_app_path(const cJSON *bootstrap_root, bool *app_path_changed)
{
    char resolved[sizeof(s_acms_path_app)] = "";

    const cJSON *nodes = cJSON_GetObjectItem(bootstrap_root, "espNodes");
    const cJSON *node = cJSON_GetObjectItem(nodes, s_node_type);
    const cJSON *path_template = cJSON_GetObjectItem(node, "appConfigPath");
    if (!cJSON_IsString(path_template) || !path_template->valuestring) {
        ESP_LOGW(TAG, "bootstrapConfig has no espNodes.%s.appConfigPath — no appConfig to fetch",
                 s_node_type);
    } else if (!expand_app_path(path_template->valuestring, resolved, sizeof(resolved))) {
        ESP_LOGW(TAG, "bootstrapConfig espNodes.%s.appConfigPath \"%s\" is invalid "
                      "(placeholders: {exhibit}, {sensorId}; no leading '/'; max %d chars)",
                 s_node_type, path_template->valuestring, CONFIG_MANAGER_PATH_MAX);
        resolved[0] = '\0';
    }

    if (strcmp(s_acms_path_app, resolved) != 0) {
        if (app_path_changed) {
            *app_path_changed = true;
        }
        ESP_LOGI(TAG, "appConfig path: %s", resolved[0] ? resolved : "(none)");
    }
    copy_string(s_acms_path_app, sizeof(s_acms_path_app), resolved);
}

/* ── JSON application (tolerant of missing fields) ──────────────────── */

static void apply_string(const cJSON *object, const char *key, char *dest, size_t dest_size,
                         bool *changed)
{
    const cJSON *item = cJSON_GetObjectItem(object, key);
    if (!cJSON_IsString(item) || !item->valuestring) {
        return;
    }
    if (changed && strncmp(dest, item->valuestring, dest_size - 1) != 0) {
        *changed = true;
    }
    copy_string(dest, dest_size, item->valuestring);
}

/* bootstrapConfig espNodes.log: shared by every ESP node, so it lives next to
 * the node types instead of in each appConfig. */
static void apply_log_json(const cJSON *bootstrap_root, bool *log_config_changed)
{
    const cJSON *nodes = cJSON_GetObjectItem(bootstrap_root, "espNodes");
    const cJSON *log_cfg = cJSON_GetObjectItem(nodes, "log");
    if (!cJSON_IsObject(log_cfg)) {
        ESP_LOGW(TAG, "bootstrapConfig has no espNodes.log — no log server, default NTP/timezone");
        return;
    }
    apply_string(log_cfg, "serverUrl", s_cfg.log_server_url, sizeof(s_cfg.log_server_url),
                 log_config_changed);
    apply_string(log_cfg, "ntpServer", s_cfg.ntp_server, sizeof(s_cfg.ntp_server),
                 log_config_changed);
    apply_string(log_cfg, "timezone", s_cfg.timezone, sizeof(s_cfg.timezone),
                 log_config_changed);
}

static void apply_bootstrap_json(const char *json_str, bool *broker_changed,
                                 bool *config_change_topic_changed, bool *app_path_changed,
                                 bool *log_config_changed)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        ESP_LOGW(TAG, "bootstrapConfig: invalid JSON, ignoring");
        return;
    }

    resolve_app_path(root, app_path_changed);
    apply_log_json(root, log_config_changed);

    /* Real ACMS bootstrapConfig uses "tcpBrokerUri" with a "tcp://" scheme
     * (distinguishing it from the sibling "wsBrokerUri" for browser
     * clients) — translate to "mqtt://" for esp-mqtt's URI parser. */
    cJSON *broker = cJSON_GetObjectItem(root, "tcpBrokerUri");
    if (cJSON_IsString(broker) && broker->valuestring) {
        const char *uri = broker->valuestring;
        char translated[sizeof(s_cfg.broker_uri)];
        if (strncmp(uri, "tcp://", 6) == 0) {
            snprintf(translated, sizeof(translated), "mqtt://%s", uri + 6);
            uri = translated;
        }
        if (broker_changed && strcmp(s_cfg.broker_uri, uri) != 0) {
            *broker_changed = true;
        }
        strncpy(s_cfg.broker_uri, uri, sizeof(s_cfg.broker_uri) - 1);
        s_cfg.broker_uri[sizeof(s_cfg.broker_uri) - 1] = '\0';
    }

    const cJSON *topics = cJSON_GetObjectItem(root, "topics");
    const cJSON *change_topic = cJSON_GetObjectItem(topics, "onConfigurationChange");
    if (cJSON_IsString(change_topic) && change_topic->valuestring) {
        if (config_change_topic_changed &&
            strcmp(s_cfg.config_change_topic, change_topic->valuestring) != 0) {
            *config_change_topic_changed = true;
        }
        copy_string(s_cfg.config_change_topic, sizeof(s_cfg.config_change_topic),
                    change_topic->valuestring);
    } else {
        ESP_LOGW(TAG, "bootstrapConfig has no topics.onConfigurationChange — "
                      "config changes apply only at boot");
    }

    cJSON_Delete(root);
}

static void apply_app_json(const char *json_str, bool *topic_base_changed,
                           bool *sensor_tuning_changed)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        ESP_LOGW(TAG, "appConfig: invalid JSON, ignoring");
        return;
    }

    cJSON *topic_base = cJSON_GetObjectItem(root, "mqttTopicBase");
    if (cJSON_IsString(topic_base) && topic_base->valuestring) {
        if (topic_base_changed && strcmp(s_cfg.topic_base, topic_base->valuestring) != 0) {
            *topic_base_changed = true;
        }
        strncpy(s_cfg.topic_base, topic_base->valuestring, sizeof(s_cfg.topic_base) - 1);
        s_cfg.topic_base[sizeof(s_cfg.topic_base) - 1] = '\0';
    }

    cJSON *sensor = cJSON_GetObjectItem(root, "sensor");
    if (cJSON_IsObject(sensor)) {
        cJSON *res = cJSON_GetObjectItem(sensor, "zoneResolutionCm");
        if (cJSON_IsNumber(res)) {
            bool use_20cm = (res->valueint == 20);
            if (sensor_tuning_changed && use_20cm != s_cfg.use_20cm_resolution) {
                *sensor_tuning_changed = true;
            }
            s_cfg.use_20cm_resolution = use_20cm;
        }

        cJSON *gates = cJSON_GetObjectItem(sensor, "maxDistanceGates");
        if (cJSON_IsNumber(gates)) {
            uint8_t g = (uint8_t)gates->valueint;
            if (sensor_tuning_changed && g != s_cfg.max_distance_gates) {
                *sensor_tuning_changed = true;
            }
            s_cfg.max_distance_gates = g;
        }

        cJSON *no_presence = cJSON_GetObjectItem(sensor, "noPresenceTimeoutSec");
        if (cJSON_IsNumber(no_presence)) {
            uint8_t t = (uint8_t)no_presence->valueint;
            if (sensor_tuning_changed && t != s_cfg.no_presence_timeout_sec) {
                *sensor_tuning_changed = true;
            }
            s_cfg.no_presence_timeout_sec = t;
        }

        cJSON *bt = cJSON_GetObjectItem(sensor, "bluetoothEnabled");
        if (cJSON_IsBool(bt)) {
            bool b = cJSON_IsTrue(bt);
            if (sensor_tuning_changed && b != s_cfg.bluetooth_enabled) {
                *sensor_tuning_changed = true;
            }
            s_cfg.bluetooth_enabled = b;
        }

        cJSON *moving = cJSON_GetObjectItem(sensor, "movingSensitivity");
        if (cJSON_IsArray(moving) && cJSON_GetArraySize(moving) == CONFIG_MANAGER_GATE_COUNT) {
            for (int i = 0; i < CONFIG_MANAGER_GATE_COUNT; i++) {
                uint8_t v = (uint8_t)cJSON_GetArrayItem(moving, i)->valueint;
                if (sensor_tuning_changed && v != s_cfg.moving_sensitivity[i]) {
                    *sensor_tuning_changed = true;
                }
                s_cfg.moving_sensitivity[i] = v;
            }
        }

        cJSON *stationary = cJSON_GetObjectItem(sensor, "stationarySensitivity");
        if (cJSON_IsArray(stationary) && cJSON_GetArraySize(stationary) == CONFIG_MANAGER_GATE_COUNT) {
            for (int i = 0; i < CONFIG_MANAGER_GATE_COUNT; i++) {
                uint8_t v = (uint8_t)cJSON_GetArrayItem(stationary, i)->valueint;
                if (sensor_tuning_changed && v != s_cfg.stationary_sensitivity[i]) {
                    *sensor_tuning_changed = true;
                }
                s_cfg.stationary_sensitivity[i] = v;
            }
        }
    }

    cJSON_Delete(root);
}

/* ── NVS cache ───────────────────────────────────────────────────────── */

static char *nvs_load_str(nvs_handle_t handle, const char *key)
{
    size_t len = 0;
    if (nvs_get_str(handle, key, NULL, &len) != ESP_OK || len == 0) {
        return NULL;
    }
    char *buf = malloc(len);
    if (!buf) return NULL;
    if (nvs_get_str(handle, key, buf, &len) != ESP_OK) {
        free(buf);
        return NULL;
    }
    return buf;
}

static void nvs_save_str(const char *key, const char *value)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to open NVS namespace for writing");
        return;
    }
    nvs_set_str(handle, key, value);
    nvs_commit(handle);
    nvs_close(handle);
}

/* ── HTTP fetch ──────────────────────────────────────────────────────── */

/* Caller must free() the returned buffer. Returns NULL on any failure. */
static char *http_get(const char *url)
{
    esp_http_client_config_t http_cfg = {
        .url        = url,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .method     = HTTP_METHOD_GET,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (!client) return NULL;

    char *buf = NULL;

    if (esp_http_client_open(client, 0) != ESP_OK) {
        ESP_LOGW(TAG, "HTTP open failed: %s", url);
        goto cleanup;
    }

    int content_length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP GET %s -> status %d", url, status);
        esp_http_client_close(client);
        goto cleanup;
    }

    /* content_length may be -1 (unknown/chunked) — start with a reasonable
     * capacity and grow as needed. */
    int capacity = (content_length > 0) ? (content_length + 1) : 1024;
    buf = malloc(capacity);
    if (!buf) {
        esp_http_client_close(client);
        goto cleanup;
    }

    int total = 0;
    while (1) {
        if (total + 512 > capacity) {
            capacity *= 2;
            char *grown = realloc(buf, capacity);
            if (!grown) {
                free(buf);
                buf = NULL;
                break;
            }
            buf = grown;
        }
        int r = esp_http_client_read(client, buf + total, capacity - total - 1);
        if (r < 0) {
            free(buf);
            buf = NULL;
            break;
        }
        if (r == 0) break; /* EOF */
        total += r;
    }
    if (buf) buf[total] = '\0';

    esp_http_client_close(client);

cleanup:
    esp_http_client_cleanup(client);
    return buf;
}

static void build_url(char *out, size_t out_len, const char *path)
{
    /* TODO: confirm against the real ACMS API — this assumes a simple
     * "{base}/{path}" REST convention and no authentication. */
    size_t base_len = strlen(s_acms_base_url);
    bool base_has_trailing_slash = base_len > 0 && s_acms_base_url[base_len - 1] == '/';
    snprintf(out, out_len, "%s%s%s", s_acms_base_url, base_has_trailing_slash ? "" : "/", path);
}

/* ── Public API ──────────────────────────────────────────────────────── */

void config_manager_init(const config_manager_config_t *config)
{
    copy_string(s_acms_base_url, sizeof(s_acms_base_url), config->acms_base_url);
    copy_string(s_acms_path_bootstrap, sizeof(s_acms_path_bootstrap), config->acms_path_bootstrap);
    copy_string(s_node_type, sizeof(s_node_type), config->node_type);
    copy_string(s_exhibit, sizeof(s_exhibit), config->exhibit);
    copy_string(s_expected_sensor_id, sizeof(s_expected_sensor_id), config->expected_sensor_id);
    s_acms_path_app[0] = '\0';  /* resolved from bootstrapConfig (NVS cache below, or fetch) */

    /* Compiled-in defaults first */
    s_cfg.broker_uri[0] = '\0';
    s_cfg.config_change_topic[0] = '\0';
    strncpy(s_cfg.topic_base, config->default_topic_base, sizeof(s_cfg.topic_base) - 1);
    s_cfg.topic_base[sizeof(s_cfg.topic_base) - 1] = '\0';
    s_cfg.use_20cm_resolution = config->default_use_20cm_resolution;
    s_cfg.max_distance_gates  = config->default_max_distance_gates;
    s_cfg.no_presence_timeout_sec = config->default_no_presence_timeout_sec;
    s_cfg.bluetooth_enabled = config->default_bluetooth_enabled;
    memcpy(s_cfg.moving_sensitivity, config->default_moving_sensitivity,
           sizeof(s_cfg.moving_sensitivity));
    memcpy(s_cfg.stationary_sensitivity, config->default_stationary_sensitivity,
           sizeof(s_cfg.stationary_sensitivity));
    s_cfg.log_server_url[0] = '\0';
    strncpy(s_cfg.ntp_server, config->default_ntp_server, sizeof(s_cfg.ntp_server) - 1);
    s_cfg.ntp_server[sizeof(s_cfg.ntp_server) - 1] = '\0';
    strncpy(s_cfg.timezone, config->default_timezone, sizeof(s_cfg.timezone) - 1);
    s_cfg.timezone[sizeof(s_cfg.timezone) - 1] = '\0';

    /* Overlay with whatever's cached in NVS from a previous successful fetch */
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        char *bootstrap = nvs_load_str(handle, NVS_KEY_BOOTSTRAP);
        if (bootstrap) {
            apply_bootstrap_json(bootstrap, NULL, NULL, NULL, NULL);
            free(bootstrap);
            ESP_LOGI(TAG, "Loaded cached bootstrapConfig from NVS");
        }

        char *app = nvs_load_str(handle, NVS_KEY_APP);
        if (app) {
            apply_app_json(app, NULL, NULL);
            free(app);
            ESP_LOGI(TAG, "Loaded cached appConfig from NVS");
        }

        nvs_close(handle);
    } else {
        ESP_LOGI(TAG, "No cached config in NVS — using compiled-in defaults");
    }
}

bool config_manager_fetch(config_manager_fetch_result_t *out_result)
{
    config_manager_fetch_result_t local = {0};
    bool any_success = false;
    char url[192];

    if (s_acms_base_url[0] == '\0' || s_acms_path_bootstrap[0] == '\0') {
        ESP_LOGW(TAG, "No ACMS URL or bootstrap path assigned — skipping fetch");
        if (out_result) *out_result = local;
        return false;
    }

    build_url(url, sizeof(url), s_acms_path_bootstrap);
    char *bootstrap_body = http_get(url);
    if (bootstrap_body) {
        apply_bootstrap_json(bootstrap_body, &local.broker_changed,
                             &local.config_change_topic_changed, &local.app_path_changed,
                             &local.log_config_changed);
        nvs_save_str(NVS_KEY_BOOTSTRAP, bootstrap_body);
        free(bootstrap_body);
        any_success = true;
    } else {
        ESP_LOGW(TAG, "Failed to fetch %s — keeping current config", s_acms_path_bootstrap);
    }

    if (s_acms_path_app[0] == '\0') {
        ESP_LOGW(TAG, "No appConfig path known (bootstrapConfig espNodes.%s.appConfigPath) — "
                      "skipping appConfig", s_node_type);
        if (out_result) *out_result = local;
        return any_success;
    }

    build_url(url, sizeof(url), s_acms_path_app);
    char *app_body = http_get(url);
    if (app_body) {
        apply_app_json(app_body, &local.topic_base_changed, &local.sensor_tuning_changed);
        nvs_save_str(NVS_KEY_APP, app_body);
        free(app_body);
        any_success = true;
    } else {
        ESP_LOGW(TAG, "Failed to fetch %s — keeping current config", s_acms_path_app);
    }

    if (out_result) *out_result = local;
    return any_success;
}

/* onConfigurationChange broadcasts name the changed files in the config repo,
 * e.g. {"changedFiles":["bootstrapConfig.json"]}, while the GET path has no
 * file name: a document is either "<path>.json" or a folder
 * "<path>/index.json" (content/<exhibit>/proximitySensor1/index.json). Match
 * the exact path or either of those two files. */
static bool path_matches(const char *changed_path, const char *watched_path)
{
    static const char *const FILE_SUFFIXES[] = { "", ".json", "/index.json" };
    size_t watched_len = strlen(watched_path);

    if (strncmp(changed_path, watched_path, watched_len) != 0) {
        return false;
    }
    for (size_t i = 0; i < sizeof(FILE_SUFFIXES) / sizeof(FILE_SUFFIXES[0]); i++) {
        if (strcmp(changed_path + watched_len, FILE_SUFFIXES[i]) == 0) {
            return true;
        }
    }
    return false;
}

bool config_manager_is_relevant(const char *changed_path)
{
    if (!changed_path) return false;
    return (s_acms_path_bootstrap[0] && path_matches(changed_path, s_acms_path_bootstrap)) ||
           (s_acms_path_app[0] && path_matches(changed_path, s_acms_path_app));
}

const char *config_manager_get_app_path(void)
{
    return s_acms_path_app;
}

const char *config_manager_get_config_change_topic(void)
{
    return s_cfg.config_change_topic;
}

bool config_manager_has_broker_uri(void)
{
    return s_cfg.broker_uri[0] != '\0';
}

bool config_manager_has_log_server_url(void)
{
    return s_cfg.log_server_url[0] != '\0';
}

const char *config_manager_get_broker_uri(void)
{
    return s_cfg.broker_uri;
}

const char *config_manager_get_topic_base(void)
{
    return s_cfg.topic_base;
}

bool config_manager_get_use_20cm_resolution(void)
{
    return s_cfg.use_20cm_resolution;
}

uint8_t config_manager_get_max_distance_gates(void)
{
    return s_cfg.max_distance_gates;
}

uint8_t config_manager_get_no_presence_timeout_sec(void)
{
    return s_cfg.no_presence_timeout_sec;
}

bool config_manager_get_bluetooth_enabled(void)
{
    return s_cfg.bluetooth_enabled;
}

const uint8_t *config_manager_get_moving_sensitivity(void)
{
    return s_cfg.moving_sensitivity;
}

const uint8_t *config_manager_get_stationary_sensitivity(void)
{
    return s_cfg.stationary_sensitivity;
}

const char *config_manager_get_log_server_url(void)
{
    return s_cfg.log_server_url;
}

const char *config_manager_get_ntp_server(void)
{
    return s_cfg.ntp_server;
}

const char *config_manager_get_timezone(void)
{
    return s_cfg.timezone;
}
