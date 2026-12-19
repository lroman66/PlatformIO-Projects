#pragma once
#include <Arduino.h>
#include <Wire.h>

// Control relee via I2C (PCF8574) sau GPIO direct.
// I2C: pana la 16 relee pe doua expandere (addr1 + addr2).
// GPIO: pana la 16 relee pe pini digitali directi.
class RelayControl {
public:
  // I2C mode
  RelayControl(uint8_t addr1, bool activeLow, uint8_t relayCount = 8, uint8_t addr2 = 0);
  // GPIO mode
  RelayControl(const uint8_t* pins, uint8_t relayCount, bool activeLow);

  bool begin();
  void allOff();

  void set(uint8_t relayIndex, bool on);
  bool get(uint8_t relayIndex) const;

  uint8_t count() const { return _relayCount; }

private:
  bool writeByte(uint8_t addr, uint8_t v);

  bool    _gpioMode;
  uint8_t _addr1;
  uint8_t _addr2;
  bool    _activeLow;
  uint8_t _relayCount;
  uint8_t _pins[16];

  uint8_t _shadow1;
  uint8_t _shadow2;
};
