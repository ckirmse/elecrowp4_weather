# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

This is an ESP32-P4 weather station that displays outdoor conditions (temperature and humidity from an AcuRite 433 MHz sensor via a CC1101 OOK radio) and indoor conditions (temperature, humidity, pressure, and air quality from a BME680 I2C sensor) on a 1024×600 MIPI-DSI display using LVGL. It runs on the Elecrow CrowPanel Advanced 7" P4 board.

## Build Commands

ESP-IDF v6.1.1 is installed with the ESP-IDF Installation Manager (eim, https://docs.espressif.com/projects/idf-im-ui/) under `~/.espressif/`. `tools/idf_env.sh` activates it (and pins the version tag); never source `~/esp/esp-idf/export.sh`.

```bash
. tools/idf_env.sh
export IDF_TARGET=esp32p4
idf.py -B build -DSDKCONFIG=build/sdkconfig reconfigure
idf.py -B build -DSDKCONFIG=build/sdkconfig build
idf.py -B build -DSDKCONFIG=build/sdkconfig flash
idf.py -B build -DSDKCONFIG=build/sdkconfig monitor
```

To attach the monitor to a running device **without resetting it** (e.g. to inspect a live failure), add `--no-reset`:

```bash
idf.py -B build -DSDKCONFIG=build/sdkconfig monitor --no-reset
```

Recent logs are also viewable on-device: tapping the screen switches to a scrollable log view backed by a 1 MB PSRAM ring buffer capturing all log output (roughly days of history). The view shows a 32 KB window; `< older` / `newer >` buttons page through the ring (a `-N KB` badge shows how far back you are) and the X button returns to the weather screen. The `filter` button hides the periodic BME680/AcuRite lines so one page spans hours or days of network events instead of ~20 minutes; while scrolled back or paged back the text is frozen so new log lines don't move it. The `off` button (top left) loads an empty black screen and cuts the backlight (PWM duty 0 plus the GPIO 29 power-enable pin); any touch turns it back on and returns to the weather screen. Every `lprintf`/`eprintf` line carries a local wall-clock `HH:MM:SS` prefix once NTP has synced (`--:--:--` before), plus the uptime-ms stamp, so a failure found hours later can be placed in time.

The `-DSDKCONFIG=` flag keeps the generated sdkconfig isolated inside the build directory, matching CIC project convention for P4.

No tests or linter are configured.

### WiFi / NTP credentials

WiFi SSID and password are set via Kconfig (not hardcoded). Before first build:

```bash
idf.py -B build menuconfig   # → "Weather Station NTP" menu
```

Leave SSID empty to skip NTP sync entirely. Credentials are stored in `build/sdkconfig` (not committed).

### Managed components

`managed_components/` is auto-populated by the IDF component manager from `main/idf_component.yml`. Do not edit files there directly. `dependencies.lock` should be committed for reproducible builds.

## Hardware

**Board:** Elecrow CrowPanel Advanced 7" P4 (ESP32-P4, 32MB PSRAM, 16MB flash, 1024×600 MIPI-DSI display via EK79007)

**WiFi:** The ESP32-P4 has no native WiFi. The board includes an ESP32-C6 companion chip connected via 1-bit SDIO (slot 1). This is handled by `esp_hosted` + `esp_wifi_remote` components, configured in `sdkconfig.defaults`. WiFi behaves like normal `esp_wifi` from application code (every `esp_wifi_*` call is a synchronous RPC to the C6 with a 5 s timeout), but if WiFi is broken, investigate the SDIO transport (GPIO reset pin 32, CLK/CMD/D0 on pins 18/19/14). `wifi_manager.cc` enables a 30 s C6 heartbeat and logs `ESP_HOSTED_EVENT`s; a hard SDIO transport failure makes esp_hosted reboot the P4 by itself. Silent SDIO wedges (observed: `PKT_LEN reg all-ones` bus errors, after which esp_hosted drops all RX forever without raising any `TRANSPORT_` event) starve the heartbeat; `c6_recovery_task` in `wifi_manager.cc` watches heartbeat age and after 150 s of silence hard-resets the C6 (GPIO 32, via `esp_hosted_deinit`/`esp_hosted_init`/`esp_hosted_connect_to_slave`) and redoes the full WiFi bring-up — the P4 is never restarted. esp_hosted gates `WIFI_EVENT_STA_START`/`STA_CONNECTED` on private `netif_started`/`netif_connected` flags (`rpc_wrap.c`) that a C6 reset clears while the station netif is still up; it then swallows those events forever ("Station mode: Connected" logged, but no `Associated, waiting for IP`, no DHCP). Recovery therefore posts synthetic `STA_DISCONNECTED` + `STA_STOP` events when `esp_wifi_stop()` fails, and the 60 s WiFi watchdog does an `esp_wifi_stop()`/`esp_wifi_start()` cycle when the C6 reports an AP but `STA_CONNECTED` never arrived.

**mDNS:** initialised once in `wifiManagerInit()` and never freed. The mdns component re-enables its multicast socket on `IP_EVENT_STA_GOT_IP` itself; do not add an `mdns_free()`/`mdns_init()` restart — it raced `report_task`'s blocking `mdns_query_a()` and could leave mDNS silently dead.

**CC1101 wiring** (update `main/cc1101.h` if pins change):

| CC1101 pin | Board pin | GPIO |
|------------|-----------|------|
| SCK        | IO5       | 5    |
| MOSI (SI)  | IO3       | 3    |
| MISO (SO)  | IO4       | 4    |
| CSN        | IO2       | 2    |
| GDO0       | IO25      | 25   |
| GDO2       | NC        | —    |
| VCC        | 3.3V      | —    |
| GND        | GND       | —    |

Note: many cheap CC1101 modules are clones that return `0x0F` from the VERSION register instead of the genuine TI value `0x14`. They work fine for OOK receive.

**BME680 wiring** (bus pins defined in `main/main.cc`, address at the top of `main/bme680.cc`):

| BME680 pin | GPIO |
|------------|------|
| SDA        | 45   |
| SCL        | 46   |
| I2C addr   | 0x77 |

The sensor runs warm; `bme680.cc` subtracts a 2.0°C calibration offset from raw temperature readings.

**Touch (GT911, built into the panel):** shares the same I2C bus as the BME680 (SDA 45 / SCL 46, bus created once in `main.cc` and passed to both drivers). INT = GPIO 42, RST = GPIO 40, I2C addr 0x5D. Initialized in `main/touch_input.cc` as an LVGL pointer indev.

## Architecture

### Startup sequence

`app_main` creates `run_task` pinned to core 1, which performs all initialization in order:

1. `Display::init()` — MIPI-DSI + LVGL
2. `WeatherDisplay::init()` — builds the single main screen and loads it immediately
3. Initial `lv_tick_inc` + `lv_timer_handler` call to render the blank screen
4. CC1101 and SignalCapture init; if CC1101 is not detected, `showRadioError()` is called
5. `radio_task`, `bme_task`, and (if SSID is set) `ntp_sync_task` are launched
6. 1-second clock timer started; UI loop begins

There is no longer a startup screen or a startup LVGL timer. NTP status messages are written to `s_status_buf` / `s_status_dirty` by `on_ntp_status()` (called from the NTP task); the UI loop checks `s_status_dirty` each iteration and forwards the message to `weather_display.showStatus()`.

### Task architecture

After startup, three sensor tasks run independently and communicate with the UI task via a mutex-protected `WeatherState` struct and `xTaskNotify`:

- **`radio_task`** (priority 5) — drains `SignalCapture` queue, feeds edges to `AcuriteDecoder`; on a valid packet, updates `s_state.outdoor_*` under mutex and notifies the UI task.
- **`bme_task`** (priority 2) — reads BME680 every 10 s; updates `s_state.indoor_*` under mutex and notifies the UI task.
- **`report_task`** (priority 1, only when WiFi is configured) — self-paced: every 60 s (15/30 s backoff after a failure) it snapshots `WeatherState` and HTTP-GETs a report if `ntp_synced && indoor_valid && outdoor_valid` and the outdoor data is under 30 min old. Success clears the on-screen `report:` error badge; failures retry on the timer, so the badge always self-clears once the server is reachable (retries are deliberately NOT coupled to RF packet arrival).
- **`net_health_task`** (priority 1, `main/net_health.cc`, only when WiFi is configured) — diagnostics only, never takes recovery action. Every 60 s it pings the gateway; combined with the latest app result (`netHealthReportResult()` fed by `report_task` and `ntpSyncTime()`) it tracks a healthy/DEGRADED state. On each transition, every 10 min while degraded, and hourly while healthy it logs one `NET ...:` line covering every layer: WiFi RSSI/channel, IP/gateway/DNS/DHCP state, gateway ping, DNS lookup, mDNS lookup of the report host, C6 heartbeat age, and internal heap free/min/largest-block. When the network dies while WiFi still looks connected, that line is what identifies the failing layer.
- **`ntp_sync_task`** (priority 1) — syncs NTP immediately at startup, then retries every 60 s on failure or re-syncs daily on success. On sync, sets `s_state.ntp_synced = true` under mutex and notifies the UI task.
- **UI task (`run_task`, core 1)** — blocks on `xTaskNotifyWait` (5 ms timeout). On notification (sensor update or 1-second clock tick), takes a snapshot of `WeatherState` under the mutex, calls `weather_display.render(snapshot)`, then `lv_timer_handler()`.

### UI loop cadence

```
while (true) {
    xTaskNotifyWait(5 ms timeout);    // wake on sensor update or clock tick
    lv_tick_inc(elapsed_ms);          // advance LVGL clock
    if (s_status_dirty) {
        weather_display.showStatus(s_status_buf);  // NTP progress messages
    }
    if (was_notified) {
        snapshot = s_state (under mutex);
        weather_display.render(snapshot);
    }
    lv_timer_handler();               // drive LVGL rendering
}
```

### Signal path: CC1101 → decoded reading

1. **CC1101** (`main/cc1101.h/.cc`) — SPI driver (manual CS, SPI2_HOST). Configured for 433.92 MHz OOK async serial mode (`PKTCTRL0=0x32`): GDO0 outputs the raw demodulated OOK signal.
2. **SignalCapture** (`main/signal_capture.h/.cc`) — GPIO ISR on GDO0 (both edges). Timestamps each edge with `esp_timer_get_time()` and pushes a `PulseEvent` to a FreeRTOS queue (depth 256).
3. **AcuriteDecoder** (`main/acurite.h/.cc`) — State machine (IDLE → PREAMBLE → DATA). Key subtleties:
   - **GDO0 polarity is inverted**: LOW = OOK carrier present, HIGH = idle. The decoder therefore acts on RISE edges (carrier-ON ends), and `pulse_us` is the carrier-ON duration.
   - **Adaptive thresholds**: during PREAMBLE, the decoder accumulates a running average of pulse widths. On transition to DATA, it sets `data_threshold_us = avg * 55%` to split short (bit-0) from long (bit-1) pulses. This makes the decoder robust to CC1101 AGC compression.
   - 7 bytes per packet; checksum = `sum(bytes[0..5]) & 0xFF == bytes[6]`.
4. **Display** (`main/display.h/.cc`) — Initialises the MIPI-DSI bus, EK79007 panel, and LVGL 9 with two PSRAM-backed frame buffers in `LV_DISPLAY_RENDER_MODE_DIRECT`. Flush callback calls `esp_lcd_panel_draw_bitmap`.
5. **WeatherDisplay** (`main/weather_display.h/.cc`) — LVGL UI. Single main screen (two-column layout): right column = outdoor AcuRite temp/humidity; left column = date, time, indoor BME680 temp, humidity, pressure, gas resistance; status bar at bottom. Public API: `render(const WeatherState &)`, `showStatus(const char *)`, `showRadioError(const char *)`. Timezone is hardcoded to `PST8PDT` in `WeatherDisplay::init()`.
6. **WeatherState** (`main/weather_state.h`) — Plain struct holding all sensor readings. `ntp_synced` bool; `outdoor_*` fields (`outdoor_captured_us` is monotonic `esp_timer_get_time()` at capture, not wall clock); `indoor_*` fields. Each sensor section has a `*_valid` flag. Shared across tasks under `s_state_mutex`.

### IDF 6.x component notes

In IDF 6.0 vs 5.x, two components were absorbed into larger ones:
- `esp_lcd_mipi_dsi` → now part of `esp_lcd` (DSI sources compiled in for P4 target)
- `esp_ldo` → now part of `esp_hw_support` (LDO sources in `esp_hw_support/ldo/`)

`main/CMakeLists.txt` REQUIRES `esp_lcd` and `esp_hw_support` accordingly.

## Key Files

| File | Purpose |
|------|---------|
| `sdkconfig.defaults` | ESP32-P4 Kconfig defaults — PSRAM, LVGL, WiFi via C6/SDIO companion |
| `partitions.csv` | Custom partition table (2 MB factory app partition) |
| `main/Kconfig.projbuild` | Adds "Weather Station NTP" menu (WiFi SSID/password) |
| `main/idf_component.yml` | Managed components: `esp_lcd_ek79007`, `lvgl 9.5`, `esp_hosted`, `esp_wifi_remote`, `bme68x` |
| `main/cc1101.h` | **CC1101 pin definitions** — update these when rewiring |
| `main/bme680.h/.cc` | BME680 I2C driver; **pin and I2C address defined at top of `bme680.cc`**; applies 2°C temp offset |
| `main/weather_state.h` | Shared `WeatherState` struct — outdoor (AcuRite) and indoor (BME680) readings |
| `main/acurite.cc` | AcuRite 592TXR OOK-PWM decoder; checksum, packet layout, adaptive thresholds |
| `main/ntp_sync.cc` | WiFi connect + SNTP sync; calls `NtpStatusCb` at each stage |
| `main/log_ring.cc` | PSRAM ring buffer capturing all log output (esp_log vprintf hook) |
| `main/touch_input.cc` | GT911 touch driver + LVGL pointer indev; **touch pin definitions** |
| `main/lv_font_sourcesanspro_bold36.c` | 36pt bold Source Sans Pro font |
| `main/lv_font_sourcesanspro_bold72.c` | 72pt bold Source Sans Pro font |
| `main/lv_font_sourcesanspro_bold300.c` | 300pt bold Source Sans Pro font (large outdoor temp display) |
| `main/lv_font_sourcesanspro_regular16.c` | 16pt regular Source Sans Pro font |
| `main/lv_font_sourcesanspro_regular24.c` | 24pt regular Source Sans Pro font |

## Coding Standards

Follows the conventions of the `~/cic` project:
- C++17, classes with `m_` prefix for member variables
- `static const char * TAG` per translation unit
- `lprintf(TAG, ...)` / `eprintf(TAG, ...)` wrappers (defined in `main.cc`, declared in `log_util.h`)
- `ESP_ERROR_CHECK(...)` for ESP-IDF calls
- `memset` to zero-init structs before filling fields
- `#pragma once` header guards
- No docstring blocks; comments only for non-obvious WHY
- Always brace `if`/`for`/`while` bodies — never on the same line as the keyword, never without braces
- Time-unit suffixes: use `_SEC` for seconds, `_MS` for milliseconds, `_US` for microseconds
