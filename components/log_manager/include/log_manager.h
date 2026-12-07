/**
 * log_manager — captures esp_log output into a RAM buffer pool, tags each
 * line with a real UTC timestamp (via SNTP), and periodically POSTs full
 * buffers to an HTTP log-ingestion endpoint.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Buffer-pool sizing — an internal capacity decision, not an
 * ACMS/deployment-tunable value, so (like CONFIG_MANAGER_GATE_COUNT in
 * config_manager.h) it lives here rather than in main/config.h. */
#define LOG_MANAGER_MAX_LINES     20   /* lines captured before a buffer is handed off for upload.
                                       * Sized against the boot log, not upload overhead: a boot emits
                                       * ~29 lines, so at 20 the first batch leaves within seconds —
                                       * identity block included — and only the remainder waits for the
                                       * idle flush. At 30 the whole boot fell just under the threshold
                                       * and nothing left until the flush fired, which a node rebooting
                                       * faster than that never reaches. See README.md. */
#define LOG_MANAGER_LINE_MAX_LEN  160  /* bytes per captured line, including the timestamp prefix */
#define LOG_MANAGER_POOL_SIZE     3    /* 1 active + up to 2 pending upload/backlog before the oldest is dropped */
#define LOG_MANAGER_IDLE_FLUSH_MS 60000 /* a partly-filled buffer is uploaded anyway once no new line has
                                        * arrived for this long, so a line can't sit in RAM indefinitely on
                                        * a quiet device. Set to 0 to disable and go back to fill-only. */
#define LOG_MANAGER_RETRY_MS      60000
#define LOG_MANAGER_FLUSH_TIMEOUT_MS 5000  /* budget for log_manager_flush_now(): it runs on
                                            * the caller's task and its callers are either
                                            * about to reboot or finishing boot, so it must
                                            * be bounded. One POST's own timeout is 5 s. */ /* a failed batch keeps its lines and is re-queued no sooner than
                                        * this. Checked on the same tick as the idle flush, so a retry
                                        * lands within LOG_MANAGER_FLUSH_TICK_MS of its deadline. */

/**
 * How often the upload task wakes to check the idle-flush and retry deadlines,
 * as opposed to how long those deadlines are.
 *
 * These must not be the same number. When the task both slept for
 * LOG_MANAGER_IDLE_FLUSH_MS and required that much idle time, a line captured
 * just after a wake-up measured a few milliseconds short of the threshold at
 * the next one, so it waited a further full interval — making the effective
 * latency twice the configured value, reproducibly rather than occasionally.
 * Measured on hardware: 119.9 s against a 60 s setting, on batch after batch.
 *
 * A quarter of the deadline bounds the error at 25%: a line now leaves within
 * 60-75 s, and a retry fires within 15 s of when it was promised. The cost is
 * three extra wake-ups a minute, each taking the pool mutex and comparing two
 * integers.
 */
#define LOG_MANAGER_FLUSH_TICK_MS \
    (LOG_MANAGER_IDLE_FLUSH_MS >= 4000 ? (LOG_MANAGER_IDLE_FLUSH_MS / 4) : 1000)
#define LOG_MANAGER_MAX_UPLOAD_ATTEMPTS 3 /* attempts per batch before it is dropped for good. Bounded so a
                                           * permanently dead sink cannot pin a buffer forever — and the
                                           * pool can reclaim a retrying buffer sooner under pressure. */

typedef struct {
    const char *firmware_version;  /* tags each batch, e.g. esp_app_get_description()->version */
    const char *timezone;          /* POSIX TZ string for display, e.g. "CET-1CEST,M3.5.0,M10.5.0/3"
                                     * for Berlin (self-adjusts across DST). NULL/empty = UTC. Time is
                                     * still synced and stored as true UTC internally (via SNTP) — this
                                     * only affects how synced timestamps are formatted for the log line. */
} log_manager_config_t;

/**
 * Installs the esp_log vprintf hook and allocates the static buffer pool.
 * Must be the very first call in app_main() — before nvs_flash_init() — so
 * early boot log lines (firmware version banner, etc.) are captured too.
 * Needs no network/NVS. `config` is copied; not retained past this call.
 */
void log_manager_init(const log_manager_config_t *config);

/**
 * Starts SNTP (esp_netif_sntp) against `ntp_server`, non-blocking. Call once
 * esp_netif_init() has run. Captured lines carry a real UTC timestamp once
 * sync completes; before that they carry an uptime-based "(unsynced)"
 * marker instead, so an early line is never mistaken for a real timestamp.
 */
void log_manager_start_time_sync(const char *ntp_server);

/**
 * Sets the device id that tags each batch (the MQTT client id). Call before
 * log_manager_start(): init runs before NVS, so the identity isn't known yet
 * at that point, and nothing is uploaded before start.
 */
void log_manager_set_device_id(const char *device_id);

/**
 * Sets the log-upload target (ACMS bootstrapConfig espNodes.log.serverUrl), at boot from the
 * NVS cache and again after every config change — no restart needed. There is
 * no compiled-in target: until the first call, batches are held in the pool
 * without spending upload attempts, and the first URL sends them right away.
 * A full pool still drops its oldest batch (batchesLostOverflow).
 */
void log_manager_set_server_url(const char *url);

/** True once log_manager_set_server_url() has given a target. */
bool log_manager_has_server_url(void);

/**
 * Switches the NTP server at runtime (e.g. after an ACMS config change).
 * No-op if `ntp_server` matches the one already in use. Otherwise restarts
 * SNTP against the new server — doesn't affect already-synced time, just
 * where future re-syncs come from.
 */
void log_manager_set_ntp_server(const char *ntp_server);

/**
 * Sets the POSIX TZ string used to display synced timestamps (see
 * log_manager_config_t.timezone). Takes effect immediately for any line
 * captured after this call; NULL/empty means UTC.
 */
void log_manager_set_timezone(const char *tz);

/**
 * Blocks up to timeout_ms for the first successful SNTP sync. Returns false
 * on timeout — non-fatal; sync keeps retrying in the background and lines
 * just keep the unsynced marker until it eventually lands.
 */
bool log_manager_wait_for_time_sync(uint32_t timeout_ms);

/**
 * Starts the background task that POSTs a filled buffer to log_server_url
 * as soon as one is handed off. Call once, after Ethernet is confirmed up.
 * Safe to call even if the network isn't ready yet — an early POST just
 * fails, and the batch keeps its lines for a later attempt
 * (LOG_MANAGER_MAX_UPLOAD_ATTEMPTS) instead of being discarded, so a node
 * that boots before its sink is reachable still delivers its boot log. See
 * the pool/retry/drop policy in log_manager.c.
 */
void log_manager_start(void);

/**
 * @brief Upload everything held in RAM right now, on the calling task.
 *
 * Rotates the active buffer (however few lines it holds), gives every batch
 * still awaiting retry one last attempt, and POSTs them all synchronously —
 * it does not hand the work to the upload task, and it works even before
 * log_manager_start() has created that task. That is the point: the two
 * moments when log evidence is most likely to be lost are a reboot and a
 * pre-network boot phase, and in neither can the caller wait for a task that
 * wakes on a 15 s tick, or that may not exist yet.
 *
 * Call it after a boot completes and before every deliberate reboot, but only
 * with a network up — with no route each POST burns its full HTTP timeout.
 *
 * @param timeout_ms  Overall budget; checked between batches, so one in-flight
 *                    POST can still overrun it by its own timeout.
 * @return true if nothing is left pending, false on timeout, a failed POST,
 *         or if log_manager_init() has not run.
 */
bool log_manager_flush_now(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
