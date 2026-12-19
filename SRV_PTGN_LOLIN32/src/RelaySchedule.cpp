#include "RelaySchedule.h"

static inline uint16_t hhmmToMin(uint8_t hh, uint8_t mm) {
  return (uint16_t)(hh * 60 + mm);
}

static inline uint8_t prevDow(uint8_t dow) {
  return (dow == 0) ? 6 : (dow - 1);
}

// ─── Constructor / Destructor ────────────────────────────────────────────────

RelaySchedule::RelaySchedule(uint8_t relayCount)
  : _relayCount(relayCount) {
  if (_relayCount < 1)  _relayCount = 1;
  if (_relayCount > 16) _relayCount = 16;

  _slots      = new RelaySlot[_relayCount * MAX_CYCLES]();
  _slotCount  = new uint8_t[_relayCount]();
  _daysMask   = new uint8_t[_relayCount]();
  _labels     = new String[_relayCount];

  for (uint8_t i = 0; i < _relayCount; i++) {
    _slotCount[i] = 0;
    _daysMask[i]  = 0;
    _labels[i]    = String("RELEU ") + String(i + 1);
  }
}

RelaySchedule::~RelaySchedule() {
  delete[] _slots;
  delete[] _slotCount;
  delete[] _daysMask;
  delete[] _labels;
}

// ─── Cycle management ────────────────────────────────────────────────────────

uint8_t RelaySchedule::getCycleCount(uint8_t relay) const {
  if (relay >= _relayCount) return 0;
  return _slotCount[relay];
}

bool RelaySchedule::getCycle(uint8_t relay, uint8_t cycleIdx, RelaySlot& out) const {
  if (relay >= _relayCount || cycleIdx >= _slotCount[relay]) return false;
  out = _slots[relay * MAX_CYCLES + cycleIdx];
  return true;
}

bool RelaySchedule::addCycle(uint8_t relay, const RelaySlot& slot) {
  if (relay >= _relayCount) return false;
  if (_slotCount[relay] >= MAX_CYCLES) return false;
  RelaySlot s = slot;
  if (s.startMin    > 1439) s.startMin    = 1439;
  if (s.durationMin > 1440) s.durationMin = 1440;
  _slots[relay * MAX_CYCLES + _slotCount[relay]] = s;
  _slotCount[relay]++;
  return true;
}

bool RelaySchedule::setCycle(uint8_t relay, uint8_t cycleIdx, const RelaySlot& slot) {
  if (relay >= _relayCount || cycleIdx >= _slotCount[relay]) return false;
  RelaySlot s = slot;
  if (s.startMin    > 1439) s.startMin    = 1439;
  if (s.durationMin > 1440) s.durationMin = 1440;
  _slots[relay * MAX_CYCLES + cycleIdx] = s;
  return true;
}

bool RelaySchedule::removeCycle(uint8_t relay, uint8_t cycleIdx) {
  if (relay >= _relayCount || cycleIdx >= _slotCount[relay]) return false;
  // Shift remaining cycles down
  uint8_t base = relay * MAX_CYCLES;
  for (uint8_t i = cycleIdx; i + 1 < _slotCount[relay]; i++) {
    _slots[base + i] = _slots[base + i + 1];
  }
  _slotCount[relay]--;
  return true;
}

void RelaySchedule::clearCycles(uint8_t relay) {
  if (relay >= _relayCount) return;
  _slotCount[relay] = 0;
}

// ─── Weekday mask ────────────────────────────────────────────────────────────

void RelaySchedule::setDayEnabled(uint8_t relay, uint8_t dow, bool enabled) {
  if (relay >= _relayCount || dow >= 7) return;
  uint8_t mask = (1u << dow);
  if (enabled) _daysMask[relay] |=  mask;
  else         _daysMask[relay] &= (uint8_t)~mask;
}

bool RelaySchedule::isDayEnabled(uint8_t relay, uint8_t dow) const {
  if (relay >= _relayCount || dow >= 7) return false;
  return (_daysMask[relay] & (1u << dow)) != 0;
}

// ─── Label ───────────────────────────────────────────────────────────────────

const char* RelaySchedule::getLabel(uint8_t relay) const {
  if (relay >= _relayCount) return "";
  return _labels[relay].c_str();
}

void RelaySchedule::setLabel(uint8_t relay, const char* label) {
  if (relay >= _relayCount) return;
  String s = String(label ? label : "");
  s.trim();
  if (s.length() > 24) s = s.substring(0, 24);
  _labels[relay] = (s.length() == 0)
    ? (String("RELEU ") + String(relay + 1))
    : s;
}

// ─── Schedule evaluation ─────────────────────────────────────────────────────

// Determines whether a single cycle is active right now.
// Wrapping rule: if the cycle spans midnight, the early-morning portion on
// the next day (dow) is active only when BOTH the current day AND the
// previous day (where the cycle started) are enabled.
bool RelaySchedule::isCycleActiveNow(const RelaySlot& s, uint8_t relay,
                                     uint8_t dow, uint16_t nowMin) const {
  if (s.durationMin == 0) return false;

  uint16_t start = s.startMin;
  uint16_t dur   = s.durationMin;

  if (dur >= 1440) {
    return isDayEnabled(relay, dow);
  }

  bool     wraps = (start + dur) >= 1440;
  uint16_t end   = (uint16_t)((start + dur) % 1440);

  if (!wraps) {
    if (!isDayEnabled(relay, dow)) return false;
    return (nowMin >= start && nowMin < end);
  }

  // Cycle wraps past midnight
  if (nowMin >= start) {
    // Still on the start day — that day must be enabled
    if (!isDayEnabled(relay, dow)) return false;
    return true;
  } else {
    // Early morning on the next calendar day:
    // Both the current day AND the previous day (start day) must be enabled.
    if (!isDayEnabled(relay, dow))           return false;
    if (!isDayEnabled(relay, prevDow(dow)))  return false;
    return (nowMin < end);
  }
}

bool RelaySchedule::desiredState(uint8_t relay, const DateTime& now) const {
  if (relay >= _relayCount) return false;
  uint8_t  dow    = now.dayOfTheWeek();
  uint16_t nowMin = hhmmToMin(now.hour(), now.minute());
  for (uint8_t c = 0; c < _slotCount[relay]; c++) {
    if (isCycleActiveNow(_slots[relay * MAX_CYCLES + c], relay, dow, nowMin))
      return true;
  }
  return false;
}

void RelaySchedule::apply(const DateTime& now, RelayControl& relays) {
  uint8_t  dow    = now.dayOfTheWeek();
  uint16_t nowMin = hhmmToMin(now.hour(), now.minute());
  uint8_t  n      = relays.count();
  for (uint8_t r = 0; r < n; r++) {
    bool on = false;
    for (uint8_t c = 0; c < _slotCount[r] && !on; c++) {
      on = isCycleActiveNow(_slots[r * MAX_CYCLES + c], r, dow, nowMin);
    }
    if (relays.get(r) != on) relays.set(r, on);
  }
}

// ─── LittleFS persistence (with backup) ──────────────────────────────────────

// Try to parse a single JSON file into the schedule arrays.
// Returns true only if the file exists, opens, deserialises, and contains a
// valid "relays" array.
bool RelaySchedule::_loadOneFile(const char* path) {
  if (!LittleFS.exists(path)) return false;
  File f = LittleFS.open(path, "r");
  if (!f) return false;

  const size_t fsz    = f.size();
  if (fsz == 0) { f.close(); return false; }
  // ArduinoJson v6: parsed tree is 2-4x larger than raw JSON text.
  // Use the same 16KB as the write function to guarantee enough room.
  DynamicJsonDocument doc(16384);
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) {
    Serial.printf("[Schedule] JSON parse error in %s: %s (file %u bytes)\n",
                  path, err.c_str(), fsz);
    return false;
  }

  JsonArray relays = doc["relays"].as<JsonArray>();
  if (relays.isNull()) return false;

  for (JsonObject ro : relays) {
    uint8_t r = ro["id"] | 0;
    if (r >= _relayCount) continue;

    // Label
    if (ro.containsKey("label")) {
      const char* lbl = ro["label"].as<const char*>();
      if (lbl && *lbl) {
        setLabel(r, lbl);
      }
    }

    // Days mask
    _daysMask[r] = 0;
    JsonArray days = ro["days"].as<JsonArray>();
    if (!days.isNull()) {
      for (uint8_t d = 0; d < 7 && d < days.size(); d++) {
        setDayEnabled(r, d, (bool)(days[d] | false));
      }
    } else {
      uint8_t mask = (uint8_t)(ro["daysMask"] | 0);
      _daysMask[r] = mask & 0x7F;
    }

    // Cycles — new format
    clearCycles(r);
    JsonArray cycles = ro["cycles"].as<JsonArray>();
    if (!cycles.isNull()) {
      for (JsonObject co : cycles) {
        RelaySlot s;
        s.startMin    = (uint16_t)(co["startMin"]    | 0);
        s.durationMin = (uint16_t)(co["durationMin"] | 0);
        if (s.durationMin > 0) addCycle(r, s);
      }
    } else {
      // Backward compatibility: single slot at relay level
      uint16_t sm  = (uint16_t)(ro["startMin"]    | 0);
      uint16_t dur = (uint16_t)(ro["durationMin"] | 0);
      if (dur > 0) {
        RelaySlot s; s.startMin = sm; s.durationMin = dur;
        addCycle(r, s);
      }
    }
  }
  return true;
}

// Write JSON to a single file. Returns true on success.
// Safety: JSON is serialised to a RAM buffer FIRST so the file is never
// truncated unless we already have valid data to write.
static bool _writeScheduleFile(const char* path, const String* labels,
                               const uint8_t* daysMask, const RelaySlot* slots,
                               const uint8_t* slotCount, uint8_t relayCount) {
  // 1. Build JSON document in memory
  DynamicJsonDocument doc(16384);
  JsonArray relays = doc.createNestedArray("relays");

  for (uint8_t r = 0; r < relayCount; r++) {
    JsonObject ro = relays.createNestedObject();
    ro["id"]    = r;
    ro["label"] = labels[r];

    JsonArray days = ro.createNestedArray("days");
    for (uint8_t d = 0; d < 7; d++) {
      days.add((daysMask[r] & (1u << d)) != 0);
    }

    JsonArray cycles = ro.createNestedArray("cycles");
    for (uint8_t c = 0; c < slotCount[r]; c++) {
      JsonObject co     = cycles.createNestedObject();
      co["startMin"]    = slots[r * MAX_CYCLES + c].startMin;
      co["durationMin"] = slots[r * MAX_CYCLES + c].durationMin;
    }
  }

  // 2. Serialise to String — if this fails, the file on disk is untouched
  String json;
  json.reserve(measureJson(doc) + 1);
  if (serializeJson(doc, json) == 0) return false;

  // 3. Only NOW open the file (truncates) and write the complete buffer
  File f = LittleFS.open(path, "w");
  if (!f) return false;
  size_t written = f.print(json);
  f.flush();
  f.close();
  return (written == json.length());
}

bool RelaySchedule::loadFromSPIFFS(const char* path) {
  // Try primary file first; fall back to backup.
  if (_loadOneFile(path)) return true;

  String bak = String(path) + ".bak";
  Serial.printf("[Schedule] Primary %s failed, trying backup %s\n", path, bak.c_str());
  if (_loadOneFile(bak.c_str())) {
    Serial.println("[Schedule] Restored from backup — re-saving primary...");
    // Re-save so the primary file is repaired immediately.
    // If this fails it is not fatal — the backup is still intact.
    _writeScheduleFile(path, _labels, _daysMask, _slots, _slotCount, _relayCount);
    return true;
  }
  return false;
}

bool RelaySchedule::saveToSPIFFS(const char* path) const {
  // 1. Write backup first — if power is lost during primary write, backup is safe.
  String bak = String(path) + ".bak";
  _writeScheduleFile(bak.c_str(), _labels, _daysMask, _slots, _slotCount, _relayCount);

  // 2. Write primary file.
  bool ok = _writeScheduleFile(path, _labels, _daysMask, _slots, _slotCount, _relayCount);
  if (!ok) Serial.printf("[Schedule] WARN: failed to write %s\n", path);
  return ok;
}
