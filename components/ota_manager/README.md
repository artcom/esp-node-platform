# ota_manager

Streaming write of a new firmware image into the inactive OTA slot, and the self-test with
automatic rollback on the first boot after an update.

## API

```c
void      ota_manager_init(const ota_manager_config_t *config);  // status_cb, may be NULL
void      ota_manager_rollback_check(wait_fn_t wait_for_ip, init_fn_t init_mqtt, wait_fn_t wait_for_mqtt);
esp_err_t ota_manager_begin(void);
esp_err_t ota_manager_write(const void *data, size_t len);
esp_err_t ota_manager_end(void);   // selects the new slot for the next boot
void      ota_manager_abort(void);
```

`begin`/`write`/`end` are driven by [ota_http_server](../ota_http_server/README.md) as the upload
arrives. One write session at a time.

## Self-test and rollback

`ota_manager_rollback_check()` runs on every boot and returns at once unless the running image is
`PENDING_VERIFY` (first boot after an update). Then it checks, in order:

1. Ethernet gets an IP within 60 s
2. MQTT connects within 10 s (the app may pass a wait that succeeds when no broker is known yet)
3. Free heap is at least 50 KB

Pass: the image is marked valid. Fail: the log is flushed if Ethernet is up, then
`esp_ota_mark_app_invalid_rollback_and_reboot()` returns to the previous image.

Needs the dual-OTA partition table and `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` from the very
first USB flash: neither can be added over OTA.
