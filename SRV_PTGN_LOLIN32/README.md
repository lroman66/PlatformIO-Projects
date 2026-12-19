# SRV_PTGN_LOLIN32

**Controller de irigații cu 8 zone** bazat pe ESP32 WEMOS LOLIN32 și module releu PCF8574 I2C.

---

## Hardware

| Componentă | Detalii |
|---|---|
| MCU | ESP32 WEMOS LOLIN32 |
| Expander releu | PCF8574 @ `0x27` — 8 relee active-low |
| Expander LED-uri status | PCF8574 @ `0x20` — 8 LED-uri (active-low, catod la PCF8574) |
| RTC | DS3231 (I2C) |
| Senzor mediu | BME280 — temp/umiditate/presiune (I2C, adresă 0x76/0x77) |
| Senzor sol | Senzor capacitiv de umiditate sol (analog, GPIO34) |
| LED RGB | GPIO25 (R→B fizic), GPIO26 (G→B fizic), GPIO27 (B) |
| Buton reset WiFi | GPIO13 — ținut apăsat >3 s la boot → șterge credențiale |

**Pini I2C:** SDA = GPIO21, SCL = GPIO22

---

## Funcționalități

- **AsyncWebServer** pe portul 80 cu autentificare HTTP Basic
- **WiFiManager** propriu (fără bibliotecă externă): portal captiv AP la prima pornire sau după reset
- **OTA firmware** via `/ota` (GET) și `/update` (POST)
- **DS3231 RTC** + resincronizare NTP periodică (la 6h) — timezone Europe/Bucharest
- **8 relee I2C** (PCF8574) cu programare independentă pe zile ale săptămânii
- **Override manual** per releu, persistent în SPIFFS
- **BME280** temp/umiditate/presiune atmosferică
- **Senzor umiditate sol** capacitiv (analogic)
- **mDNS** — accesibil la `http://irigarewemos.local/`
- **LED RGB** — albastru clipitor = conectare, verde = conectat, stins = eroare
- **IP static** configurabil din UI (salvat în `/net.json`)
- **Task FreeRTOS** de reconectare WiFi în background

---

## Structură proiect

```
SRV_PTGN_LOLIN32/
├── platformio.ini          ← configurație PlatformIO
├── src/
│   ├── main.cpp            ← fișierul principal (fost .ino)
│   ├── RelayControl.h/cpp  ← driver PCF8574 pentru relee
│   └── RelaySchedule.h/cpp ← programare relee (SPIFFS JSON)
├── data/                   ← fișiere urcate în SPIFFS (opțional)
│   └── (schedule.json se generează automat la primul boot)
└── .gitignore
```

---

## Dependențe (gestionate automat de PlatformIO)

| Bibliotecă | Versiune | Scop |
|---|---|---|
| ESPAsyncWebServer-esphome | ^3.3.0 | Server web async |
| AsyncTCP-esphome | ^2.1.4 | TCP async (dependință) |
| RTClib | ^2.1.4 | DS3231 RTC |
| Adafruit BME280 Library | ^2.2.4 | Senzor mediu |
| Adafruit Unified Sensor | ^1.1.14 | Dependință Adafruit |
| ArduinoJson | ^6.21.5 | Serializare JSON / SPIFFS |

Toate celelalte biblioteci (`Wire`, `SPIFFS`, `Preferences`, `DNSServer`, `ESPmDNS`, `Update`, `Ticker`, `mbedtls`) sunt **incluse în ESP32 Arduino core** și nu necesită instalare separată.

---

## Build & Flash

```bash
# Compilare
pio run

# Flash firmware
pio run --target upload

# Flash SPIFFS (dacă ai fișiere în data/)
pio run --target uploadfs

# Monitor serial
pio device monitor
```

---

## Configurare inițială

1. La primul boot (sau după reset GPIO13), ESP32 pornește ca AP: **`IRIGAREWEMOS`** / parola `Config123!`
2. Conectează-te la AP și navighează la `http://192.168.4.1/`
3. Introdu SSID + parolă WiFi → ESP32 se reconectează ca client
4. Accesează UI-ul la `http://<IP>/` sau `http://irigarewemos.local/`
5. Credențiale implicite: **admin** / **admin123** (schimbă din secțiunea Administrare)
