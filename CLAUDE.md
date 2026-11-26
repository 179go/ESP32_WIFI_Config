# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project overview

ESP32-S3 firmware built with ESP-IDF. The device keeps an open setup AP (`ESP32S3-Setup-<12-digit MAC>`) online while its STA interface connects to a user's router. A browser portal configures personal or WPA2/WPA3-Enterprise Wi-Fi, and NAPT can share the STA connection with AP clients. The existing build was generated with ESP-IDF 5.5.6.

The real entry point is `main/main.c`; much of `README.md` is still the inherited Hello World template. Its USB/UART console section is applicable: logs use UART0 at 115200 baud, with USB Serial/JTAG as a secondary console.

## Build, flash, and monitor

Run these from a shell with the ESP-IDF environment exported (`IDF_PATH` and `idf.py` available):

```bash
idf.py set-target esp32s3   # needed for a fresh tree or target change; regenerates sdkconfig
idf.py build
idf.py -p COMx flash monitor
idf.py -p COMx monitor      # monitor only; exit with Ctrl+]
idf.py menuconfig
idf.py fullclean
```

Replace `COMx` with the actual port. USB1/CH343P is the usual UART0 flashing and logging connection; native USB Serial/JTAG on USB2 may enumerate as a different port.

`main/CMakeLists.txt` also builds a SPIFFS image from `storage/`, and `FLASH_IN_PROJECT` includes it in normal project flashing. Thus changing `storage/index.html` requires rebuilding and flashing, not just resetting the device.

### Tests and validation

There is no maintained automated test suite for the current application. `pytest_hello_world.py` is an inherited template whose tests expect `Hello world!`; it does not test this firmware and should not be treated as a passing/failing project check without rewriting it.

Validation is currently hardware-based: connect to `ESP32S3-Setup-<12-digit MAC>`, open `http://192.168.4.1`, scan and connect to a network, then check status updates, saved-network reconnection, and the periodic `[NET]` console probe.

## Architecture

### Startup and ownership

`app_main()` performs initialization in dependency order:

1. NVS, including erase/reinitialize recovery for incompatible or full NVS pages.
2. SPIFFS at `/storage`, backed by the `storage` partition.
3. Wi-Fi AP+STA, saved-history loading, automatic connection, and NAPT.
4. The HTTP portal.
5. The periodic Internet connectivity task.

Startup failures are generally fatal through `ESP_ERROR_CHECK`; NAPT enablement is intentionally warning-only so the setup portal still works without Internet sharing. The UART1 echo module exists in `uart_bus.c`, but its `uart_bus_init()` call is currently commented out in `app_main()`.

### Wi-Fi state and concurrency

`wifi_mgr` owns all Wi-Fi behavior and state; `web_portal` only translates HTTP requests into its API. The STA state machine is `IDLE -> CONNECTING -> CONNECTED`, with `FAILED` for rejected, timed-out, or unexpectedly dropped connections.

- Wi-Fi/IP event callbacks advance state, a per-connection watchdog enforces the 20-second timeout, and a separate task retries unexpected disconnections every five seconds.
- A connection sequence number prevents an old watchdog from timing out a newer connection. Event-group result bits are cleared before each new attempt.
- Shared state and saved-history data are protected by a mutex. Public status is copied into a snapshot while locked so callers can serialize it after unlocking.
- Scanning is synchronous and normally takes 2–4 seconds. It is rejected while connecting or another scan is active, because scanning shares the radio with the AP+STA connection. AP and STA also share a radio channel.
- Enterprise connections use `esp_eap_client` with PEAP and a username/password. EAP is disabled when switching back to a personal network.

The most recently successful network is stored first. Up to five SSIDs, passwords, enterprise usernames, and enterprise flags are persisted as one versioned NVS blob in namespace `wifi`, key `hist`. If that structure changes, update its `HIST_MAGIC` version or provide migration; old-version data is deliberately discarded. `/status` returns saved SSIDs only, never credentials.

### HTTP and browser flow

`web_portal.c` serves the SPIFFS page and these JSON endpoints:

- `GET /status`: state, SSID, IP, error, and saved SSIDs.
- `GET /scan`: deduplicated, RSSI-sorted networks with security/enterprise flags.
- `POST /connect`: URL-encoded `ssid` plus either `password`, `saved=1`, or `enterprise=1&username=...&password=...`.
- `POST /forget`: URL-encoded `ssid`.

The browser in `storage/index.html` polls `/status` every 2.5 seconds and calls `/scan` only on demand. Successful `/connect` means the asynchronous attempt was accepted, not that an IP has already been obtained; the UI learns the final result through later `/status` responses. Busy scan/connect operations map to HTTP 503.

### Connectivity and UART

`net_check.c` runs every 30 seconds and checks DNS resolution plus a nonblocking TCP connection to `www.baidu.com:80`; it does not use ICMP ping.

`uart_bus` implements UART1 receive/echo through the ESP-IDF driver event queue, using idle-timeout `UART_DATA` events to delimit frames. Its configuration is centralized in `uart_bus.h`: 115200 8N1, TX GPIO4, RX GPIO5. Console logging remains on UART0.

## Configuration constraints

- The target is ESP32-S3 with 16 MB flash and the custom `partitions.csv` layout. The layout contains factory and two OTA app slots plus a 2 MB SPIFFS partition.
- `sdkconfig.defaults` selects the custom partition table, 16 MB flash, and lwIP forwarding/NAPT. Defaults are applied when generating a new `sdkconfig`; changing them does not automatically update an existing `sdkconfig`—use `menuconfig` or regenerate configuration deliberately.
- SPIFFS uses `format_if_mount_failed = false`; a missing or corrupt web partition is a startup error rather than something to silently format away.
- AP identity/capacity, connection timeouts, retry counts, and history limits are defined in `wifi_mgr.h`.
- `.clangd` expects `build/compile_commands.json`; run an ESP-IDF build after a clean checkout to restore IDE code intelligence.
