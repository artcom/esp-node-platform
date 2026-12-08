/**
 * log_manager — see include/log_manager.h for the public contract.
 *
 * Captures every esp_log line by installing a custom vprintf handler
 * (esp_log_set_vprintf), so no other component needs to change. Each line is
 * stored with its time (UTC epoch ms once SNTP has synced, uptime before) and
 * its ESP-IDF level, in a small pool of fixed-size RAM buffers. At upload a
 * line becomes {deviceId, timestamp, level, tag, message}; a line captured
 * before the sync gets its real time then, if the clock has synced since. When the active buffer fills, it's
 * handed off to a dedicated upload task (HTTP POST, JSON body) and a free
 * buffer from the pool becomes the new active one. A buffer that does not
 * fill is uploaded anyway once its oldest line is LOG_MANAGER_FLUSH_AGE_MS
 * old, so the age of a line in RAM is bounded whatever the traffic. A failed POST
 * does not discard the batch: it keeps its lines and is re-queued on a later
 * tick, up to LOG_MANAGER_MAX_UPLOAD_ATTEMPTS, so a transient outage costs
 * nothing. If the pool is exhausted (uploads falling behind), the oldest
 * not-yet-started batch is dropped — and a batch merely waiting to retry is
 * reclaimed before capture is ever allowed to stall. Still best-effort
 * telemetry, not a guaranteed-delivery pipeline: nothing survives a reboot,
 * and durability past that needs persistence (see README.md).
 */

#include "log_manager.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <inttypes.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_log_write.h"
#include "esp_http_client.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

static const char *TAG = "log_manager";

#define HTTP_TIMEOUT_MS  5000

typedef enum {
    BUF_FREE,
    BUF_ACTIVE,
    BUF_QUEUED,     /* handed off, waiting in the upload queue */
    BUF_UPLOADING,  /* POST in flight — upload_buffer() holds it, never reclaim */
    BUF_RETRY,      /* upload failed; still holding its lines until retry_at_ms */
} buf_state_t;

typedef struct {
    /* "TAG: text" for ESP_LOGx output (level letter and "(ms)" stripped),
     * the whole text for anything else, e.g. a plain printf. */
    char lines[LOG_MANAGER_MAX_LINES][LOG_MANAGER_LINE_MAX_LEN];
    /* UTC epoch ms if the clock was synced at capture, else -(uptime ms + 1). */
    int64_t times[LOG_MANAGER_MAX_LINES];
    char levels[LOG_MANAGER_MAX_LINES]; /* ESP-IDF level letter, 0 if none */
    int line_count;
    int64_t first_append_ms; /* uptime of the first line, drives the age flush */
    buf_state_t state;
    uint32_t seq;          /* issued once at hand-off, so a retry re-sends the same number */
    uint8_t  attempts;     /* uploads tried for this batch */
    int64_t  retry_at_ms;  /* earliest next attempt, while state == BUF_RETRY */
} log_buffer_t;

static log_buffer_t s_pool[LOG_MANAGER_POOL_SIZE];
static int s_active_idx;
static SemaphoreHandle_t s_mutex;
static QueueHandle_t s_upload_queue;  /* holds int indices into s_pool */

/* Three counters, named so the unit is unmistakable — the previous names
 * (dropped_batches / failed_uploads / upload_retries) read as if all three
 * were the same thing and cost real debugging time twice.
 *
 * s_upload_attempts_failed counts ATTEMPTS: every POST that failed, the
 * final one before giving up included. This is the plain "how often could
 * the device not reach the sink" number.
 *
 * The other two count BATCHES actually lost, and differ only in cause:
 * _offline means the sink stayed unreachable for every attempt, _overflow
 * means this device out-ran its own uploads and the pool had to reclaim a
 * buffer. Keeping the cause apart is the point: one blames the network,
 * the other blames the log volume, and they call for different fixes.
 *
 * All three are written under s_mutex and snapshotted there when a batch's
 * JSON is built. */
static uint32_t s_batches_lost_overflow = 0;
static uint32_t s_batches_lost_offline = 0;
static uint32_t s_upload_attempts_failed = 0;
static uint32_t s_batch_seq = 0;

static char s_log_server_url[160];
static char s_device_id[64];
static char s_firmware_version[24];
static char s_ntp_server[64];

static vprintf_like_t s_orig_vprintf = NULL;
static volatile bool s_time_synced = false;

/* ── Timestamping ────────────────────────────────────────────────────── */

/* real UTC epoch ms = uptime ms + this, valid once s_time_synced is set. */
static volatile int64_t s_unsynced_delta_ms = 0;

/* A line's time as stored in log_buffer_t.times. */
static int64_t capture_time(void)
{
    if (s_time_synced) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    }
    return -(esp_timer_get_time() / 1000) - 1;
}

/* ISO 8601 UTC with milliseconds, e.g. "2026-12-08T11:08:43.925Z". */
static void format_utc_ms(int64_t epoch_ms, char *out, size_t out_len)
{
    time_t secs = (time_t)(epoch_ms / 1000);
    struct tm tm_utc;
    gmtime_r(&secs, &tm_utc);
    snprintf(out, out_len, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
             tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
             tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, (int)(epoch_ms % 1000));
}

static void on_time_sync(struct timeval *tv)
{
    if (!s_time_synced) {
        /* Anchor pair for converting the time of a line captured before the
         * sync: both sides come from tv (real UTC, just set) and
         * esp_timer_get_time() (the clock capture_time() uses until now),
         * read at essentially the same instant, so the delta is exact up to
         * ~1ms. Set before the flag, so a reader that sees the flag sees it. */
        int64_t utc_ms = (int64_t)tv->tv_sec * 1000 + tv->tv_usec / 1000;
        s_unsynced_delta_ms = utc_ms - esp_timer_get_time() / 1000;
        s_time_synced = true;

        ESP_LOGI(TAG, "NTP time synchronized");
    }
}

/* ── Buffer pool ─────────────────────────────────────────────────────── */

/* Called with s_mutex held. Hands the active buffer to the upload queue and
 * picks (or makes) a free buffer to become the new active one. The batch's
 * sequence number is issued here rather than at upload time, so a retry
 * re-sends the same number and a gap in batchSeq means a batch was really
 * lost rather than merely attempted once. */
static void rotate_active_buffer_locked(void)
{
    int old_idx = s_active_idx;
    int free_idx = -1;

    for (int i = 0; i < LOG_MANAGER_POOL_SIZE; i++) {
        if (i != old_idx && s_pool[i].state == BUF_FREE) {
            free_idx = i;
            break;
        }
    }

    if (free_idx < 0) {
        /* Pool exhausted — drop the oldest batch still waiting in the
         * queue (not yet picked up by the upload task) to make room. */
        int dropped_idx;
        if (xQueueReceive(s_upload_queue, &dropped_idx, 0) == pdTRUE) {
            s_pool[dropped_idx].line_count = 0;
            s_pool[dropped_idx].state = BUF_FREE;
            s_batches_lost_overflow++;
            free_idx = dropped_idx;
        }
    }

    if (free_idx < 0) {
        /* Still nothing: reclaim a batch that is only waiting to be retried.
         * Retries are a bonus, never a reason to stop capturing — new lines
         * outrank old ones, so backpressure wins over durability. A
         * BUF_UPLOADING buffer is deliberately not a candidate: its POST is
         * in flight and upload_buffer() still writes to it. */
        for (int i = 0; i < LOG_MANAGER_POOL_SIZE; i++) {
            if (s_pool[i].state == BUF_RETRY) {
                s_pool[i].line_count = 0;
                s_pool[i].state = BUF_FREE;
                s_batches_lost_overflow++;
                free_idx = i;
                break;
            }
        }
    }

    if (free_idx < 0) {
        /* Everything is active or mid-upload — nothing to reclaim right now.
         * Reset the active buffer in place rather than stalling log capture;
         * this batch's lines are lost. It never received a sequence number,
         * so the loss shows in batchesLostOverflow without leaving a batchSeq
         * gap. */
        s_batches_lost_overflow++;
        s_pool[old_idx].line_count = 0;
        return;
    }

    s_pool[old_idx].state = BUF_QUEUED;
    s_pool[old_idx].seq = ++s_batch_seq;
    s_pool[old_idx].attempts = 0;
    s_pool[old_idx].retry_at_ms = 0;
    xQueueSend(s_upload_queue, &old_idx, 0);

    s_pool[free_idx].line_count = 0;
    s_pool[free_idx].state = BUF_ACTIVE;
    s_active_idx = free_idx;
}

static void append_line(const char *line, int64_t time, char level)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    log_buffer_t *buf = &s_pool[s_active_idx];
    if (buf->line_count < LOG_MANAGER_MAX_LINES) {
        if (buf->line_count == 0) {
            buf->first_append_ms = esp_timer_get_time() / 1000;
        }
        strncpy(buf->lines[buf->line_count], line, LOG_MANAGER_LINE_MAX_LEN - 1);
        buf->lines[buf->line_count][LOG_MANAGER_LINE_MAX_LEN - 1] = '\0';
        buf->times[buf->line_count] = time;
        buf->levels[buf->line_count] = level;
        buf->line_count++;
    }
    if (buf->line_count >= LOG_MANAGER_MAX_LINES) {
        rotate_active_buffer_locked();
    }

    xSemaphoreGive(s_mutex);
}

/* ── vprintf hook ────────────────────────────────────────────────────── */

/* Splits an esp_log line ("W (1234) TAG: text", after an optional ANSI color
 * prefix with CONFIG_LOG_COLORS) into its level letter and "TAG: text".
 * Returns 0 and leaves *rest at the whole line for anything else, e.g. a
 * plain printf. A trailing color reset is cut off. */
static char split_esp_log_line(char *line, char **rest)
{
    *rest = line;
    char *text = line;
    if (text[0] == '\033' && text[1] == '[') {
        char *end = strchr(text, 'm');
        if (end == NULL) {
            return 0;
        }
        text = end + 1;
    }
    if (text[0] == '\0' || strchr("EWIDV", text[0]) == NULL || text[1] != ' ' || text[2] != '(') {
        return 0;
    }
    char *close = strstr(text + 3, ") ");
    if (close == NULL) {
        return 0;
    }
    char *reset = strstr(close, "\033[0m");
    if (reset != NULL) {
        *reset = '\0';
    }
    *rest = close + 2;
    return text[0];
}

/* The shared log levels (http-log-sink #13). */
static const char *level_name(char level)
{
    switch (level) {
    case 'E': return "error";
    case 'W': return "warning";
    case 'I': return "info";
    case 'D':
    case 'V': return "debug";
    default:  return NULL;
    }
}

static int log_manager_vprintf(const char *fmt, va_list args)
{
    int64_t time = capture_time();

    char line[LOG_MANAGER_LINE_MAX_LEN];
    va_list copy;
    va_copy(copy, args);
    vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);

    /* esp_log's rendered line ends in "\n" (and possibly "\r\n") — strip it
     * so a captured line is exactly one JSON string. */
    size_t len = strnlen(line, sizeof(line));
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        line[--len] = '\0';
    }

    char *rest;
    char level = split_esp_log_line(line, &rest);
    append_line(rest, time, level);

    return s_orig_vprintf ? s_orig_vprintf(fmt, args) : vprintf(fmt, args);
}

/* ── Upload ──────────────────────────────────────────────────────────── */

static bool http_post_json(const char *url, const char *body)
{
    esp_http_client_config_t http_cfg = {
        .url        = url,
        .method     = HTTP_METHOD_POST,
        .timeout_ms = HTTP_TIMEOUT_MS,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (!client) {
        return false;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, body, strlen(body));

    bool ok = false;
    esp_err_t err = esp_http_client_perform(client);
    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        ok = (status >= 200 && status < 300);
        if (!ok) {
            ESP_LOGW(TAG, "Log upload: HTTP %d", status);
        }
    } else {
        ESP_LOGW(TAG, "Log upload: %s", esp_err_to_name(err));
    }

    esp_http_client_cleanup(client);
    return ok;
}

static void upload_buffer(int idx)
{
    log_buffer_t *buf = &s_pool[idx];

    /* Claim the buffer and snapshot what the JSON needs, under the mutex.
     * BUF_UPLOADING stops rotate_active_buffer_locked() reclaiming a buffer
     * whose POST is in flight, and log_manager_set_server_url() can retarget
     * the sink from another task (ACMS refresh) at any moment. */
    char url[sizeof(s_log_server_url)];
    uint32_t seq, overflow, offline, attempts_failed;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_log_server_url[0] == '\0') {
        /* No sink yet: hold the batch without spending an attempt.
         * log_manager_set_server_url() requeues it as soon as one arrives. */
        buf->state = BUF_RETRY;
        buf->retry_at_ms = (esp_timer_get_time() / 1000) + LOG_MANAGER_RETRY_MS;
        xSemaphoreGive(s_mutex);
        return;
    }
    buf->state = BUF_UPLOADING;
    strncpy(url, s_log_server_url, sizeof(url));
    url[sizeof(url) - 1] = '\0';
    seq = buf->seq;
    overflow = s_batches_lost_overflow;
    offline = s_batches_lost_offline;
    attempts_failed = s_upload_attempts_failed;
    xSemaphoreGive(s_mutex);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "firmwareVersion", s_firmware_version);
    cJSON_AddNumberToObject(root, "batchSeq", seq);
    cJSON_AddNumberToObject(root, "batchesLostOverflow", overflow);
    cJSON_AddNumberToObject(root, "batchesLostOffline", offline);
    cJSON_AddNumberToObject(root, "uploadAttemptsFailed", attempts_failed);
    /* Device health rides along with every batch. Since the heartbeat task was
     * removed, ota/status (published only on MQTT connect) is otherwise the
     * only carrier of these — and it can't be sampled at all while the broker
     * is unreachable, which is exactly when you want them. Read at upload time,
     * so freeHeap is a few KB low: this batch's cJSON tree is already
     * allocated. Consistent bias, fine for spotting a trend. */
    cJSON_AddNumberToObject(root, "freeHeap", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "uptimeMs", (double)(esp_timer_get_time() / 1000));
    /* One object per line with the shared line fields (http-log-sink #13):
     * {deviceId, timestamp, level, tag, message}. http-log-sink logs each as
     * one JSON entry at its level, with the batch fields next to it. */
    bool synced = s_time_synced;
    int64_t delta_ms = s_unsynced_delta_ms;
    cJSON *lines = cJSON_AddArrayToObject(root, "lines");
    for (int i = 0; i < buf->line_count; i++) {
        cJSON *line = cJSON_CreateObject();
        cJSON_AddStringToObject(line, "deviceId", s_device_id);

        int64_t time = buf->times[i];
        if (time < 0 && synced) {
            time = (-time - 1) + delta_ms;   /* captured before the sync */
        }
        if (time >= 0) {
            char ts[32];
            format_utc_ms(time, ts, sizeof(ts));
            cJSON_AddStringToObject(line, "timestamp", ts);
        } else {
            cJSON_AddNumberToObject(line, "msSinceBoot", (double)(-time - 1));
        }

        const char *level = level_name(buf->levels[i]);
        cJSON_AddStringToObject(line, "level", level != NULL ? level : "info");

        /* "TAG: text" for ESP_LOGx output; a line without a level is all text. */
        char *text = buf->lines[i];
        char *sep = level != NULL ? strstr(text, ": ") : NULL;
        if (sep != NULL) {
            char tag[LOG_MANAGER_LINE_MAX_LEN];
            size_t tag_len = (size_t)(sep - text);
            memcpy(tag, text, tag_len);
            tag[tag_len] = '\0';
            cJSON_AddStringToObject(line, "tag", tag);
            text = sep + 2;
        }
        cJSON_AddStringToObject(line, "message", text);
        cJSON_AddItemToArray(lines, line);
    }

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    bool ok = (body != NULL) && http_post_json(url, body);
    if (body) {
        free(body);
    }

    /* Decide the buffer's fate under the mutex, then log outside it: both
     * append_line() and this take s_mutex, and it is not recursive, so an
     * ESP_LOGx while holding it would deadlock the upload task. */
    int n_lines;
    unsigned attempts = 0;
    bool retrying = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    n_lines = buf->line_count;
    if (ok) {
        buf->line_count = 0;
        buf->state = BUF_FREE;
    } else {
        buf->attempts++;
        attempts = buf->attempts;
        s_upload_attempts_failed++;   /* every failed POST, including the last */
        if (buf->attempts < LOG_MANAGER_MAX_UPLOAD_ATTEMPTS) {
            /* Keep the lines. Nothing is freed, so a busy device can still
             * reclaim this buffer if it runs out — the retry yields. */
            retrying = true;
            buf->state = BUF_RETRY;
            buf->retry_at_ms = (esp_timer_get_time() / 1000) + LOG_MANAGER_RETRY_MS;
        } else {
            s_batches_lost_offline++;
            buf->line_count = 0;
            buf->state = BUF_FREE;
        }
    }
    xSemaphoreGive(s_mutex);

    if (!ok && retrying) {
        ESP_LOGW(TAG, "Log batch %" PRIu32 " (%d lines) failed attempt %u/%d — kept, retrying in %d ms",
                 seq, n_lines, attempts, LOG_MANAGER_MAX_UPLOAD_ATTEMPTS, LOG_MANAGER_RETRY_MS);
    } else if (!ok) {
        ESP_LOGW(TAG, "Dropping log batch %" PRIu32 " (%d lines) — %d attempts failed",
                 seq, n_lines, LOG_MANAGER_MAX_UPLOAD_ATTEMPTS);
    }
}

/* Puts any batch whose retry time has come back on the upload queue. Runs on
 * the upload task's queue-wait timeout, so retries ride the same tick that
 * drives the age flush — no second timer, and an unreachable sink is retried
 * at that interval instead of being spun against every 5 s. */
static void requeue_retries(bool force)
{
    int64_t now = esp_timer_get_time() / 1000;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < LOG_MANAGER_POOL_SIZE; i++) {
        /* force only waives the retry DEADLINE — never the state test: queuing a
         * FREE, ACTIVE or UPLOADING buffer here would corrupt the pool. */
        if (s_pool[i].state == BUF_RETRY && (force || now >= s_pool[i].retry_at_ms)) {
            s_pool[i].state = BUF_QUEUED;
            if (xQueueSend(s_upload_queue, &i, 0) != pdTRUE) {
                s_pool[i].state = BUF_RETRY;  /* queue full — next tick tries again */
            }
        }
    }
    xSemaphoreGive(s_mutex);
}

/* Hands off a partly-filled active buffer once its oldest line is
 * LOG_MANAGER_FLUSH_AGE_MS old, so a line can't sit in RAM until some distant
 * 20th line arrives — on a fielded node the lines worth having are usually the
 * last few before something went wrong. Called only from the upload task, on
 * its queue-wait timeout.
 *
 * The test is against the first line's age, not the time since the last line:
 * with the latter, a device logging steadily but slowly (lines less than the
 * interval apart) restarted the clock with every line and held its first line
 * for many minutes. Against a plain periodic chop it still keeps batches whole:
 * a line written just before the tick waits its full interval instead of
 * shipping at once in a batch of one, so a busy device sends at most one
 * partial batch per interval. rotate_active_buffer_locked() queues the buffer; this same task
 * picks it up on the next loop. It never logs, so taking s_mutex here can't
 * recurse into append_line(). */
static void flush_aged_buffer(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    log_buffer_t *buf = &s_pool[s_active_idx];
    int64_t age_ms = (esp_timer_get_time() / 1000) - buf->first_append_ms;
    if (buf->line_count > 0 && age_ms >= LOG_MANAGER_FLUSH_AGE_MS) {
        rotate_active_buffer_locked();
    }

    xSemaphoreGive(s_mutex);
}

static void upload_task(void *arg)
{
    (void)arg;
    int idx;
    /* Wake on the tick, which is a fraction of the deadlines it checks —
     * sleeping for exactly the flush interval made every flush land at twice
     * the configured interval. See LOG_MANAGER_FLUSH_TICK_MS. */
    const TickType_t wait = (LOG_MANAGER_FLUSH_AGE_MS > 0)
                            ? pdMS_TO_TICKS(LOG_MANAGER_FLUSH_TICK_MS)
                            : portMAX_DELAY;
    while (1) {
        if (xQueueReceive(s_upload_queue, &idx, wait) == pdTRUE) {
            upload_buffer(idx);
        } else {
            flush_aged_buffer();
            requeue_retries(false);
        }
    }
}

bool log_manager_flush_now(uint32_t timeout_ms)
{
    /* init creates the mutex and the queue, so a flush is legal from the
     * moment the hook is installed — long before log_manager_start(). */
    if (s_mutex == NULL || s_upload_queue == NULL) {
        return false;
    }
    if (!log_manager_has_server_url()) {
        return false;
    }

    const int64_t deadline_ms = (esp_timer_get_time() / 1000) + timeout_ms;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_pool[s_active_idx].line_count > 0) {
        rotate_active_buffer_locked();
    }
    xSemaphoreGive(s_mutex);

    /* force: a held batch's retry deadline is irrelevant if the next thing
     * that happens is a reboot. This is its last chance either way. */
    requeue_retries(true);

    bool timed_out = false;
    int idx;
    while (xQueueReceive(s_upload_queue, &idx, 0) == pdTRUE) {
        upload_buffer(idx);
        if ((esp_timer_get_time() / 1000) >= deadline_ms) {
            timed_out = true;
            break;
        }
    }

    /* Report on what is actually left, not on whether the POSTs returned:
     * a failed POST puts its batch back into BUF_RETRY, which for a caller
     * about to reboot means lost. Counted outside the mutex-held logging
     * rule — take the snapshot, release, then log. */
    int pending = 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < LOG_MANAGER_POOL_SIZE; i++) {
        if (s_pool[i].state == BUF_QUEUED || s_pool[i].state == BUF_RETRY) {
            pending++;
        }
    }
    xSemaphoreGive(s_mutex);

    if (pending > 0 || timed_out) {
        /* Lands in the next batch, which is the right place for it. */
        ESP_LOGW(TAG, "Explicit log flush incomplete — %d batch(es) still unsent%s",
                 pending, timed_out ? " (timed out)" : "");
        return false;
    }
    return true;
}

/* ── Public API ──────────────────────────────────────────────────────── */

void log_manager_init(const log_manager_config_t *config)
{
    s_log_server_url[0] = '\0';
    strncpy(s_firmware_version, config->firmware_version, sizeof(s_firmware_version) - 1);
    s_firmware_version[sizeof(s_firmware_version) - 1] = '\0';

    log_manager_set_timezone(config->timezone);

    for (int i = 0; i < LOG_MANAGER_POOL_SIZE; i++) {
        s_pool[i].line_count = 0;
        s_pool[i].state = BUF_FREE;
        s_pool[i].seq = 0;
        s_pool[i].attempts = 0;
        s_pool[i].retry_at_ms = 0;
    }
    s_active_idx = 0;
    s_pool[0].state = BUF_ACTIVE;

    s_mutex = xSemaphoreCreateMutex();
    s_upload_queue = xQueueCreate(LOG_MANAGER_POOL_SIZE, sizeof(int));

    s_orig_vprintf = esp_log_set_vprintf(log_manager_vprintf);
}

void log_manager_start_time_sync(const char *ntp_server)
{
    strncpy(s_ntp_server, ntp_server, sizeof(s_ntp_server) - 1);
    s_ntp_server[sizeof(s_ntp_server) - 1] = '\0';

    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(ntp_server);
    cfg.sync_cb = on_time_sync;
    esp_netif_sntp_init(&cfg);
}

bool log_manager_wait_for_time_sync(uint32_t timeout_ms)
{
    return esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeout_ms)) == ESP_OK;
}

void log_manager_set_device_id(const char *device_id)
{
    strncpy(s_device_id, device_id, sizeof(s_device_id) - 1);
    s_device_id[sizeof(s_device_id) - 1] = '\0';
}

void log_manager_set_server_url(const char *url)
{
    if (!url || !url[0]) return;

    /* Silent when nothing changes: main.cpp re-applies the same value at boot
     * once config_manager has loaded, and a no-op announcement is noise in a
     * boot log that has to fit a 30-line batch. */
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool changed = strcmp(s_log_server_url, url) != 0;
    if (changed) {
        strncpy(s_log_server_url, url, sizeof(s_log_server_url) - 1);
        s_log_server_url[sizeof(s_log_server_url) - 1] = '\0';
    }
    xSemaphoreGive(s_mutex);

    if (changed) {
        ESP_LOGI(TAG, "Log server URL set: %s", url);
        requeue_retries(true);
    }
}

bool log_manager_has_server_url(void)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool has_server_url = s_log_server_url[0] != '\0';
    xSemaphoreGive(s_mutex);
    return has_server_url;
}

void log_manager_set_ntp_server(const char *ntp_server)
{
    if (!ntp_server || !ntp_server[0]) return;
    if (strcmp(s_ntp_server, ntp_server) == 0) return; /* unchanged — avoid needless resync churn */

    ESP_LOGI(TAG, "NTP server changed (%s -> %s) — restarting sync", s_ntp_server, ntp_server);
    esp_netif_sntp_deinit();
    log_manager_start_time_sync(ntp_server);
}

void log_manager_set_timezone(const char *tz)
{
    const char *want = (tz && tz[0]) ? tz : "UTC0";
    const char *have = getenv("TZ");

    setenv("TZ", want, 1);
    tzset();

    /* Same reasoning as set_server_url(): this is called twice at boot with
     * the same value (once from init with the compiled default, once after
     * config_manager loads), so only say so when it really moved. */
    if (!have || strcmp(have, want) != 0) {
        ESP_LOGI(TAG, "Timezone set: %s", want);
    }
}

void log_manager_start(void)
{
    xTaskCreate(upload_task, "log_upload", 6144, NULL, 4, NULL);
    ESP_LOGI(TAG, "Log upload task started (target: %s)",
             s_log_server_url[0] ? s_log_server_url : "none until espNodes.log.serverUrl arrives");
}
