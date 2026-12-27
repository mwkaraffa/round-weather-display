# Round Weather Display

A desk weather station on an **ESP32** driving a **DIYUSER 2.1" 360×360 round TFT (GC9B72, SPI)**.
It shows a current-conditions dashboard and a 5-day forecast, pulls free data from Open-Meteo
(no API key), and is configured entirely over Wi-Fi — nothing is hard-coded.

![Weather display](docs/photo.jpg)

## Features

- **Dashboard screen** — location, date/time (NTP), big weather icon + condition, temperature,
  daily high/low, humidity, US AQI, UV index, wind (with compass), and pressure.
- **5-day forecast screen** — day, mini weather icon, and high/low for each day.
- **Auto-rotate** — the two screens swap every 60 seconds.
- **Wi-Fi setup portal** — on first boot (or if the saved network is unreachable) the display
  starts its own `WeatherSetup` network. Join it, open **http://192.168.4.1**, and enter your
  Wi-Fi + location. Settings are stored in flash (nothing hard-coded).
- **Setup button** — a quick tap on a case-mounted button re-enters Wi-Fi setup anytime.
- **3D-printed enclosure** — printable on a Bambu A1, with M3 self-tapping bosses, a screw-on
  back plate, and a snap-in USB cable bezel.

## Board variants

Two firmware builds are included; they share the same features and the same `wx_fonts.h`.

| Build | Board | Notes |
|-------|-------|-------|
| `firmware-s3/` | ESP32-S3 (e.g. XIAO ESP32-S3, N8R8/N16R8) | Has PSRAM → off-screen frame buffer, flicker-free drawing |
| `firmware-c6/` | Seeed XIAO ESP32-C6 | No PSRAM → draws directly to the panel (slight repaint each update) so RAM stays free for the HTTPS fetch; supports the external U.FL antenna |

## Hardware

| Part | Notes |
|------|-------|
| ESP32-S3 or XIAO ESP32-C6 | S3 wants PSRAM (OPI/QSPI) for smooth drawing; C6 works without |
| DIYUSER 2.1" round TFT | 360×360, GC9B72 controller, SPI |
| Momentary push button | optional, for case-mounted Wi-Fi setup |

### Wiring — ESP32-S3

| Display | GPIO | Display | GPIO |
|---------|------|---------|------|
| GND | GND | VCC | 3V3 (3.3 V only) |
| SCL | 12 | SDA | 11 |
| RST | 8 | DC | 9 |
| CS | 10 | BL | 14 |

Setup button: **GPIO 4** → GND. `SDO`, `TE`: not connected.

### Wiring — Seeed XIAO ESP32-C6

| Display | XIAO pin | GPIO | Display | XIAO pin | GPIO |
|---------|----------|------|---------|----------|------|
| GND | GND | — | VCC | 3V3 | — |
| SCL | D8 | 19 | SDA | D10 | 18 |
| RST | D1 | 1 | DC | D2 | 2 |
| CS | D3 | 21 | BL | D0 | 0 |

Setup button: **D9 / GPIO 20** → GND.

**C6 external antenna:** the onboard ceramic antenna is default. To use the U.FL connector, the
firmware sets `GPIO3` LOW (powers the RF switch) and `GPIO14` HIGH (selects external) in `setup()`.
Only keep that enabled while an antenna is actually plugged in.

## Firmware setup (Arduino IDE)

1. Install the ESP32 boards package by Espressif. The **C6 needs core 3.x**; if `esp32` isn't
   listed, add this URL under *File → Preferences → Additional Boards Manager URLs*:
   `https://espressif.github.io/arduino-esp32/package_esp32_index.json`
2. Install libraries:
   - **GFX Library for Arduino** (moononournation) — use a recent version (older ones predate C6)
   - **ArduinoJson** v7.x (Benoit Blanchon)
   - **Arduino_GC9B72** (MaliosDark) — add as ZIP from
     <https://github.com/MaliosDark/Arduino_GC9B72>
3. Open the matching sketch folder (`firmware-s3/…` or `firmware-c6/…`); keep its `.ino` and
   `wx_fonts.h` together.
4. Select your board:
   - S3: **ESP32S3 Dev Module**, PSRAM = *OPI PSRAM* (N8R8/N16R8) or *QSPI PSRAM*
   - C6: **XIAO_ESP32C6** (no PSRAM option)
5. Flash. On first boot, join the **WeatherSetup** network and open **192.168.4.1** to configure.

Units (°F/°C, 12/24 h) and refresh interval are constants near the top of the sketch.

## Enclosure

STL/3MF files are in `hardware/`, printed on a Bambu A1. The back plate attaches with four M3
self-tapping screws into the integrated bosses; the USB bezel presses into the cable opening.

## Credits

- Weather & air-quality data: [Open-Meteo](https://open-meteo.com/) (free, no key)
- Display driver: [Arduino_GC9B72](https://github.com/MaliosDark/Arduino_GC9B72)
