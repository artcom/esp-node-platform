# ota_http_server

HTTP server for the deployment: push firmware, read what the node runs, assign the node.

```c
esp_err_t ota_http_server_start(const ota_http_server_config_t *config);
```

Start after Ethernet is initialised. Port and paths come from the config (usually `80`,
`/ota/update`, `/ota/info`, `/assignment`).

## Endpoints

**`POST /ota/update`**, raw firmware as body (`curl --data-binary @firmware.bin`). Streams into
the inactive slot via [ota_manager](../ota_manager/README.md), reports progress through
`status_cb` about every 10 %, answers `200` and reboots. The next boot runs the self-test.
`409` while another upload runs, `411` without `Content-Length` (no chunked encoding).

**`GET /ota/info`**

```json
{"project_name":"my-node-app","version":"v1.0.0","image_state":"valid",
 "exhibit":"exhibitA","sensor_id":"1","acms_base_url":"http://acms/services/acms-api/main",
 "acms_path_bootstrap":"bootstrapConfig"}
```

`image_state`: `new`, `pending_verify`, `valid`, `invalid`, `aborted`, or `undefined` (USB
flashed, never updated over the air). A deployment checks this before a push and waits for
`valid` after it.

**`PUT /assignment`** with `exhibit`, `sensor_id`, `acms_base_url`, `acms_path_bootstrap`.
Validated and stored through [node_provisioning](../node_provisioning/README.md), then the node
reboots into it. `400` on invalid or missing values.

## Security

No authentication: anything that reaches the port can flash firmware or reassign the node. Only
acceptable on a trusted, isolated network. Before automated fleet-wide rollouts, enable signed app
images (`CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT`, verified on OTA) with the signing key kept in
CI, and restrict the port to the deployment network. One OTA of a signing-aware image moves an
existing node over; no USB reflash is needed.
