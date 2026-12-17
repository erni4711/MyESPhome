# MyESPhome — Home Assistant Panel Display

> **Breaking changes:** This project is undergoing an architectural transition.
See [MOTIVATION.md](MOTIVATION.md) for the background and rationale behind this project.

Inspired by [HomeTiles](https://github.com/GalusPeres/HomeTiles), the ESPHome implementation now includes an `/admin` configuration API for managing the panel layout and tile definitions. The long-term goal is to replace MQTT-based communication with direct consumption of the Home Assistant REST API and WebSocket API, allowing the display to retrieve entity data and receive state updates in real time.

See [API.md](API.md) for the API documentation.

This integration is currently experimental. APIs, configuration formats, and supported features may change as development continues.

An [ESPHome](https://esphome.io/)-based touch panel display for Home Assistant, running on Waveshare ESP32 boards. Includes UI pages for climate control, voice control, and weather forecasts.

A custom [screenshot component](config/components/screenshot/README.md) lets you capture the live display via HTTP.

## Compatibility

| Component | Tested version |
|-----------|---------------|
| ESPHome   | 2026.4.0 (minimum) |
| LVGL      | 9.5 |
| esp-idf   | recommended (auto-selected by ESPHome) |

## Hardware

| Board | Sample file | Notes |
|-------|-------------|-------|
| [ESP32-S3-Touch-LCD-7](https://www.waveshare.com/wiki/ESP32-S3-Touch-LCD-7) | `config/7i-sample.yaml` | 7" 800×480, RGB |
| [ESP32-S3-Touch-LCD-7B](https://www.waveshare.com/wiki/ESP32-S3-Touch-LCD-7B) | `config/7ib-sample.yaml` | 7" 1024×600, MIPI-DSI |
| [ESP32-P4-WIFI6-Touch-LCD-7B](https://docs.waveshare.com/ESP32-P4-WIFI6-Touch-LCD-7B) | `config/P4-7B-sample.yaml` | 7" 1024×600, MIPI-DSI, Wi-Fi 6 |
| | `config/P4-10-sample2.yaml` |  dito with tiles API |
| [ESP32-P4-WIFI6-Touch-LCD-10.1 *](https://docs.waveshare.com/ESP32-P4-WIFI6-Touch-LCD-X) | `config/P4-10-sample.yaml` | 10" 1280×800, MIPI-DSI, Wi-Fi 6 |
| | `config/P4-10-sample2.yaml` |  dito with tiles API |

* ESP32-P4-WIFI6-Touch-LCD-10.1 supports the chip ESP32-P4 rev3.2 and is marked with an asterisk (*) in the hardware table.

## Software features
- Multi-page LVGL UI (climate control, voice control, weather forecast)
- SD card file browser served via web server (`/file/`)
- OpenWeatherMap integration — 8-day and 48-hour forecast pages
- Voice control integration (Home Assistant voice pipeline)
- HTTP screenshot endpoint (`/screenshot.png`)

The SD/SPIFFS filesystem browser streams directory pages in 4 KiB PSRAM-backed
chunks instead of buffering the complete HTML page in internal RAM. This avoids
internal-heap exhaustion when listing directories with many entries.
Successful file uploads return to the refreshed directory listing; failures
remain visible as error responses.
Select multiple files for sequential upload, or use the listing checkboxes to
download files together as a streamed, uncompressed ZIP (up to 4 GiB) or delete
selected items. Batch deletion requires confirmation and includes folder contents.
Uploads have no fixed application size limit and stream directly to storage;
insufficient space or other write failures return an error.

### ESP32-P4 10.1-inch framebuffer swapping

Both 10.1-inch board configurations collect LVGL partial draws between
`on_draw_start` and `on_draw_end` using `main_display.begin_frame()` and
`main_display.end_frame()`. Updates are copied into the inactive panel framebuffer,
preserving unchanged pixels, then submitted together at frame end. The driver
waits for scanout boundaries before reusing the old framebuffer; a swap error or
timeout marks the display failed rather than writing into an uncertain live buffer.
Direct draws outside a frame are presented individually. Other LVGL configurations
using this driver need the same hooks to present a whole LVGL refresh atomically.
Two RGB565 panel buffers require about 3.9 MiB of PSRAM at 800x1280, excluding
LVGL and camera buffers. Physical display testing is required to verify tearing
and refresh performance.

### Gallery image-load diagnostics

Tap a Gallery tile to show its slideshow fullscreen; tap again to return.
The normal display idle timeout is suspended while fullscreen is open.

Failed Gallery images log their SD path or media URL, the failing stage, and
the available filesystem, HTTP, decoder, or allocation reason. Allocation
diagnostics include free PSRAM and its largest contiguous block. URL credentials,
query strings, and fragments are omitted; SD filenames are preserved.
These warnings do not change slideshow retries or decoder fallbacks. To diagnose
a physical-device failure, capture the `Gallery: image load failed` warning and
the preceding decoder messages before deciding whether to change loading behavior.

On ESP32-P4, HA media-source JPEGs are decoded in the download worker directly
from the HTTP stream into scaled RGB565 frames. Compressed input buffering is
limited to a 64 KiB header prefix, avoiding a full-image PSRAM allocation and
full-resolution RGB intermediates. Streamed JPEGs support up to 32 MiB per file
and preserve EXIF orientation. PNG/GIF loading and buffered fallback for
unsupported JPEG headers (including progressive JPEGs) retain the 10 MiB limit.
Direct HTTP reads do not register the image-append callback, because ESP-IDF
also emits body events for those reads; consuming both duplicates and corrupts
the downloaded image. Successful decode/display diagnostics are available at
DEBUG level.
PNG/zlib decoder contexts and dynamic-Huffman workspaces use the existing
PSRAM-backed image allocator instead of the main-task stack. They are released
on success and failure; allocation failures report `outofmem` through the normal
Gallery diagnostics without increasing the task stack size.
ESP32-P4 software PNG decoding reads IDAT chunks directly from the input,
reconstructs non-interlaced 8/16-bit rows in the inflated buffer when possible,
and compacts pixels to RGB565 before shrinking the allocation. This avoids a
second compressed-data copy and overlapping full RGB/RGBA and RGB565 images.
The inflated source image must still fit in PSRAM; failures include dimensions
and channel count. PNG file-size limits and other targets are unchanged.
The bundled software decoder releases progressive JPEG coefficients after IDCT,
before allocating the final RGB image, reducing peak PSRAM use without changing
the decoded pixels.
ESP32-P4 software JPEG fallback writes RGB565 directly through a single RGB row,
avoiding full-image RGB intermediates and a second framebuffer allocation on
fragmented PSRAM.

---

## ESP32-S3 Sample (`7i-sample.yaml` / `7ib-sample.yaml`)

### Prerequisites
- Python 3 and pip OR Docker, or Home Assistant ESPHome add-on.
- ESPHome CLI: `pip install esphome`
- USB cable (for initial serial flashing) or network access for OTA flashing.
- Create `config/secrets.yaml` with your Wi-Fi and OTA credentials:

```yaml
wifi_ssid: "SSID"
wifi_password: "pwd"
ota_password: "ota_pwd"
ha_long_lived_access_token: "long-lived-access-token"
```

### Quick build (local CLI)
From the `config/` directory:
```bash
esphome compile 7i-sample.yaml
```

### ESP32-S3 RGB display alignment

The 800x480 ESP32-S3-Touch-LCD-7 uses a single PSRAM framebuffer at 12 MHz,
reduced from 14 MHz to leave bandwidth headroom for LVGL and admin file reads.
`CONFIG_SPIRAM_XIP_FROM_PSRAM` moves firmware code and read-only assets into
PSRAM at boot to reduce competing flash accesses when serving the admin UI.
This reserves approximately 2.5 MB of the board's 8 MB PSRAM for code/assets.
Flash/PSRAM bandwidth contention can starve RGB DMA and leave the physical
image shifted or wrapped, even while the screenshot remains correct.
The board uses `bounce_buffer_lines: 10`: two 16,000-byte SRAM buffers isolate
RGB DMA from direct PSRAM access. The cache is configured for 64 KB with
64-byte lines to improve refill throughput. PSRAM XiP keeps the cache available
during flash writes, which is important for bounce-buffer operation.
The admin folder/grid HTML builders also use PSRAM-backed strings to preserve
internal RAM for these buffers and networking.
ESP-IDF detects missed bounce-buffer transfers and resynchronizes at VSYNC
when needed instead of unconditionally restarting every second/frame.

The diagnostic **LCD Resync** button requests the same recovery without
rebooting or clearing the framebuffer; it is skipped while the display update
gate is active (for example, during OTA). Every-frame
`CONFIG_LCD_RGB_RESTART_IN_VSYNC` remains disabled to avoid refresh artifacts.
Bounce buffers previously caused flicker without the PSRAM XiP/cache settings.
With the combined configuration, physical testing of admin-page reloads no
longer showed scrolling; a brief vertical flicker remains when changing display
pages. Testing twenty-line buffers reduced the jump but subsequent testing
encountered color cycling and watchdog resets, so retain ten-line buffers at
12 MHz rather than treating larger buffers or lower clocks as a verified fix.
Other RGB boards retain the default `bounce_buffer_lines: 0`. A nonzero value
must divide the display height exactly.

After flashing, compare the physical display with a screenshot during Home
Assistant state bursts and local file operations, and after idle/wake and OTA.
Specifically reload `/admin/tiles` with an empty browser cache and check the
physical panel during the entire load. If artifacts remain, record their
trigger and whether the diagnostic resync button restores alignment; do not
change the vendor panel porch timings to compensate for DMA starvation.

### Flashing via USB (serial)
```bash
esphome run 7i-sample.yaml
# or specify a port:
esphome run 7i-sample.yaml --device /dev/ttyUSB0
```

### Flashing via OTA
```bash
esphome run 7i-sample.yaml
```

### Using Docker
```bash
docker run --rm -v "$(pwd)/config":/config -it esphome/esphome run 7i-sample.yaml
```

### Home Assistant
Add `7i-sample.yaml` to the ESPHome add-on dashboard and use the web UI to compile and flash.

### Flash encryption

Flash encryption and ESP-IDF NVS encryption are disabled in the project
configurations. The ESP32-P4 LVGL PPA cannot process rotated buffers allocated
in external PSRAM when flash encryption is enabled:

* `ESP32-S3-Touch-LCD-7.yaml` — 8 MB
* `ESP32-S3-Touch-LCD-7B.yaml` — 16 MB
* `ESP32-P4-WIFI6-Touch-LCD-7B.yaml` — 32 MB
* `ESP32-P4-WIFI6-TOUCH-LCD-10.1.yaml` — 32 MB

To erase and reprovision a device (this destroys NVS data and the existing
firmware), replace `COM7` with the device's port:

```bash
esptool --chip auto --port COM7 erase-flash
esphome run <board-sample>.yaml --device COM7
```

NVS preferences, including captive-portal Wi-Fi credentials, are stored
unencrypted in the normal ESP-IDF NVS partition.

### S3 sample screenshots

#### About
![About](images/about.png)

#### Heating Control
![Heating-Control](images/heating-control.png)

#### 8-day forecast
OpenWeatherMap One Call API 3.0 — https://openweathermap.org/api#one_call_3

![8-day forecast](images/8-day%20forecast.png)

#### 48-hour forecast
![48-hour forecast](images/48-hour%20forecast.png)

---

## ESP32-P4 Sample (`P4-7B-sample.yaml`)

Sample configuration for the **ESP32-P4-WIFI6-Touch-LCD-7B** board. This sample demonstrates the full feature set on the P4 platform and requires **ESPHome ≥ 2026.4.0** and **LVGL 9.5**.

### Hardware specs
- SoC: ESP32-P4 @ 360 MHz, 32 MB flash
- Display: 7" 1024×600 MIPI-DSI touch screen
- Connectivity: Wi-Fi 6 (802.11ax), Bluetooth 5
- SD card slot (SDMMC)
- Camera connector (OV5647 compatible)

### Home Assistant integrations required

| Integration | Purpose |
|-------------|---------|
| `climate.*` entities | Climate control page — displays setpoint, current temperature, and HVAC mode for each room |
| OpenWeatherMap (REST) | Weather daily and hourly forecast pages |
| Voice pipeline (assist) | Voice Control page — shows spoken transcript and assistant response |
| `input_select.ui_language` | Language selection for weather labels |

### Pages

The sample exposes an **`LVGL Page`** select entity (controllable from Home Assistant) to switch between pages:

| Option | Description |
|--------|-------------|
| `Climate` | Heating/cooling control widgets for up to 6 rooms. Shows current temperature, setpoint arc, and HVAC mode per zone. |
| `Voice Control` | Voice assistant interface showing spoken transcript and assistant response via the Home Assistant voice pipeline. |
| `Weather Daily` | 8-day weather forecast from OpenWeatherMap showing daily high/low, condition icons, and precipitation. |
| `Weather Hourly` | 48-hour weather forecast showing temperature and precipitation per hour. |

### Build and flash

From the `config/` directory:
```bash
# Compile
esphome compile P4-7B-sample.yaml

# Flash via USB (Windows COM port example)
esphome run P4-7B-sample.yaml --device COM7

# Flash via OTA
esphome run P4-7B-sample.yaml
```

### P4 sample screenshots

Screenshots captured from a running device using the `/screenshot.png` HTTP endpoint.
To switch pages before capturing, use the **LVGL Page** select entity in Home Assistant.

#### Climate page
![P4 Climate](images/p4-climate.png)

#### Voice Control page
![P4 Voice Control](images/p4-voice-control.png)

#### Weather Daily page
![P4 Weather Daily](images/p4-weather-daily.png)

#### Weather Hourly page
![P4 Weather Hourly](images/p4-weather-hourly.png)

### P4 sample2 (HATi) screenshots

On P4 MIPI DSI displays, HATi waits for its Home Assistant WebSocket update
queue to be empty and for 5 ms without incoming network-interface frames before
waiting for a fresh VSYNC callback. It checks both conditions again before
submitting a framebuffer. This observes frames delivered to ESP-IDF's network
interfaces, including non-Home-Assistant traffic, but cannot detect frames still
in the Wi-Fi coprocessor or prevent a packet arriving immediately after a check.
ESP-IDF switches the DMA framebuffer at a later frame boundary; older P4 revisions
provide a frame-completion callback in place of hardware VSYNC. Continuous traffic
or queued updates can delay the display, including touch feedback.
After a folder change, the previous framebuffer remains visible until initial
entity states, energy values, camera frames and configured gallery images have
loaded and the replacement folder has been redrawn. There is no timeout: missing
or unavailable configured content can keep the previous framebuffer visible.

#### HATi page
![P4 HATi](images/p4-10.1-hati.png)

#### P4-10.1 (HATi) weather forecast
![P4 HATi Weather](images/p4-10.1-weather forecast.png)

#### P4-10.1 (HATi) Darts
![P4 HATi Darts](images/p4-10.1-darts.png)  

## Typical workflow notes
- Use `esphome compile` to verify configuration without flashing.
- Use `esphome logs <sample>.yaml` to watch serial logs.
- Keep backups of working firmware binaries from the `.esphome/build/` directory.
- Use `esphome dashboard config/` to open a local web UI for managing multiple YAML files.

## Troubleshooting
- **Permission errors on serial ports**: add your user to the `dialout`/`tty` group, or use `sudo` (Linux/macOS).
- **OTA upload fails**: verify device IP, OTA password, and network firewall settings.
- **Build errors**: run `esphome compile <sample>.yaml` and inspect the full output.
- **P4 board not found**: ensure ESPHome ≥ 2026.4.0 is installed (`pip install --upgrade esphome`).
