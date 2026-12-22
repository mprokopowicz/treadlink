# TreadLink

**This is a personal fork, kept for my own use.** For the original project, see [nathanmarlor/treadlink](https://github.com/nathanmarlor/treadlink).

[![BuyMeCoffee][buymecoffeebadge]][buymecoffee]

ESP32 firmware that bridges a BLE treadmill (FTMS) to a Garmin watch by presenting as a Running Speed and Cadence (RSC) footpod sensor.

Runs on the [Seeed Studio XIAO ESP32-S3](https://www.seeedstudio.com/XIAO-ESP32S3-p-5627.html) and the Elecrow ESP32-C3 Mini.

This fork has grown a fair way from the original: see [What this fork adds](#what-this-fork-adds). The C3 Mini is the board it has been used on, with one real treadmill and a Garmin watch. The XIAO ESP32-S3 is built by CI but has not been run with these changes.

## What this fork adds

**Updates without a cable**
- Upload a `firmware.bin` from the web page, or press **Update** to install the latest GitHub release of this fork
- A new build that fails to start is rolled back to the previous one
- Installing needs a web PIN; images for another chip or project are refused

**Accurate data on real hardware**
- Distance is calculated from speed, because some treadmills count it in the wrong unit (for example in 10 m steps)
- The web page shows the distance of the current session (if the treadmill reports a distance counter); the watch gets a running total that never goes backwards while TreadLink stays powered
- The watch gets zero speed and cadence when the treadmill disconnects or is silent for 5 seconds, instead of the last pace
- Speed is rounded rather than truncated
- Treadmills that split their data over several messages, or advertise themselves differently, are handled
- Failed connections are retried instead of leaving the bridge stuck
- The watch pairing survives a reboot

**Web UI**
- Wi-Fi status: signal, BSSID, channel, security, standard, addresses and MAC
- Installed version and build ID
- Treadmill commands report whether the treadmill accepted them, a failed Stop is called out, and a refusal of control is logged with its reason
- Separate settings for showing mph and for treadmills that send mph, and an option to send cadence per foot

**Security and reliability**
- Your own hotspot password, and an optional web PIN that locks for a minute after five wrong tries
- Cross-site requests, unknown host names and malformed or deeply nested requests are rejected
- If your Wi-Fi cannot be joined, the TreadLink hotspot comes up so that you can fix the settings
- A watchdog restarts the device if its main loop stops or a task hogs the processor

**Hardware, build and release**
- Elecrow ESP32-C3 Mini support, with a [3D printed case](#3d-printed-case)
- ESP-IDF 6.1.1, host tests that need no board, and CI and releases for both chips

## Install

The first install is over USB: [build from source](#building) and flash. There is no browser installer. After that, [update over Wi-Fi](#updating-over-wi-fi).

A board running a build without two app slots, such as the original TreadLink, needs that one USB flash too. Saved settings are kept unless you erase the flash.

## What it does

Most Garmin watches don't natively support BLE treadmill data (FTMS). TreadLink sits between your treadmill and watch:

```
Treadmill ──BLE FTMS──> TreadLink ──BLE RSC──> Garmin Watch
                            │
                        WiFi Web UI
```

- Connects to any BLE FTMS treadmill as a client
- Advertises as a footpod sensor that Garmin watches discover natively
- Sends speed, cadence and distance to the watch in real time. Cadence is estimated from speed; incline is shown in the web UI only
- Provides a web UI for setup, monitoring, and treadmill control

## Features

- **Dual-role BLE** — simultaneous GATT client (treadmill) and GATT server (Garmin)
- **Auto-reconnect** — reconnects to saved treadmill with exponential backoff
- **Treadmill control** — set speed, incline, start/stop via FTMS Control Point from the web UI, on treadmills that allow it
- **WiFi web UI** — responsive single-page interface for configuration and live data
- **Speed unit support** — show km/h or mph, with a separate setting for treadmills that report mph
- **WiFi fallback** — if your home network cannot be joined, the TreadLink hotspot comes back
- **Access control** — your own hotspot password and an optional web PIN
- **Simulated data** — diagnostics mode to test Garmin integration without a treadmill
- **Status LED** — blink patterns indicate connection state
- **Persistent config** — NVS storage for treadmill address, WiFi credentials, cadence settings and watch pairing
- **Updates over Wi-Fi** — from a file or a GitHub release, with automatic rollback

## Hardware

One of:

| Board | PlatformIO environment | Status LED |
|-------|------------------------|------------|
| Seeed Studio XIAO ESP32-S3 | `seeed_xiao_esp32s3` | Orange LED, GPIO 21 |
| Elecrow ESP32-C3 Mini | `esp32c3` | WS2812 RGB LED, GPIO 8, lit dim orange (the other LED is a power light) |

Plus:

- USB-C cable for power and initial flashing
- Optional: 3D printed case (see [`case/`](case/))

## 3D Printed Case

A printable enclosure is provided in the `case/` directory:

- **`TreadLink.3mf`** — ready-to-print 3MF file for the XIAO ESP32-S3
- **`elecrow-c3-mini/`** — snap-fit case for the Elecrow ESP32-C3 Mini, without pin headers (not yet test-printed). `treadlink-c3-case.3mf` is the plain model, `treadlink-c3-case-X2D.3mf` a Bambu Studio project for the X2D. Change dimensions in `build_case.py` and run `uv run build_case.py`, which rebuilds the plain model only. The lid is engraved "mihau"

## Building

Requires [PlatformIO](https://platformio.org/). The platform is pinned to `espressif32@9.0.0`, which is ESP-IDF 6.1.1.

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

The web page is embedded in the firmware. After editing `components/web_server/web/index.html`, regenerate the header, then run the host tests (they need only a C compiler):

```bash
python3 tools/gen_index_html.py
bash host_test/run.sh
```

GitHub Actions builds both boards on every push and pull request, runs the host tests and checks that the embedded page is current.

## Setup

1. Flash the firmware with PlatformIO (see [Building](#building))
2. Connect to the **TreadLink** WiFi AP (password: `treadlink`)
3. Browse to `192.168.4.1`
4. Scan for your treadmill and connect
5. On your Garmin watch: Settings > Sensors > Add > search for "TreadLink"
6. Start a treadmill run on Garmin — speed, cadence and distance will flow automatically

To use your home WiFi instead of AP mode, enter its name and password in the web UI settings. TreadLink then appears on your network with the hostname `treadlink`. If it cannot join within 30 seconds, for example because the password is wrong or the router is out of range, it also starts the **TreadLink** AP so that you can reach `192.168.4.1` and fix the settings. It keeps retrying your network in the background, and turns the AP off again once it is back and nobody is using it.

Open the web UI by IP address or by the name `treadlink` (also `treadlink.local`, `treadlink.lan` and the like, if your router provides them). The ESP-IDF default name `espressif` works too; other names are refused.

## Updating over Wi-Fi

Set a web PIN under Settings first: uploading and installing are refused without one.

**From a release:** under Settings > Firmware update, press **Check for updates**, then **Update**. Only a newer version than the installed one is offered. The device downloads it from GitHub itself, so it must have joined a Wi-Fi network with internet access: in hotspot mode only file upload works.

**Your own build:**

1. Build with `pio run -e esp32c3` (or `-e seeed_xiao_esp32s3`).
2. Under Settings > Firmware update, choose `.pio/build/<env>/firmware.bin`.

The device restarts when it is done. Keep it powered for a minute: a build that restarts within its first 30 seconds is replaced by the previous one.

**Security:** releases are not signed, so whoever can publish a release on this repository can install firmware on a device that updates from it. The web page is plain HTTP, so anyone on your network who learns the PIN can install firmware: use a long one. Keep a PIN set even if you never update this way, as anyone who can reach a board without one can set their own and then upload. Change the default hotspot password for the same reason.

## Releasing

1. Set the new number in `version.txt`, commit and push.
2. Push the matching tag (`v1.4.0` for `1.4.0`), or create a release with that tag on GitHub.

The release workflow builds both chips and attaches the firmware a few minutes later. It fails if the tag and `version.txt` differ. The attached files can also be flashed over USB; `manifest.json` lists their addresses. The browser flasher in `docs/` is not live: it needs GitHub Pages, and the Pages workflow is started by hand.

## Settings

| Setting | Use |
|---------|-----|
| Cadence speed multiplier and base | How cadence is estimated from speed (defaults 1.4 and 120 steps/min) |
| WiFi mode, network name, password | Own hotspot, or join your network. A new network name needs its password again |
| TreadLink hotspot password | 8-63 characters. The default, `treadlink`, is public, so change it |
| Web PIN | 4-16 characters without spaces. Once set, needed to control the treadmill or change anything. Required for updates |
| Show speed and distance in mph | Changes the web UI only |
| Treadmill sends speed in mph | For treadmills that report and accept mph. Turn on if speeds read too low |
| Cadence per foot | Turn on if the watch shows double your cadence |
| Auto-connect on boot | Reconnect to the saved treadmill at startup |

If you forget the web PIN or the hotspot password, erase the board and flash it again (`pio run -e <environment> -t erase`, then `-t upload`). This clears all settings.

## Web UI

The web interface provides:

- **Live data** — speed, cadence, distance, incline updated in real time
- **Wi-Fi status** — signal, BSSID, channel, security, addresses and MAC
- **Treadmill scan & connect** — discover and pair BLE FTMS treadmills
- **Treadmill control** — speed/incline sliders, presets, start/stop. Some treadmills refuse remote control; the event log then says why. Keep the console's stop button or safety key within reach
- **Configuration** — WiFi mode, hotspot password, web PIN, speed units, cadence settings
- **Firmware update** — installed version, check for updates, upload a file
- **Simulate** — test Garmin integration without a treadmill (not while one is connected)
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
├── web_server/          # HTTP REST API, embedded HTML UI, firmware updates
└── led_status/          # Status LED blink patterns
main/
└── main.c               # Orchestration + callbacks
host_test/               # Tests that run on your computer
tools/                   # Embeds the web page
case/                    # 3D printed cases
```

## LED Status

| Pattern | Meaning |
|---------|---------|
| Slow blink (1s) | No treadmill (even if the watch is connected) |
| Fast blink (100ms) | Scanning / connecting |
| Double blink | Treadmill connected, waiting for Garmin |
| Solid on | Both connected — data flowing |

## Support

The original TreadLink is by [nathanmarlor](https://github.com/nathanmarlor). The coffee link goes to them:

[![BuyMeCoffee][buymecoffeebadge]][buymecoffee]

## License

MIT

[buymecoffee]: https://www.buymeacoffee.com/nathanmarlor
[buymecoffeebadge]: https://img.shields.io/badge/buy%20me%20a%20coffee-donate-yellow.svg?style=for-the-badge
