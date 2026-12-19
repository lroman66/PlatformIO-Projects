# SRV_PTGN_LILIGO — Controler Irigare

Controller de irigare cu 8 relee pentru **LILYGO ESP32 Relay-8** (ESP32-WROOM-32D).

## Structura proiectului

```
SRV_PTGN_LILIGO/
├── platformio.ini               ← configuratie PlatformIO
├── partitions_4MB_spiffs.csv    ← tabel partitii custom (2MB app + 2MB SPIFFS)
├── include/
│   ├── RelayControl.h
│   └── RelaySchedule.h
├── src/
│   ├── main.cpp                 ← firmware principal (fostul .ino)
│   ├── RelayControl.cpp
│   └── RelaySchedule.cpp
├── data/                        ← fisiere SPIFFS (schedule.json, net.json etc.)
│   └── (gol la start, generate automat pe board)
└── lib/                         ← biblioteci locale custom (gol)
```

## Hardware

| Semnal       | GPIO  |
|--------------|-------|
| Relay 1–8    | 33,32,13,12,21,19,18,5 |
| I2C SDA      | 23    |
| I2C SCL      | 27    |
| WiFi Reset   | 14 (hold >3s la boot) |
| LED Expander | PCF8574 @ I2C         |

## Dependinte (instalate automat de PlatformIO)

- `esphome/AsyncTCP-esphome`
- `esphome/ESPAsyncWebServer-esphome`
- `adafruit/RTClib`
- `adafruit/Adafruit BME280 Library`
- `adafruit/Adafruit Unified Sensor`
- `bblanchon/ArduinoJson` v7
- `bbx10/DNSServer`

Bibliotecile din core (`WiFi`, `Wire`, `SPIFFS`, `Preferences`, `ESPmDNS`, `mbedtls` etc.)
sunt incluse automat cu esp32 Arduino core.

## Build & Upload

```bash
# Instaleaza PlatformIO CLI (daca nu e instalat)
pip install platformio

# Compileaza
pio run

# Upload firmware
pio run --target upload

# Upload fisiere SPIFFS (folderul data/)
pio run --target uploadfs

# Monitor serial
pio device monitor

# Toate dintr-o singura comanda
pio run --target upload && pio run --target uploadfs && pio device monitor
```

## Accesare UI dupa boot

- **mDNS:** `http://irigareliligo.local/`
- **IP direct:** afisat in Serial Monitor la boot
- **Credentiale default:** user `admin` / parola `admin123`

## Note

- La primul boot SPIFFS este **gol** — `schedule.json` si `net.json` sunt create automat.
- Daca WiFi nu e configurat, board-ul porneste un **portal captiv AP** (SSID: `IrigareAP`).
  Conecteaza-te la el si navigheaza la `http://192.168.4.1/` pentru a configura WiFi.
- Reset WiFi: tine butonul de pe **GPIO14** mai mult de **3 secunde** la pornire.
