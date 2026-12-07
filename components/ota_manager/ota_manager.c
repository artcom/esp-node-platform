/**
 * ota_manager — OTA firmware update (streaming write), self-test, and rollback.
 *
 * The firmware bytes themselves arrive via the ota_http_server component
 * (a deployment server POSTs the binary directly to the device); this
 * module only wraps the underlying esp_ota_ops calls plus the post-update
 * self-test / rollback logic.
 */

#include "ota_manager.h"
#include "log_manager.h"

#include <string.h>
#include <inttypes.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_ota_ops.h"

static const char *TAG = "ota_manager";

#define ETH_CONNECT_TIMEOUT_MS  60000
#define MQTT_CONNECT_TIMEOUT_MS 10000

/* ── Private state ───────────────────────────────────────────────── */

static ota_manager_config_t   s_cfg = {0};
static esp_ota_handle_t       s_update_handle    = 0;
static const esp_partition_t *s_update_partition = NULL;

/* ── Self-test ───────────────────────────────────────────────────── */

static bool self_test(wait_fn_t wait_for_ip, init_fn_t init_mqtt,
                      wait_fn_t wait_for_mqtt)
{
    ESP_LOGI(TAG, "Running self-test...");

    /* 1. Ethernet */
    if (!wait_for_ip(ETH_CONNECT_TIMEOUT_MS)) {
        ESP_LOGE(TAG, "Self-test FAIL: no Ethernet IP");
        return false;
    }
    ESP_LOGI(TAG, "Self-test: Ethernet OK");

    /* 2. MQTT broker */
    init_mqtt();
    if (!wait_for_mqtt(MQTT_CONNECT_TIMEOUT_MS)) {
        ESP_LOGE(TAG, "Self-test FAIL: MQTT broker unreachable");
        return false;
    }
    ESP_LOGI(TAG, "Self-test: MQTT OK");

    /* 3. Free heap */
    uint32_t heap = esp_get_free_heap_size();
    if (heap < 50000) {
        ESP_LOGE(TAG, "Self-test FAIL: heap too low (%" PRIu32 " bytes)", heap);
        return false;
    }
    ESP_LOGI(TAG, "Self-test: Free heap OK (%" PRIu32 " bytes)", heap);

    /* TODO: Add project-specific checks here.
     *       Return false to trigger rollback, true to confirm firmware.
     *       Examples:
     *         - i2c_device_ping()
     *         - sensor_read_test()
     */

    return true;
}

/* ── Public API ──────────────────────────────────────────────────── */

void ota_manager_init(const ota_manager_config_t *config)
{
    s_cfg = *config;
}

void ota_manager_rollback_check(wait_fn_t  wait_for_ip,
                                init_fn_t  init_mqtt,
                                wait_fn_t  wait_for_mqtt)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    ESP_LOGI(TAG, "Running partition: %s (addr=0x%08" PRIx32 ")",
             running->label, running->address);

    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK) {
        ESP_LOGI(TAG, "Not an OTA boot — skipping rollback check");
        return;
    }

    if (state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "First boot after OTA — running self-test...");

        if (self_test(wait_for_ip, init_mqtt, wait_for_mqtt)) {
            esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "Self-test PASSED — firmware confirmed");
        } else {
            ESP_LOGE(TAG, "Self-test FAILED — rolling back!");
            /* Without this the whole self-test trail dies here: the log
             * upload task is not started until well after this gate, so a
             * rolled-back node used to leave no evidence anywhere but a
             * serial cable. Observed on 1.0.24. Only worth attempting if the
             * Ethernet check passed — a failure there means there is no route
             * to the sink either. */
            if (wait_for_ip(0)) {
                log_manager_flush_now(LOG_MANAGER_FLUSH_TIMEOUT_MS);
            }
            esp_ota_mark_app_invalid_rollback_and_reboot();
            /* Does not return */
        }
    } else {
        ESP_LOGI(TAG, "Firmware already confirmed (state=%d)", state);
    }
}

esp_err_t ota_manager_begin(void)
{
    s_update_partition = esp_ota_get_next_update_partition(NULL);
    if (!s_update_partition) {
        ESP_LOGE(TAG, "No free OTA update partition found");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Writing to partition '%s' (offset 0x%08" PRIx32 ")",
             s_update_partition->label, s_update_partition->address);

    esp_err_t err = esp_ota_begin(s_update_partition, OTA_SIZE_UNKNOWN, &s_update_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        s_update_partition = NULL;
    }
    return err;
}

esp_err_t ota_manager_write(const void *data, size_t len)
{
    esp_err_t err = esp_ota_write(s_update_handle, data, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t ota_manager_end(void)
{
    esp_err_t err = esp_ota_end(s_update_handle);
    s_update_handle = 0;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        s_update_partition = NULL;
        return err;
    }

    err = esp_ota_set_boot_partition(s_update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
    }
    s_update_partition = NULL;
    return err;
}

void ota_manager_abort(void)
{
    if (s_update_handle) {
        esp_ota_abort(s_update_handle);
        s_update_handle = 0;
    }
    s_update_partition = NULL;
}
