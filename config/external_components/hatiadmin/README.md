# web_admin_local build and flash instructions

These instructions use the global Python environment and the `esphome`
command-line application. They do not require calling ESP-IDF commands
directly.

## Compile

From the repository root, compile the P4-10 sample configuration:

```powershell
esphome compile config\P4-10-sample2.yaml
```

The generated firmware is written to:

```text
config\.esphome\build\esp32p4-10-sample2\build\esp32p4-10-sample2.bin
```

During code generation, `web_admin_local` regenerates its compressed web
assets and copies the LVGL tile, font, and MDI icon sources into the active
ESPHome build directory.

## Flash over OTA

Use the device hostname when mDNS is available:

```powershell
esphome upload config\P4-10-sample2.yaml --device esp32p4-10-sample2.local
```

Or use the device IP address:

```powershell
esphome upload config\P4-10-sample2.yaml --device 192.168.10.26
```

`esphome run` can compile and upload in one step:

```powershell
esphome run config\P4-10-sample2.yaml --device 192.168.10.26
```

## Flash over USB

If OTA is unavailable, connect the board over USB and let ESPHome select the
serial port:

```powershell
esphome upload config\P4-10-sample2.yaml
```

To select a specific port, add `--device` with the port shown by Windows,
for example:

```powershell
esphome upload config\P4-10-sample2.yaml --device COM7
```

## Verify the web admin

After the device reconnects, check the admin page and tile API:

```powershell
curl.exe -I http://192.168.10.26/admin
curl.exe http://192.168.10.26/admin/folders
curl.exe "http://192.168.10.26/admin/tiles?folder=0"
```

`/admin/entity_options` reads Home Assistant entities from `GET /api/states`.
Appending `?sd` saves the complete successful `/api/states` response to
`/sdcard/api.states.json`.
Entity options are also cached in separate SPIFFS files. Short filenames are
used because SPIFFS has a limited filename length:
`/spiffs/eo_s.json`, `/spiffs/eo_sw.json`, `/spiffs/eo_w.json`,
`/spiffs/eo_e.json`, `/spiffs/eo_m.json`, `/spiffs/eo_c.json`,
`/spiffs/eo_cv.json`, `/spiffs/eo_cam.json`, and `/spiffs/eo_sc.json`.
The SPIFFS partition is formatted automatically if it cannot be mounted. This
initializes a new partition after flashing the partition table, but can erase
cached entity files if the existing filesystem is corrupted.

To download the Home Assistant device registry for inspection or backup, run
the companion WebSocket tool from this directory:

```powershell
python tools\get-ha-device-registry.py `
  --url http://homeassistant.local:8123 `
  --output tools\backup\device-registry.json
```

The tool reads the long-lived token from `config/secrets.yaml` by default.
Use `--token` or `--secrets` to override the token source. It requires the
`websocket-client` Python package:

```powershell
python -m pip install websocket-client
```

Tile grids and folder metadata are also stored in SPIFFS using the short root
paths `/spiffs/t_f0.json` through `/spiffs/t_f9.json` and
`/spiffs/t_folders.json`. This keeps the tile configuration independent of the
optional SD card.
Configure the Home Assistant URL and a long-lived access token on
`web_admin_local`, keeping the token in `secrets.yaml`:

```yaml
web_admin_local:
  web_server_base_id: my_web_server_base
  url_prefix: admin
  home_assistant_url: "http://homeassistant.local:8123"
  home_assistant_token: !secret home_assistant_long_lived_token
```

The endpoint returns HTTP 503 when the REST settings are absent and HTTP 502
when Home Assistant cannot be reached or returns invalid JSON.

## Displayed folder select

The `hatilvgl` component automatically exposes a Home Assistant select entity
named **Displayed Folder**. Its options use the names stored in
`/spiffs/t_folders.json`. Selecting an option in Home Assistant changes the
folder displayed by HATi, while navigation performed on the touchscreen
updates the select entity's state.

## Gallery tile

Gallery tiles show JPEG, PNG, and animated GIF images from an SD-card folder,
a Home Assistant image entity, or a Home Assistant Media Browser folder.
Choose a Media Browser folder in the editor; its subfolders are included
recursively. Media Browser slideshows support up to 128 folders and 4,096 images
and report an error rather than displaying a partial selection when a limit is
exceeded. SD files and Media Browser downloads are limited to 10 MiB; image
entity downloads are limited to 512 KiB. Media Browser URLs must be accessible
without an Authorization header and must not require redirects. A single
Media Browser response must fit within the 1 MiB WebSocket message limit, and
its filtered metadata must fit within 256 KiB. Larger responses are rejected
instead of returning a partial folder.
On ESP32-P4, large JPEGs from Media Browser are decoded at reduced resolution
in the background, respecting EXIF orientation. Resolution may be reduced
further when memory is limited; if necessary, the previous image is cleared
and the download retried. Unsupported images and allocation failures are
skipped and reported.
GIF frames are limited to
2,088,960 pixels, use the GIF's frame delays and repeat count, and have a
minimum delay of 20 ms. Invalid images and allocation failures are reported
on the tile and in the device logs.

## Home Assistant websocket live updates

### WLED tile

The HATi tile editor includes a **WLED** tile type for Home Assistant
`light.*` entities backed by WLED. The tile displays live power, brightness,
and optionally a preset dropdown backed by a Home Assistant `select.*` entity.
The editor limits these fields to main WLED lights and their matching
`Preset`/`Restart` entities, excluding segment controls. Moving the brightness
control to zero calls `light.turn_off`; moving it above zero calls
`light.turn_on` with the selected brightness. The existing WebSocket connection
keeps the controls synchronized with Home Assistant state changes, including
the select entity's `options` attribute and current state. Preset changes call
`select.select_option`. When a restart entity is configured, the tile shows a
bottom-left restart icon button that calls `button.press`.
For existing WLED tiles that only store the main `light.*` entity, HATi infers
the standard WLED companion entity IDs (for example, `light.wled_3` maps to
`select.wled_preset_3` and `button.wled_restart_3`). The editor replaces these
inferred values with the matching entities discovered from Home Assistant and
persists them automatically.

### Media player tile

Media player tiles include an inline volume slider above the playback controls.
The slider calls Home Assistant's `media_player.volume_set` service and its
position and percentage label stay synchronized with `volume_level` updates.
The existing media popup retains its larger volume and mute controls.

### Energy tile

Energy tiles use Home Assistant Recorder statistics configured in the Home
Assistant Energy Dashboard. They no longer display the cumulative live state
of a sensor. The tile shows the sum of the current day's hourly `change`
statistics, and its popup provides:

- **24H** hourly bars for the current day.
- **7D** daily bars for today and the previous six days.
- Positive and negative bars around a zero line, including negative export
  flows configured by the Energy Dashboard.
- Touch/drag readout for the selected hour or day.
- Missing Recorder buckets as gaps rather than zero values.

Existing type-14 tile configurations remain compatible: their stored
`energy_entity`, `sensor_entity`, or normalized `entity_id` is used as the
Home Assistant statistic ID. If that statistic is not configured in the
Energy Dashboard, the tile reports it as unavailable instead of falling back
to a cumulative entity state. The editor lists individual configured Energy
Dashboard statistics and provides unit override, decimal count, value size,
popup gesture, and vertical-offset controls.
The selector displays the friendly statistic name and unit; the statistic ID
remains the internal option value and is not shown in the descriptor.

The statistics path is native to HATi and uses the existing authenticated Home
Assistant WebSocket connection. No MQTT bridge or additional Home Assistant
custom integration is required. HATi also provides the synthetic
`consumption_total` source ("House consumed"), calculated per bucket as the
signed sum of all configured solar, grid, and battery flows. Cost entries,
other synthetic category totals, and untracked-consumption calculations are
not included.

In addition to the REST calls above (used for switch toggles and the entity
picker), `web_admin_local` opens a persistent `ws://` or `wss://` connection
to `<home_assistant_url>/api/websocket` (see `ha_ws_client.h`/`.cpp`) using
the same `home_assistant_url` / `home_assistant_token` settings. It:

- Authenticates with the configured long-lived access token (never logged).
- Sends `subscribe_events` for `state_changed`; targeted REST requests seed
  the initial values for normal entity-backed tiles.
- Filters incoming state updates to only the `entity_id`
  ids actually referenced by a stored tile grid, and only ever applies them
  to LVGL labels/gauges from the ESPHome `loop()` task (never from the
  websocket client's own task).
- Uses correlated `energy/get_prefs`,
  `recorder/get_statistics_metadata`, and
  `recorder/statistics_during_period` requests for Energy tiles. Period
  results are parsed in PSRAM-backed documents and applied from the ESPHome
  `loop()` task.
- Uses the ESP-IDF-managed `espressif/esp_websocket_client` component (see
  `__init__.py`); no PlatformIO/Arduino library is required.

`wss://` connections skip full certificate verification (via
`CONFIG_ESP_TLS_INSECURE` / `CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY`) since
local Home Assistant instances commonly use a self-signed certificate.
Existing switch tiles are unaffected — they still use the REST
`turn_on`/`turn_off` calls in `tiles_lvgl.cpp`.

### Fetching states with the tools script

The WebSocket `get_states` response can be saved to a JSON file for
troubleshooting or offline inspection. Install the one host-side dependency
and run the script from its directory:

```powershell
python -m pip install websocket-client
python tools\get-ha-states.py `
  --url http://homeassistant.local:8123 `
  --output states.json
```

By default, the script reads `config/secrets.yaml` and looks for
`ha_long_lived_access_token` (also accepting `HA_TOKEN` and the other token
names used by this project). Use `--secrets path\to\secrets.yaml` to select a
different file, or `--token` to explicitly override the file. The token is
sent only during WebSocket authentication and is not written to the output
file or printed by the script. The output file contains the state array
returned by Home Assistant.

### Backing up and restoring a tile folder

Use `tools\tile-folder.py` to download one folder from the device or upload it
back later. The script uses only Python's standard library:

```powershell
python tools\tile-folder.py download `
  --url http://192.168.10.26/admin/tiles `
  --folder 1 `
  --file backups\folder-1.json

python tools\tile-folder.py upload `
  --url http://192.168.10.26/admin/tiles `
  --folder 1 `
  --file backups\folder-1.json
```

Use `--folder all` to back up or restore all ten folders. The backup uses a
`{"grids":{"0":[...],"1":[...]}}` JSON object and each folder is transferred
individually to the device:

```powershell
python tools\tile-folder.py download `
  --url http://192.168.10.26/admin/tiles `
  --folder all `
  --file backups\tiles-all.json

python tools\tile-folder.py upload `
  --url http://192.168.10.26/admin/tiles `
  --folder all `
  --file backups\tiles-all.json
```

Uploads are validated as JSON tile arrays before they are sent. The script
sends each folder in the `{"tiles":[...]}` format expected by HATiAdmin. Folder
numbers are limited to `0` through `9` (or `all`), and each device request is
capped at 128 KiB to match the firmware API.

The tile round-trip integration test uses the global Python environment:

```powershell
python config\components\web_admin_local\tests\test_web_admin_local_tiles.py `
  --url http://192.168.10.26/admin/tiles `
  --file config\components\web_admin_local\tests\waveshare_tiles_2026-08-18T17-06-44-970Z.json
```

The test uploads and reads back every grid in the fixture. A successful run
ends with `Results: 2/2 folders passed`.

## Updating web assets only

When changing `assets\admin.js` or `assets\admin.css`, regenerate the embedded
assets before compiling:

```powershell
cd config\components\web_admin_local
node tools\generate-web-assets.mjs
cd ..\..\..
```
