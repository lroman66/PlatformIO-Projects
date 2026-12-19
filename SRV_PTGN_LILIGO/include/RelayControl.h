#pragma once
#include <Arduino.h>
#include <Wire.h>

// RelayControl
// - I2C mode: control relays via PCF8574/PCF8574A over I2C
// - GPIO mode: control embedded relays directly via ESP32 GPIO pins
//
// I2C mode supports:
//   - 8 relays on one PCF8574/PCF8574A (addr1)
//   - up to 16 relays on two expanders (addr1 + addr2) if relayCount > 8
class RelayControl {
public:
  // I2C expander mode (PCF8574)
  RelayControl(uint8_t addr1, bool activeLow, uint8_t relayCount = 8, uint8_t addr2 = 0);

  // GPIO mode (embedded relays): provide an array of GPIO pins, one per relay.
  // Set activeLow=true if your relay turns ON when GPIO is LOW.
  RelayControl(const uint8_t* pins, uint8_t relayCount, bool activeLow = false);

  bool begin();
  void allOff();

  void set(uint8_t relayIndex, bool on);
  bool get(uint8_t relayIndex) const;

  uint8_t count() const { return _relayCount; }

private:
  bool writeByte(uint8_t addr, uint8_t v);

  bool _gpioMode = false;
  uint8_t _pins[16] = {0};

  uint8_t _addr1;
  uint8_t _addr2;
  bool _activeLow;
  uint8_t _relayCount;

  uint8_t _shadow1;
  uint8_t _shadow2;
};
