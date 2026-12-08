# log_manager

Captures every `esp_log` line into RAM with its time and level, and uploads batches as JSON over
HTTP to a log server. Serial output is unchanged: the original handler is still chained through, so
`idf.py monitor` shows what it always did. This is the main way to debug a node in the field.

## API

```c
void log_manager_init(const log_manager_config_t *config);   // first call in app_main, before NVS
void log_manager_set_device_id(const char *device_id);       // MQTT client id, before start
void log_manager_start_time_sync(const char *ntp_server);    // after esp_netif_init()
bool log_manager_wait_for_time_sync(uint32_t timeout_ms);
void log_manager_set_server_url(const char *url);
bool log_manager_has_server_url(void);
void log_manager_set_ntp_server(const char *ntp_server);
void log_manager_set_timezone(const char *tz);               // POSIX TZ rule for the app's local time; log times are UTC
void log_manager_start(void);                                // starts the log_upload task
bool log_manager_flush_now(uint32_t timeout_ms);             // synchronous, on the calling task
```

`log_manager_init()` installs an `esp_log_set_vprintf()` hook, so every component is captured
with no change anywhere else, including the firmware banner logged before NVS is up.

There is no compiled-in server URL. The app passes `config_manager_get_log_server_url()`
(bootstrapConfig `espNodes.log.serverUrl`). Until a URL is set, batches are held in RAM without
spending upload attempts; the first URL sends them all. Server URL, NTP server and timezone can
all change at runtime without a reboot.

## When a batch is uploaded

Whichever comes first:

- **The buffer fills**: `LOG_MANAGER_MAX_LINES` (20) lines.
- **The oldest line is old enough**: `LOG_MANAGER_FLUSH_AGE_MS` (60 s) since the batch's first
  line, however many lines followed. The upload task checks every `LOG_MANAGER_FLUSH_TICK_MS`
  (15 s), so every line leaves within 75 s, even on a device that logs steadily but slowly.
- **`log_manager_flush_now()`**: uploads everything held, on the calling task, and retries
  waiting batches immediately. It works before `log_manager_start()`. Call it after boot
  completes and before every deliberate reboot (config change, after OTA, rollback), only with
  an IP: without a route every POST burns its full HTTP timeout.

**Keep `LOG_MANAGER_MAX_LINES` below the app's boot line count.** The active buffer is lost on
an unplanned restart, so a node in a reboot loop must still ship its boot. If the boot log
shrinks below the batch size, nothing leaves until the age flush, which a fast reboot loop
never reaches. The two numbers move independently; re-check when one changes.

Sizing (`log_manager.h`): 3 buffers × 20 lines × (160 bytes text + 8 bytes time + 1 byte level)
≈ 10.1 KB static RAM. Set
`LOG_MANAGER_FLUSH_AGE_MS` to `0` for fill-only, or `LOG_MANAGER_MAX_UPLOAD_ATTEMPTS` to `1`
to drop on the first failure.

## Batch format

```json
{
  "firmwareVersion": "v1.0.0",
  "batchSeq": 42,
  "batchesLostOverflow": 0,
  "batchesLostOffline": 0,
  "uploadAttemptsFailed": 0,
  "freeHeap": 234112,
  "uptimeMs": 883240,
  "lines": [
    {"deviceId": "exhibitA-sensors-proximity-1", "timestamp": "2026-09-01T12:32:07.881Z", "level": "info", "tag": "APP", "message": "..."},
    {"deviceId": "exhibitA-sensors-proximity-1", "msSinceBoot": 412, "level": "info", "tag": "APP", "message": "Firmware v1.0.0"}
  ]
}
```

Each line has the shared line fields of http-log-sink (#13):

| Field | Value |
|---|---|
| `deviceId` | The MQTT client id |
| `timestamp` | When the line was logged, ISO 8601 UTC with ms |
| `msSinceBoot` | Instead of `timestamp`, for a line logged before the clock synced while the clock is still unsynced at upload |
| `level` | From the ESP-IDF letter: `E` error, `W` warning, `I` info, `D`/`V` debug. `info` for output not from `ESP_LOGx` (plain `printf`) |
| `tag` | The ESP-IDF tag; missing for output not from `ESP_LOGx` |
| `message` | The text after `TAG: `; the whole output for a plain `printf` |

The `(ms)` part of the ESP-IDF line is dropped; `timestamp` replaces it.

`freeHeap` and `uptimeMs` are sampled at upload time. During a broker outage the batch is the
only place they appear. `freeHeap` reads a few KB low (the batch's own JSON is already
allocated); the bias is constant, so trends are sound.

## What gets lost, and how to tell

Best effort, no persistence. A failed POST keeps the batch and retries it up to
`LOG_MANAGER_MAX_UPLOAD_ATTEMPTS` (3) times, `LOG_MANAGER_RETRY_MS` (60 s) apart. `batchSeq` is
issued once at hand-off, so a retry re-sends the same number.

| Loss | Cause | Fingerprint |
|---|---|---|
| Active buffer | Unplanned restart: power loss, crash, watchdog | Hole right before a boot banner. After a deliberate reboot it means the flush failed: look for `Explicit log flush incomplete` |
| Sink unreachable | All attempts failed | `batchesLostOffline` climbs, gap in `batchSeq` |
| Pool overflow | Logging faster than uploading, or a retrying batch reclaimed for new lines | `batchesLostOverflow` climbs |

`uploadAttemptsFailed` counts failed POSTs, not lost batches: climbing with both loss counters
at 0 means a flaky sink that cost nothing. `batchSeq` **resetting to 1** is a reboot; a **gap**
is a loss.

New lines always win: a batch waiting to retry is reclaimed before capture stalls. While the
sink is down, each failed POST logs a warning that is itself captured, so `batchSeq` keeps
advancing during an outage.

## Timestamps

Time syncs as UTC via SNTP. Each line is stored with its time: UTC epoch ms once synced,
uptime before. A line captured before the sync gets its real time at upload, from the offset
between uptime and UTC measured at the sync, so early boot lines have a `timestamp` too. Only a
batch uploaded while the clock is still unsynced sends `msSinceBoot` instead. Log times are
always UTC; the timezone does not change them.

Lines are cut at `LOG_MANAGER_LINE_MAX_LEN` (160 bytes) of ESP-IDF output. A long line is
complete on serial but clipped in the upload.
