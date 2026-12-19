#pragma once
#include <Arduino.h>
#include <Wire.h>

// Control relee utilizand I2C.
// Supports:
// - 8 relays on one PCF8574/PCF8574A (addr1)
// - up to 16 relays on two expanders (addr1 + addr2) if relayCount > 8
class RelayControl {
public:
  RelayControl(uint8_t addr1, bool activeLow, uint8_t relayCount = 8, uint8_t addr2 = 0);

  bool begin();
  void allOff();

  void set(uint8_t relayIndex, bool on);
  bool get(uint8_t relayIndex) const;

  uint8_t count() const { return _relayCount; }

private:
  bool writeByte(uint8_t addr, uint8_t v);

  uint8_t _addr1;
  uint8_t _addr2;
  bool _activeLow;
  uint8_t _relayCount;

  uint8_t _shadow1;
  uint8_t _shadow2;
};
