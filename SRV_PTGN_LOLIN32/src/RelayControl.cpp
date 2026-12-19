#include "RelayControl.h"

RelayControl::RelayControl(uint8_t addr1, bool activeLow, uint8_t relayCount, uint8_t addr2)
: _addr1(addr1), _addr2(addr2), _activeLow(activeLow), _relayCount(relayCount) {
  if (_relayCount < 1) _relayCount = 1;
  if (_relayCount > 16) _relayCount = 16;

  _shadow1 = _activeLow ? 0xFF : 0x00;
  _shadow2 = _activeLow ? 0xFF : 0x00;
}

bool RelayControl::writeByte(uint8_t addr, uint8_t v) {
  Wire.beginTransmission(addr);
  Wire.write(v);
  return (Wire.endTransmission() == 0);
}

bool RelayControl::begin() {
  bool ok1 = writeByte(_addr1, _shadow1);
  if (_relayCount <= 8) return ok1;
  if (_addr2 == 0) return false;
  bool ok2 = writeByte(_addr2, _shadow2);
  return ok1 && ok2;
}

void RelayControl::allOff() {
  _shadow1 = _activeLow ? 0xFF : 0x00;
  _shadow2 = _activeLow ? 0xFF : 0x00;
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
