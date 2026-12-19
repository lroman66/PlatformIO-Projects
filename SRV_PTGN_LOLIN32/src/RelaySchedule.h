#pragma once
#include <Arduino.h>
#include <RTClib.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include "RelayControl.h"

static const uint8_t MAX_CYCLES = 6;

// One operation cycle: start time + duration (shared across all active weekdays of a relay)
struct RelaySlot {
  uint16_t startMin    = 0;  // 0..1439
  uint16_t durationMin = 0;  // 1..1440 (0 = disabled)
};

class RelaySchedule {
public:
  explicit RelaySchedule(uint8_t relayCount);
  ~RelaySchedule();

  // --- Cycle management (up to MAX_CYCLES per relay) ---
  uint8_t  getCycleCount(uint8_t relay) const;
  bool     getCycle(uint8_t relay, uint8_t cycleIdx, RelaySlot& out) const;
  bool     addCycle(uint8_t relay, const RelaySlot& slot);          // returns false if full
  bool     setCycle(uint8_t relay, uint8_t cycleIdx, const RelaySlot& slot);
  bool     removeCycle(uint8_t relay, uint8_t cycleIdx);
  void     clearCycles(uint8_t relay);

  // --- Weekday mask (bit0=Sun, bit1=Mon, ... bit6=Sat) ---
  void setDayEnabled(uint8_t relay, uint8_t dow, bool enabled);
  bool isDayEnabled(uint8_t relay, uint8_t dow) const;

  // --- Label ---
  const char* getLabel(uint8_t relay) const;
  void        setLabel(uint8_t relay, const char* label);

  // --- Schedule evaluation ---
  void apply(const DateTime& now, RelayControl& relays);
  bool desiredState(uint8_t relay, const DateTime& now) const;

  // --- SPIFFS persistence ---
  bool loadFromSPIFFS(const char* path);
  bool saveToSPIFFS(const char* path) const;

private:
  bool isCycleActiveNow(const RelaySlot& s, uint8_t relay,
                        uint8_t dow, uint16_t nowMin) const;
  bool _loadOneFile(const char* path);

  uint8_t   _relayCount;
  // Flat array [relay * MAX_CYCLES + cycleIdx], size = _relayCount * MAX_CYCLES
  RelaySlot* _slots;
  uint8_t*   _slotCount;  // number of active cycles per relay
  uint8_t*   _daysMask;   // per relay
  String*    _labels;     // per relay
};
