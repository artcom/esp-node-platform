#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CONFIG_MANAGER_GATE_COUNT 9  /* must match LD2410_SENSOR_GATE_COUNT */

#define CONFIG_MANAGER_PATH_MAX 95  /* longest ACMS document path, without the base URL */

typedef struct {
    /* Both from the node's assignment; either empty: no ACMS fetch. */
    const char *acms_base_url;        /* e.g. "http://acms/services/acms-api/main" */
    const char *acms_path_bootstrap;  /* e.g. "bootstrapConfig" */

    /* Everything else comes from bootstrapConfig, so the config repo owns it:
     *
     *   "tcpBrokerUri": "tcp://broker:1883",
     *   "topics": { "onConfigurationChange": "services/acms/onConfigurationChange" },
     *   "espNodes": {
     *     "log": { "serverUrl": "http://logs/logs", "ntpServer": "pool.ntp.org",
     *              "timezone": "CET-1CEST,M3.5.0,M10.5.0/3" },
     *     "<node_type>": {
     *       "appConfigPath": "content/{exhibit}/proximitySensor{sensorId}" } }
     *
     * {exhibit} and {sensorId} are replaced with `exhibit` and
     * `expected_sensor_id` below. Until a bootstrapConfig with that entry is
     * fetched or cached, no appConfig is fetched. */
    const char *node_type;            /* key under "espNodes", e.g. "proximitySensor" */
    const char *exhibit;              /* from the node's assignment */

    /* Compiled-in fallback values (from main/config.h), used until the
     * first successful fetch — or an existing NVS cache — supersedes them.
     * Not copied for the array pointers; they must outlive config_manager
     * (safe for the string-literal arrays main.cpp actually passes). */
    const char    *default_topic_base;
    bool           default_use_20cm_resolution;
    uint8_t        default_max_distance_gates;
    uint8_t        default_no_presence_timeout_sec;
    bool           default_bluetooth_enabled;
    const uint8_t *default_moving_sensitivity;      /* CONFIG_MANAGER_GATE_COUNT entries */
    const uint8_t *default_stationary_sensitivity;  /* CONFIG_MANAGER_GATE_COUNT entries */
    const char    *default_ntp_server;
    const char    *default_timezone;

    /* sensor_id from the NVS identity — not ACMS-managed. Fills {sensorId} in
     * the appConfig path. */
    const char    *expected_sensor_id;
} config_manager_config_t;

typedef struct {
    bool broker_changed;         /* bootstrapConfig: mqttBrokerUri differs from before      */
    bool config_change_topic_changed; /* bootstrapConfig: topics.onConfigurationChange differs */
    bool app_path_changed;       /* bootstrapConfig: resolved appConfig path differs        */
    bool topic_base_changed;     /* appConfig: mqttTopicBase differs from before            */
    bool sensor_tuning_changed;  /* appConfig: any sensor.* field differs from before       */
    bool log_config_changed;     /* bootstrapConfig: espNodes.log serverUrl, ntpServer or timezone differs */
} config_manager_fetch_result_t;

/**
 * Seed the effective config from `config`'s defaults, then overlay whatever
 * is cached in NVS (namespace "runtime_cfg") from a previous successful
 * fetch, if any. Call once, after nvs_flash_init() and before reading any
 * of the accessors below. Does not touch the network. `config` is not
 * retained past this call.
 */
void config_manager_init(const config_manager_config_t *config);

/**
 * Fetch both ACMS documents over HTTP: bootstrapConfig first, then appConfig
 * from the path bootstrapConfig names (see node_type above). Persist each
 * response to NVS and update the in-memory effective config. Requires
 * Ethernet to be up but not MQTT.
 *
 * A fetch failure for either document leaves that document's already-loaded
 * config (NVS cache or default) untouched — this call only ever adds
 * fresher data, never blanks out what's already known.
 *
 * Without an acms_base_url or acms_path_bootstrap nothing is fetched and the
 * call returns false.
 *
 * @param out_result optional; filled in with which value(s) changed
 *                    compared to what was in effect before this call
 * @return true if at least one of the two documents was fetched successfully
 */
bool config_manager_fetch(config_manager_fetch_result_t *out_result);

/**
 * Returns true if `changed_path` is one of the two ACMS document paths this
 * device watches (acms_path_bootstrap, and the appConfig path resolved from
 * bootstrapConfig). Intended for checking entries from an
 * onConfigurationChange {"changedFiles": [...]} broadcast.
 */
bool config_manager_is_relevant(const char *changed_path);

/* The appConfig path resolved from bootstrapConfig; empty until known. */
const char    *config_manager_get_app_path(void);

/* ── Effective current values: NVS cache / ACMS, else config.h default ── */

/* The broker URI has no default: it is empty until bootstrapConfig arrives. */
bool           config_manager_has_broker_uri(void);
/* bootstrapConfig topics.onConfigurationChange; empty until bootstrapConfig arrives. */
const char    *config_manager_get_config_change_topic(void);
/* The log server URL has no default: it is empty until bootstrapConfig espNodes.log arrives. */
bool           config_manager_has_log_server_url(void);

const char    *config_manager_get_broker_uri(void);
const char    *config_manager_get_topic_base(void);
bool           config_manager_get_use_20cm_resolution(void);
uint8_t        config_manager_get_max_distance_gates(void);
uint8_t        config_manager_get_no_presence_timeout_sec(void);
bool           config_manager_get_bluetooth_enabled(void);
const uint8_t *config_manager_get_moving_sensitivity(void);      /* CONFIG_MANAGER_GATE_COUNT entries */
const uint8_t *config_manager_get_stationary_sensitivity(void);  /* CONFIG_MANAGER_GATE_COUNT entries */
const char    *config_manager_get_log_server_url(void);
const char    *config_manager_get_ntp_server(void);
const char    *config_manager_get_timezone(void);

#ifdef __cplusplus
}
#endif
