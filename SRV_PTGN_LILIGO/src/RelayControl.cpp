#include "RelayControl.h"

// I2C mode
RelayControl::RelayControl(uint8_t addr1, bool activeLow, uint8_t relayCount, uint8_t addr2)
: _gpioMode(false), _addr1(addr1), _addr2(addr2), _activeLow(activeLow), _relayCount(relayCount) {
  if (_relayCount < 1) _relayCount = 1;
  if (_relayCount > 16) _relayCount = 16;

  _shadow1 = _activeLow ? 0xFF : 0x00;
  _shadow2 = _activeLow ? 0xFF : 0x00;
}

// GPIO mode
RelayControl::RelayControl(const uint8_t* pins, uint8_t relayCount, bool activeLow)
: _gpioMode(true), _addr1(0), _addr2(0), _activeLow(activeLow), _relayCount(relayCount) {
  if (_relayCount < 1) _relayCount = 1;
  if (_relayCount > 16) _relayCount = 16;
  for (uint8_t i = 0; i < 16; i++) _pins[i] = 0;
  for (uint8_t i = 0; i < _relayCount; i++) _pins[i] = pins ? pins[i] : 0;

  // Keep shadows for get()/state reporting
  _shadow1 = _activeLow ? 0xFF : 0x00;
  _shadow2 = _activeLow ? 0xFF : 0x00;
}

bool RelayControl::writeByte(uint8_t addr, uint8_t v) {
  Wire.beginTransmission(addr);
  Wire.write(v);
  return (Wire.endTransmission() == 0);
}

bool RelayControl::begin() {
  if (_gpioMode) {
    for (uint8_t i = 0; i < _relayCount; i++) {
      if (_pins[i] == 0) continue;
      pinMode(_pins[i], OUTPUT);
    }
    allOff();
    return true;
  }

  bool ok1 = writeByte(_addr1, _shadow1);
  if (_relayCount <= 8) return ok1;
  if (_addr2 == 0) return false;
  bool ok2 = writeByte(_addr2, _shadow2);
  return ok1 && ok2;
}

void RelayControl::allOff() {
  _shadow1 = _activeLow ? 0xFF : 0x00;
  _shadow2 = _activeLow ? 0xFF : 0x00;

  if (_gpioMode) {
    for (uint8_t i = 0; i < _relayCount; i++) {
      if (_pins[i] == 0) continue;
      // OFF state
      digitalWrite(_pins[i], _activeLow ? HIGH : LOW);
    }
    return;
  }

  writeByte(_addr1, _shadow1);
  if (_relayCount > 8 && _addr2 != 0) writeByte(_addr2, _shadow2);
}

bool RelayControl::get(uint8_t relayIndex) const {
  if (relayIndex >= _relayCount) return false;

  if (relayIndex < 8) {
    bool bitIs1 = (_shadow1 & (1 << relayIndex)) != 0;
    return _activeLow ? (!bitIs1) : bitIs1;
  }

  uint8_t b = relayIndex - 8;
  bool bitIs1 = (_shadow2 & (1 << b)) != 0;
  return _activeLow ? (!bitIs1) : bitIs1;
}

void RelayControl::set(uint8_t relayIndex, bool on) {
  if (relayIndex >= _relayCount) return;

  if (_gpioMode) {
    const uint8_t pin = _pins[relayIndex];
    if (pin == 0) return;

    // Maintain shadow bits (same semantics as I2C mode)
    if (relayIndex < 8) {
      uint8_t mask = (1 << relayIndex);
      if (_activeLow) {
        if (on) _shadow1 &= ~mask; else _shadow1 |= mask;
      } else {
        if (on) _shadow1 |= mask; else _shadow1 &= ~mask;
      }
    } else {
      uint8_t b = relayIndex - 8;
      uint8_t mask = (1 << b);
      if (_activeLow) {
        if (on) _shadow2 &= ~mask; else _shadow2 |= mask;
      } else {
        if (on) _shadow2 |= mask; else _shadow2 &= ~mask;
      }
    }

    digitalWrite(pin, _activeLow ? (on ? LOW : HIGH) : (on ? HIGH : LOW));
    return;
  }

  if (relayIndex < 8) {
    uint8_t mask = (1 << relayIndex);
    if (_activeLow) {
      if (on) _shadow1 &= ~mask; else _shadow1 |= mask;
    } else {
      if (on) _shadow1 |= mask; else _shadow1 &= ~mask;
    }
    writeByte(_addr1, _shadow1);
    return;
  }

  if (_addr2 == 0) return;
  uint8_t b = relayIndex - 8;
  uint8_t mask = (1 << b);
  if (_activeLow) {
    if (on) _shadow2 &= ~mask; else _shadow2 |= mask;
  } else {
    if (on) _shadow2 |= mask; else _shadow2 &= ~mask;
  }
  writeByte(_addr2, _shadow2);
}
