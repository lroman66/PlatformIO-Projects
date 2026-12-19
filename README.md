# PlatformIO Projects

ESP32-based 8-zone irrigation controllers with async web server, OTA updates, and RTC scheduling.

## Projects

### [SRV_PTGN_LOLIN32](./SRV_PTGN_LOLIN32)
Irrigation controller for **WEMOS LOLIN32**. Relays driven via two PCF8574 I2C expanders (active-low), capacitive soil moisture sensor, RGB LED status indicator.

- **mDNS:** `http://irigarewemos.local/`
- **WiFi reset:** hold GPIO13 > 3s at boot
- **AP credentials:** `IRIGAREWEMOS` / `Config123!`

### [SRV_PTGN_LILIGO](./SRV_PTGN_LILIGO)
Irrigation controller for **LILYGO ESP32 Relay-8**. Relays driven directly via GPIO pins, same feature set as LOLIN32.

- **mDNS:** `http://irigareliligo.local/`
- **WiFi reset:** hold GPIO14 > 3s at boot
- **AP credentials:** `IrigareAP` (no password)

## Common Features

- AsyncWebServer on port 80 with HTTP Basic Auth (default: `admin` / `admin123`)
- Custom WiFiManager with captive portal — no external library
- OTA firmware update via `/ota` and `/update`
- DS3231 RTC with NTP resync every 6h (Europe/Bucharest)
- Per-relay scheduling: up to 6 cycles, weekday bitmask, manual override
- BME280 temperature / humidity / pressure monitoring
- Persistent config in LittleFS/SPIFFS (`auth.json`, `net.json`, `schedule.json`)

## Build

```bash
cd SRV_PTGN_LOLIN32   # or SRV_PTGN_LILIGO

pio run                        # compile
pio run --target upload        # flash firmware
pio run --target uploadfs      # flash filesystem
pio device monitor             # serial monitor (115200 baud)

pio run -t erase_nvs           # erase WiFi credentials
pio run -t fresh_upload        # full reset + flash firmware + flash filesystem
```

## License

Copyright 2026 Lucientiu Roman — All rights reserved.
