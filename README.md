# TreadLink

**This is a personal fork, kept for my own use.** For the original project, see [nathanmarlor/treadlink](https://github.com/nathanmarlor/treadlink).

[![BuyMeCoffee][buymecoffeebadge]][buymecoffee]

ESP32 firmware that bridges a BLE treadmill (FTMS) to a Garmin watch by presenting as a Running Speed and Cadence (RSC) footpod sensor.

Runs on the [Seeed Studio XIAO ESP32-S3](https://www.seeedstudio.com/XIAO-ESP32S3-p-5627.html) and the Elecrow ESP32-C3 Mini.

Compared with the original, this fork adds the ESP32-C3, moves to ESP-IDF 6.1.1 and includes fixes from a code review.

## Install

The first install is over USB: [build from source](#building). There is no browser installer. Later versions can be [installed over Wi-Fi](#updating-over-wi-fi).

## What it does

Most Garmin watches don't natively support BLE treadmill data (FTMS). TreadLink sits between your treadmill and watch:

```
Treadmill ──BLE FTMS──> TreadLink ──BLE RSC──> Garmin Watch
                            │
                        WiFi Web UI
```

- Connects to any BLE FTMS treadmill as a client
- Advertises as a footpod sensor that Garmin watches discover natively
- Converts speed, cadence, distance, and incline data in real time (distance is calculated from speed, as some treadmills' own counters are in the wrong unit)
- Provides a web UI for setup, monitoring, and treadmill control

## Features

- **Dual-role BLE** — simultaneous GATT client (treadmill) and GATT server (Garmin)
- **Auto-reconnect** — reconnects to saved treadmill with exponential backoff
- **Treadmill control** — set speed, incline, start/stop via FTMS Control Point from the web UI
- **WiFi web UI** — responsive single-page interface for configuration and live data
- **Speed unit support** — show km/h or mph, with a separate setting for treadmills that report mph
- **WiFi fallback** — if your home network cannot be joined, the TreadLink hotspot comes back
- **Access control** — your own hotspot password and an optional web PIN
- **Simulated data** — diagnostics mode to test Garmin integration without a treadmill
- **Status LED** — blink patterns indicate connection state
- **Persistent config** — NVS storage for treadmill address, WiFi credentials, cadence settings and watch pairing

## Hardware

One of:

| Board | PlatformIO environment | Status LED |
|-------|------------------------|------------|
| Seeed Studio XIAO ESP32-S3 | `seeed_xiao_esp32s3` | Orange LED, GPIO 21 |
| Elecrow ESP32-C3 Mini | `esp32c3` | WS2812 RGB LED, GPIO 8 |

Plus:

- USB-C cable for power and initial flashing
- Optional: 3D printed case (see [`case/`](case/))

## 3D Printed Case

A printable enclosure is provided in the `case/` directory:

- **`TreadLink.3mf`** — ready-to-print 3MF file for the XIAO ESP32-S3
- **`elecrow-c3-mini/`** — snap-fit case for the Elecrow ESP32-C3 Mini, without pin headers (not yet test-printed). `treadlink-c3-case.3mf` is the plain model, `treadlink-c3-case-X2D.3mf` a Bambu Studio project for the X2D. Change dimensions in `build_case.py` and run `uv run build_case.py`, which rebuilds the plain model only

## Building

Requires [PlatformIO](https://platformio.org/).

Name your board's environment with `-e`. Without it, PlatformIO builds, and tries to upload, both.

```bash
# Build
pio run -e esp32c3                  # or: -e seeed_xiao_esp32s3

# Flash
pio run -e esp32c3 -t upload

# Monitor serial output
pio device monitor
```

Build settings live in `sdkconfig.defaults` and `sdkconfig.defaults.<chip>`. PlatformIO generates `sdkconfig.<environment>` from them once, so delete that file after changing the defaults.

The web page is embedded in the firmware. After editing `components/web_server/web/index.html`, regenerate the header, then run the host tests (no board needed):

```bash
python3 tools/gen_index_html.py
bash host_test/run.sh
```

## Setup

1. Flash the firmware with PlatformIO (see [Building](#building))
2. Connect to the **TreadLink** WiFi AP (password: `treadlink`)
3. Browse to `192.168.4.1`
4. Scan for your treadmill and connect
5. On your Garmin watch: Settings > Sensors > Add > search for "TreadLink"
6. Start a treadmill run on Garmin — speed and cadence data will flow automatically

To use your home WiFi instead of AP mode, enter its name and password in the web UI settings. TreadLink then appears on your network with the hostname `treadlink`. If it cannot join within 30 seconds, for example because the password is wrong or the router is out of range, it also starts the **TreadLink** AP so that you can reach `192.168.4.1` and fix the settings. It keeps retrying your network in the background.

## Updating over Wi-Fi

After one install over USB, set a web PIN under Settings: updates are refused without one.

**From a release:** under Settings > Firmware update, press Check for updates, then Update. The device downloads the latest release of this fork from GitHub, so it must have joined a Wi-Fi network with internet access: in hotspot mode only file upload works. To publish one, set the new number in `version.txt` and push a tag `v<number>`; the release workflow attaches the firmware.

**Your own build:**

1. Build with `pio run -e esp32c3` (or `-e seeed_xiao_esp32s3`).
2. Under Settings > Firmware update, choose `.pio/build/<env>/firmware.bin`.

Keep it powered for a minute afterwards. A build that restarts within its first 30 seconds is replaced by the previous one. The page is plain HTTP, so anyone on your network who learns the PIN can install firmware: use a long one. Keep a PIN set even if you never update this way, as anyone who can reach a board without one can set their own and then upload. Change the default hotspot password for the same reason.

## Settings

| Setting | Use |
|---------|-----|
| TreadLink hotspot password | 8-63 characters. The default, `treadlink`, is public, so change it |
| Web PIN | Optional, 4-16 characters without spaces. Needed to control the treadmill or change anything |
| Show speed and distance in mph | Changes the web UI only |
| Treadmill sends speed in mph | For treadmills that report and accept mph. Turn on if speeds read too low |
| Cadence per foot | Turn on if the watch shows double your cadence |

If you forget the web PIN or the hotspot password, erase the board and flash it again (`pio run -e <environment> -t erase`, then `-t upload`). This clears all settings.

## Web UI

The web interface provides:

- **Live data** — speed, cadence, distance, incline updated in real time
- **Wi-Fi status** — signal, BSSID, channel, security, addresses and MAC
- **Treadmill scan & connect** — discover and pair BLE FTMS treadmills
- **Treadmill control** — speed/incline sliders, presets, start/stop (when supported)
- **Configuration** — WiFi mode, hotspot password, web PIN, speed units, cadence settings
- **Simulate** — test Garmin integration without a treadmill
- **Log viewer** — real-time event log for debugging

## Architecture

```
components/
├── ble_common/          # Shared NimBLE stack init
├── ble_ftms_client/     # GATT client — connects to treadmill
├── ble_rsc_server/      # GATT server — advertises as footpod
├── data_bridge/         # FTMS → RSC unit conversion + cadence estimation
├── config_store/        # NVS persistent configuration
├── wifi_manager/        # WiFi AP/STA management
├── web_server/          # HTTP REST API + embedded HTML UI
└── led_status/          # Status LED blink patterns
main/
└── main.c               # Orchestration + callbacks
```

## LED Status

| Pattern | Meaning |
|---------|---------|
| Slow blink (1s) | No connection |
| Fast blink (100ms) | Scanning / connecting |
| Double blink | Treadmill connected, waiting for Garmin |
| Solid on | Both connected — data flowing |

## Support

If you find this useful, consider buying me a coffee:

[![BuyMeCoffee][buymecoffeebadge]][buymecoffee]

## License

MIT

[buymecoffee]: https://www.buymeacoffee.com/nathanmarlor
[buymecoffeebadge]: https://img.shields.io/badge/buy%20me%20a%20coffee-donate-yellow.svg?style=for-the-badge
