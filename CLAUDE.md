# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Repository Overview

Two PlatformIO/Arduino projects for ESP32-based 8-zone irrigation controllers, sharing the same feature set but targeting different hardware:

- **SRV_PTGN_LOLIN32** — WEMOS LOLIN32; relays via PCF8574 I2C expanders (active-low), LittleFS filesystem
- **SRV_PTGN_LILIGO** — LILYGO ESP32 Relay-8; relays via direct GPIO pins, SPIFFS filesystem

## Build Commands

Run from within the project folder (e.g., `cd SRV_PTGN_LOLIN32`):

```sh
pio run                        # Compile firmware
pio run --target upload        # Flash firmware via USB
pio run --target uploadfs      # Flash LittleFS/SPIFFS filesystem
pio device monitor             # Open serial monitor (115200 baud)

# Custom targets (defined in scripts/custom_targets.py)
pio run -t erase_nvs           # Erase WiFi credentials in NVS only
pio run -t fresh_upload        # Erase NVS + upload firmware + upload filesystem
```

There are no automated tests; validation is done via serial monitor and the web interface.

## Architecture

Each project has three modules:

| File | Responsibility |
|------|---------------|
| `src/main.cpp` | WiFi management, AsyncWebServer routes, NTP sync, OTA, sensor reads, task scheduler tick |
| `src/RelayControl.cpp/h` | Hardware abstraction — PCF8574 I2C (LOLIN32) or direct GPIO (LILIGO); active-low logic, shadow register for I2C state |
| `src/RelaySchedule.cpp/h` | Per-relay schedule (up to 6 cycles), weekday bitmask, manual override, JSON persistence |

**Persistent storage** (LittleFS/SPIFFS):
- `/auth.json` + `/auth.json.bak` — HTTP Basic Auth credentials
- `/net.json` — optional static IP config
- `/schedule.json` — relay schedules (auto-created on first boot)

Critical files have `.bak` counterparts; the firmware attempts to restore from backup on read failure.

## Key Implementation Details

- **WiFiManager** is custom-built (no external library); on first boot (or GPIO-held-at-boot) it creates a captive portal AP.
- **Relay logic differs between boards**: LOLIN32 uses `PCF8574` write with inverted bits (active-low); LILIGO drives GPIO pins directly.
- **Weekday storage** uses a 7-bit bitmask (bit 0 = Sunday … bit 6 = Saturday).
- **NTP resync** runs every 6 hours; timezone is `Europe/Bucharest` (EET/EEST).
- **ArduinoJson version mismatch**: LOLIN32 uses v6 API (`doc["key"]`), LILIGO uses v7 API (`doc["key"].as<T>()`). Do not mix idioms when editing.
- **mDNS hostnames**: `irigarewemos.local` (LOLIN32), `irigareliligo.local` (LILIGO).
- Source code comments are in Romanian.

## Hardware Pin Reference

| Signal | LOLIN32 | LILIGO |
|--------|---------|--------|
| I2C SDA | GPIO21 | GPIO23 |
| I2C SCL | GPIO22 | GPIO27 |
| WiFi reset btn | GPIO13 (hold >3s) | GPIO14 |
| Soil moisture | GPIO34 (ADC) | — |
| RGB LED | GPIO25/26/27 | disabled |
| Relays (LILIGO direct) | — | 33,32,13,12,21,19,18,5 |

## Partition Tables

- **LOLIN32**: `partitions_ota_spiffs.csv` — 512 KB SPIFFS
- **LILIGO**: `partitions_4MB_spiffs.csv` — 640 KB SPIFFS

Both support OTA (two app slots). Do not change partition tables without recalculating offsets.
