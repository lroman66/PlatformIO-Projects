#pragma once
#include <Arduino.h>
#include <RTClib.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include "RelayControl.h"

// Per-relay schedule:
// - One startMin and durationMin per relay (shared across all weekdays)
// - A weekday mask selects which days the schedule is active
//   bit0=Sun, bit1=Mon, ... bit6=Sat
struct RelaySlot {
  bool enabled = true;       // kept for compatibility; not used (weekday mask controls active days)
  uint16_t startMin = 0;     // 0..1439
  uint16_t durationMin = 0;  // 0..1440
};

class RelaySchedule {
public:
  explicit RelaySchedule(uint8_t relayCount);
  ~RelaySchedule();

  // Slot (start+duration) is unique per relay
  void setSlot(uint8_t relay, const RelaySlot& slot);
  bool getSlot(uint8_t relay, RelaySlot& out) const;

  // Weekdays per relay
  void setDayEnabled(uint8_t relay, uint8_t dow, bool enabled);
  bool isDayEnabled(uint8_t relay, uint8_t dow) const;

  // Human-friendly label per relay (persisted in schedule JSON)
  const char* getLabel(uint8_t relay) const;
  void setLabel(uint8_t relay, const char* label);

  // Apply schedule using DS3231 time
  void apply(const DateTime& now, RelayControl& relays);

  // Compute desired relay state (based on schedule) without applying it
  bool desiredState(uint8_t relay, const DateTime& now) const;

  // SPIFFS JSON persistence
  bool loadFromSPIFFS(const char* path);
  bool saveToSPIFFS(const char* path) const;

private:
  bool isActiveNow(uint8_t relay, uint8_t dow, uint16_t nowMin) const;

  uint8_t _relayCount;
  RelaySlot* _slots;      // size relayCount
  uint8_t* _daysMask;     // size relayCount
  String* _labels;       // size relayCount
};