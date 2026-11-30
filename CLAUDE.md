# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project overview

ESP32 firmware for the ESP32-WROOM-32E-N4 (classic ESP32, 4 MB flash, no PSRAM), built with ESP-IDF 5.4.1. The device keeps an open setup AP (`ESP32-Setup-<12-digit MAC>`) online while its STA interface connects to a user's router. A browser portal configures personal or WPA2/WPA3-Enterprise Wi-Fi, and NAPT can share the STA connection with AP clients.

The real entry point is `main/main.c`; much of `README.md` is still the inherited Hello World template. Console output uses UART0 at 115200 baud; the classic ESP32 has no native USB or USB Serial/JTAG console. On the current power-meter board, UART0 and JTAG are brought out on headers H1 (TXD0/RXD0/3V3/GND) and H2 (TDI/TCK/TMS/TDO/3V3/GND); there is no on-board USB-UART bridge.

## Build, flash, and monitor

Run these from a shell with the ESP-IDF environment exported (`IDF_PATH` and `idf.py` available):

```bash
idf.py set-target esp32     # needed for a fresh tree or target change; regenerates sdkconfig
idf.py build
idf.py -p COMx flash monitor
idf.py -p COMx monitor      # monitor only; exit with Ctrl+]
idf.py menuconfig
idf.py fullclean
```

Replace `COMx` with the actual port. Flash and log through UART0 on header H1 with an external USB-TTL adapter; there is no on-board USB bridge, and H1 has no DTR/RTS auto-reset, so hold BOOT (GPIO0) and pulse EN to enter download mode when esptool cannot reset the board itself. JTAG is available on H2 (GPIO12–15); OpenOCD needs no app-side initialization. When the board is mains-powered, connect only GND/TX/RX from the adapter, not its 3V3 pin.

`main/CMakeLists.txt` also builds a SPIFFS image from `storage/`, and `FLASH_IN_PROJECT` includes it in normal project flashing. Thus changing `storage/index.html` requires rebuilding and flashing, not just resetting the device.

### Tests and validation

There is no maintained automated test suite for the current application. `pytest_hello_world.py` is an inherited template whose tests expect `Hello world!`; it does not test this firmware and should not be treated as a passing/failing project check without rewriting it.

Validation is currently hardware-based: connect to `ESP32-Setup-<12-digit MAC>`, open `http://192.168.4.1`, scan and connect to a network, then check status updates, saved-network reconnection, and the periodic `[NET]` console probe.

## Architecture

### Startup and ownership

`app_main()` performs initialization in dependency order:

1. The RS485 bus module (`uart_bus_init`), UART2.
2. NVS, including erase/reinitialize recovery for incompatible or full NVS pages.
3. Device configuration, the HLW8112 SPI bus (`spi_bus_init`), the HLW8112 driver (`hlw8112_init`), and the periodic power-sampling task.
4. SPIFFS at `/storage`, backed by the `storage` partition.
5. Wi-Fi AP+STA, saved-history loading, automatic connection, and NAPT.
6. Time service, MQTT reporting, and the HTTP portal.
7. The periodic Internet connectivity task.

Startup failures are generally fatal through `ESP_ERROR_CHECK`; NAPT enablement is intentionally warning-only so the setup portal still works without Internet sharing.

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

`uart_bus` implements the isolated RS485 bus on UART2 through the ESP-IDF driver event queue, using idle-timeout `UART_DATA` events to delimit frames. Its configuration is centralized in `uart_bus.h`: 115200 8N1, TX GPIO17, RX GPIO16, DIR GPIO33 driven by the UART hardware's RS485 half-duplex (RTS) mode. It no longer echoes frames; received frames are queued for a future Modbus layer (`uart_bus_receive`), and `uart_bus_send` blocks until the last bit has left the shift register. RS485 is physically disabled on the default assembly because R34/R35/R56 are not fitted (the schematic note says R57; the drawn DIR resistor is R56).

`spi_bus` owns VSPI (SPI3) for the HLW8112: SCLK GPIO18, MOSI GPIO23, MISO GPIO19, CS GPIO25 (not the default VSPI CS GPIO5, because GPIO15 is JTAG TDO), mode 1 (CPOL=0, CPHA=1, per the HLW8112 SPI timing) at 500 kHz. It exposes only `spi_bus_transfer`.

`hlw8112` owns register access and raw-to-engineering conversion. It resets the chip, writes SYSCON (current PGA A/B = 8, voltage PGA = 1, ADC1/2/3 on), enables both current channels, reads the chip's conversion coefficients, and reads `PowerPA` / `PowerPB`, `RmsIA` / `RmsIB`, `RmsU`. The A and B active-power registers are independent; selecting channel A/B only affects power factor/phase/apparent power. The B channel is enabled by default even though this board leaves IBP/IBN unconnected. `power_monitor` reports channel A and reads B only for debug. Calibration constants (CT ratio, burden, PT divider, PGA correction, fine-tune factors) are centralized at the top of `hlw8112.c`. INT2 is on GPIO27 but not yet initialized. Console logging remains on UART0 (GPIO1/GPIO3).

## Configuration constraints

- The target is ESP32-WROOM-32E with 4 MB flash and the custom `partitions.csv` layout. The layout is a single `factory` app (2 MB) plus a ~1.94 MB SPIFFS partition; there are no OTA slots, so firmware updates require flashing over UART.
- `sdkconfig.defaults` selects the custom partition table, 4 MB flash, and lwIP forwarding/NAPT. Defaults are applied when generating a new `sdkconfig`; changing them does not automatically update an existing `sdkconfig`—use `menuconfig` or regenerate configuration deliberately.
- SPIFFS uses `format_if_mount_failed = false`; a missing or corrupt web partition is a startup error rather than something to silently format away.
- AP identity/capacity, connection timeouts, retry counts, and history limits are defined in `wifi_mgr.h`.
- `.clangd` expects `build/compile_commands.json`; run an ESP-IDF build after a clean checkout to restore IDE code intelligence.
