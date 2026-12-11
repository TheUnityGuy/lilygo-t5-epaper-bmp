# BMP/JPG display for 4.7" LilyGo E-Paper
🇵🇱 [Wersja polska](./README.md) | 🇬🇧 **English**

![LilyGo 4.7" E-Paper display](./images/lilygo.png "LilyGo 4.7inch E-Paper display")

This PlatformIO program displays BMP or JPG info panels fetched from an HTTP/S server on the 4.7" LilyGo T5 e-paper display (960×540), updating every `sleepDuration` minutes (60 by default) with support for urgent task blinking, on-device diagnostics, local & remote battery telemetry, and a QR-code WiFi setup portal.

## Note
It supports only the older version of the LilyGo T5 4.7" module featuring the **ESP-WROVER-E** controller ([picture](./images/esp_wrover.png)). At least it was tested only on this one.

## Screenshots
- **Urgent task partial-refresh blink + low-battery warning:**
![Urgent task blink and low-battery warning](./images/lilygo_blink.png "Urgent task blink and low-battery warning")

- **Battery telemetry & discharge forecast:**
![Device diagnostics and battery discharge chart](./images/lilygo_stats.png "Device diagnostics and battery discharge chart")

## Features & Recent Changes

### Unified Vikunja + Google Calendar Agenda (`extras/info_panel/jpg.php`)
- **Merged chronological feed:** Combines upcoming Google Calendar `.ics` events with **Vikunja v2** tasks (`done = false`, priority higher than Low, with due date) in `Europe/Warsaw`.
- **Countdown date pills & wrapping:** Groups items under `ZALEGŁE`, `DD.MM, dziś`, `DD.MM, jutro`, `DD.MM, pojutrze`, or `DD.MM, za N dni`, with 2-line word wrapping and `...` truncation.
- **Compact monthly calendar & low-battery warning:** Right sidebar shows today's date, a monthly grid (3px black border for today, gray highlight for event/deadline days), task/overdue counts, and a **`NISKA BATERIA: X%`** warning banner when battery SoC drops to `<= 20%`.
- **Full 960×540 canvas:** Top status bar can be disabled (`enableTopBar = false`) to reclaim the top 30px for the agenda.

### Urgent Task Partial-Refresh Blinking (`main.cpp`)
- **Server-driven bounding boxes:** Expects a 4-byte big-endian length prefix + JSON metadata (`{"boxes":[{"x":...,"y":...,"w":...,"h":...}]}`) prepended to the JPEG payload for urgent Vikunja tasks (`(overdue && priority > 2) || (within 24h && priority > 3)`).
- **Direct decode & 3-frame bipolar partial refresh:** Decodes JPEGs directly into the 4bpp framebuffer via ESP32 ROM `tjpgd`, caches ready-to-DMA 2-bit bipolar row buffers (`/blink.bin`) and the full frame (`/frame.bin`) to SPIFFS in 4KB SRAM chunks, and toggles urgent rows without flashing the whole screen.
- **Battery-friendly scheduling:** Configurable `blinkIntervalSec` (default `10s`), periodic WiFi-free anti-fade full refresh (`antiFadeEveryNBlinks`), and configurable night quiet hours (`enableQuietHours`, `quietStartHour`–`quietEndHour`).

### Physical Buttons, On-Device Diagnostics & WiFi Config AP (`main.cpp`)
- **S1 (`GPIO 39`) — Deep-sleep wake & mode toggle:** Uses `ext1` wakeup (`ESP_EXT1_WAKEUP_ALL_LOW`) alongside the sleep timer to switch instantly between **Agenda** (restored from SPIFFS `/frame.bin` with no WiFi) and **On-Device Diagnostics** (zero WiFi).
- **On-Device Diagnostics UI:** Shows battery voltage/SoC, local discharge prediction (48-sample `RTC_DATA_ATTR` ring buffer with recharge detection and linear regression `mV/h` rate to `3.30 V`), WiFi RSSI/SSID, blink count, and an on-device voltage history chart. Also appears automatically if WiFi connection fails.
- **S2 (`GPIO 34`) — QR Code WiFi Config AP:** Press **S2** within the 15-second window on the Diagnostics screen to launch a SoftAP (`apSsid` / `apPassword`), render scannable **QR codes** for joining WiFi and opening `http://192.168.4.1`, and configure WiFi/URL/sleep/blink settings persistently in **NVS (`Preferences`)**.

### Battery Telemetry & DHT11 Logging
- **Zero-extra-request telemetry:** Appends `?bat=<V>&rssi=<dBm>&blinks=<N>` to the hourly `imageUrl` fetch; `jpg.php` logs readings to `battery_log.json` and computes recharge predictions, while `extras/data_receiver/battery.php` renders an interactive Chart.js battery dashboard.
- **DHT11 sensor support:** Can optionally read temperature/humidity on PIN 15 and POST to `extras/data_receiver/sensor.php`.

### Reliability & Security Fixes
- Added `settings.h` to `.gitignore` and untracked it from git so WiFi/API credentials stay local.
- Fixed `estimateRuntimeHours` BMP/JPG consumption swap and `strdup(...)` leaks.
- Guarded `epd_init()` (`ensureEpdInit`) and deferred hardware EPD init until after HTTPS downloads to prevent `WiFiClientSecure` SSL OOM (`-32512`).
- Used chunked 4KB SRAM transfers for SPIFFS reads/writes from PSRAM `framebuffer`.
- Fixed battery-mode screen dimming by using `epd_poweroff()` on awake screens (`drawDiagnosticScreen` / `runConfigPortal`) and ensuring `epd_poweroff_all()` is followed immediately by `esp_deep_sleep_start()`.

## Extras folder
In the `extras` folder:
- `extras/info_panel/jpg.php` — Unified Polish Google Calendar + Vikunja v2 info panel generator with countdown pills, calendar grid, blink-box metadata, battery logging, and low-battery warning (credential-free template).
- `extras/info_panel/bitmap.php` — Simple English BMP generator for upcoming Google Calendar events.
- `extras/data_receiver/battery.php` — Chart.js dashboard and discharge prediction viewer for `battery_log.json`.
- `extras/data_receiver/sensor.php` — PHP data receiver for DHT11 + battery POSTs (`data.json`) with a Chart.js dashboard.

## Installation
0. Deploy server scripts (based on `extras/`) on your machine.
1. Download PlatformIO from [here](https://platformio.org/platformio-ide).
2. Clone this repo or download the `.zip` directly.
3. Open the project with PlatformIO and let it sync dependencies (`LilyGo-EPD47`, `DHT sensor library`, `QRCode`).
4. Create/edit `settings.h` (git-ignored) and adjust your WiFi, server URL, and button/blink preferences.
5. Compile and upload the project onto your device over USB (subsequent config changes can be done via S2 WiFi Config AP).
