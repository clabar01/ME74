#pragma once

#include <Arduino.h>
#include <Adafruit_GPS.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

// Shared UART discovery/freshness policy for the P2 and legacy GPS firmware.
// Never assume that a receiver accepted a baud-change command. Keep the baud
// at which valid RMC/GGA sentences were actually received. PMTK configuration
// is best effort; receive-only wiring and non-PMTK NMEA receivers still work.
class GpsLink {
 public:
  HardwareSerial &uart;
  Adafruit_GPS &gps;
  uint32_t bytesRx = 0, parsedOk = 0, rejected = 0;
  uint32_t lastByteMs = 0, lastParseMs = 0, lastRmcMs = 0, lastGgaMs = 0;
  bool locked = false, haveRmc = false, haveGga = false, rmcFix = false;
  char rawLine[160] = "";
  double latitude = 0, longitude = 0;

  GpsLink(HardwareSerial &serial, Adafruit_GPS &parser) : uart(serial), gps(parser) {}

  void begin(int rx, int tx) {
    rxPin = rx; txPin = tx;
    uart.setRxBufferSize(2048);
    selectBaud(0, false);
  }

  uint32_t baud() const { return rates[rateIndex]; }
  bool present() const { return bytesRx && (uint32_t)(millis() - lastByteMs) <= 2000; }
  bool hasFix() const {
    return locked && haveRmc && rmcFix && present() &&
           (uint32_t)(millis() - lastRmcMs) <= 2000;
  }
  bool freshGga() const { return haveGga && (uint32_t)(millis() - lastGgaMs) <= 1500; }
  const char *state() const {
    if (!present()) return "no_data";
    if (!locked || (uint32_t)(millis() - lastParseMs) > 3000) return "bad_baud";
    if (!haveRmc || (uint32_t)(millis() - lastRmcMs) > 2000) return "no_rmc";
    return hasFix() ? "fix" : "searching";
  }
  void rescan() { selectBaud(0, true); }

  // One byte per call; call while uart.available(), then service() every loop.
  // Only complete, checksummed RMC/GGA frames reach the legacy Adafruit parser.
  bool poll(bool &isRmc) {
    isRmc = false;
    if (!uart.available()) return false;
    const char c = (char)uart.read();
    ++bytesRx; lastByteMs = millis();
    if (c == '$') { used = 0; collecting = true; }
    if (!collecting) return false;
    if (c == '\r') return false;
    if (c != '\n') {
      if ((unsigned char)c < 32 || (unsigned char)c > 126 || used >= sizeof(line) - 1) {
        collecting = false; used = 0; ++rejected;
      } else line[used++] = c;
      return false;
    }
    line[used] = '\0'; collecting = false;
    memcpy(rawLine, line, used + 1);
    const bool rmc = used > 6 && !strncmp(line + 3, "RMC,", 4);
    const bool gga = used > 6 && !strncmp(line + 3, "GGA,", 4);
    // Other NMEA sentences are deliberately ignored, not counted as failures.
    if (!rmc && !gga) return false;
    if (!validFrame(line, rmc ? 11 : 14) || !gps.parse(line)) { ++rejected; return false; }
    ++parsedOk; lastParseMs = millis();
    if (!locked) { locked = true; configStep = 0; nextConfigMs = millis(); }
    if (gga) {
      // The parser retains old values for empty fields: do not label those as
      // new altitude/quality measurements just because another GGA arrived.
      haveGga = gps.fixquality > 0 && fieldPresent(line, 6) && fieldPresent(line, 7) &&
                fieldPresent(line, 8) && fieldPresent(line, 9);
      lastGgaMs = millis();
      if (!gps.fixquality) rmcFix = false;
    }
    if (rmc) {
      haveRmc = true; lastRmcMs = millis(); isRmc = true;
      // Do not reuse the library's previous coordinate when a field is empty.
      rmcFix = gps.fix && fieldIs(line, 2, 'A') && fieldPresent(line, 1) && fieldPresent(line, 9) &&
               coordinateField(line, 3, true) && coordinateField(line, 5, false);
      if (rmcFix) {
        latitude = gps.latitude_fixed / 10000000.0;
        longitude = gps.longitude_fixed / 10000000.0;
        rmcFix = isfinite(latitude) && isfinite(longitude) &&
                 latitude >= -90 && latitude <= 90 && longitude >= -180 && longitude <= 180;
      }
    }
    return true;
  }

  void service() {
    const uint32_t now = millis();
    // Recovery works after an ESP-only reset, receiver power cycle, or a lost
    // configuration command, without blocking IMU/radio service for seconds.
    if ((!locked && (uint32_t)(now - baudSinceMs) >= 3000) ||
        (locked && (uint32_t)(now - lastParseMs) >= 6000)) {
      selectBaud((rateIndex + 1) % RATE_COUNT, true);
      return;
    }
    if (!locked || configStep >= 4 || (int32_t)(now - nextConfigMs) < 0) return;
    switch (configStep++) {
      case 0: gps.sendCommand(PMTK_SET_NMEA_OUTPUT_RMCGGA); break;
      // RMC+GGA at 5 Hz fits at 9600 (Adafruit's documented configuration).
      // The 4800 fallback stays at 1 Hz to avoid overflowing that UART rate.
      case 1: gps.sendCommand(baud() >= 9600 ? PMTK_SET_NMEA_UPDATE_5HZ : PMTK_SET_NMEA_UPDATE_1HZ); break;
      case 2: gps.sendCommand("$PMTK313,1*2E"); break;
      case 3: gps.sendCommand("$PMTK301,2*2E"); break;
    }
    nextConfigMs = now + 200;
  }

  static bool validFrame(const char *s, unsigned minCommas) {
    if (!s || strlen(s) < 10 || s[0] != '$' || s[6] != ',') return false;
    const char *star = strchr(s, '*');
    if (!star || strlen(star) != 3) return false;
    const int high = hex(star[1]), low = hex(star[2]);
    if (high < 0 || low < 0) return false;
    unsigned commas = 0; uint8_t check = 0;
    for (const char *p = s + 1; p < star; ++p) { check ^= (uint8_t)*p; commas += *p == ','; }
    return check == (uint8_t)((high << 4) | low) && commas >= minCommas;
  }

 private:
  static constexpr unsigned RATE_COUNT = 6;
  const uint32_t rates[RATE_COUNT] = {9600, 57600, 38400, 115200, 19200, 4800};
  unsigned rateIndex = 0, configStep = 4;
  int rxPin = -1, txPin = -1;
  uint32_t baudSinceMs = 0, nextConfigMs = 0;
  char line[160] = "";
  size_t used = 0;
  bool collecting = false;
  static int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  }
  static const char *fieldStart(const char *s, unsigned field) {
    for (unsigned i = 0; i < field; ++i) { s = strchr(s, ','); if (!s) return nullptr; ++s; }
    return s;
  }
  static bool fieldPresent(const char *s, unsigned field) {
    s = fieldStart(s, field);
    return s && *s && *s != ',' && *s != '*';
  }
  static bool fieldIs(const char *s, unsigned field, char expected) {
    s = fieldStart(s, field);
    return s && s[0] == expected && s[1] == ',';
  }
  static bool coordinateField(const char *s, unsigned field, bool latitudeField) {
    const char *p = fieldStart(s, field);
    if (!p) return false;
    // Older Adafruit parsers can return success while retaining a coordinate
    // whose nonempty field was malformed. Validate decimal DDMM/DDDMM here.
    unsigned digits = 0;
    while (p[digits] >= '0' && p[digits] <= '9') ++digits;
    if (digits != (latitudeField ? 4U : 5U) || p[digits] != '.') return false;
    char *end = nullptr;
    const double ddmm = strtod(p, &end);
    if (!end || *end != ',' || !isfinite(ddmm)) return false;
    const double degrees = floor(ddmm / 100), minutes = ddmm - degrees * 100;
    const double limit = latitudeField ? 90 : 180;
    if (minutes < 0 || minutes >= 60 || degrees + minutes / 60 > limit) return false;
    return latitudeField ? (fieldIs(s, field + 1, 'N') || fieldIs(s, field + 1, 'S'))
                         : (fieldIs(s, field + 1, 'E') || fieldIs(s, field + 1, 'W'));
  }
  void selectBaud(unsigned index, bool restart) {
    if (restart) uart.end();
    rateIndex = index;
    uart.begin(baud(), SERIAL_8N1, rxPin, txPin);
    baudSinceMs = millis(); locked = haveRmc = haveGga = rmcFix = false;
    configStep = 4; collecting = false; used = 0; rawLine[0] = '\0';
  }
};
