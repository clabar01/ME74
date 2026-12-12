// =============================================================================
// ME74 Prototype 2: DRONE LOGGER firmware (XIAO ESP32-S3)
// =============================================================================
//
// Runs on the payload board on each drone, on battery, with no laptop attached.
// It saves everything to the board's own flash memory (LittleFS):
//   - signal strength (RSSI) of every node beacon it hears   12034,RSSI,A,D1,-67,9.5
//   - IMU at 50 Hz (same 15 fields as the old LOG line)      12052,IMU,D1,t_us,ax,...
//   - GPS at the receiver's rate (requests 5 Hz when supported), with UTC date/time
// Each line starts with millis(). BOOT press/release starts a new file
// (/t001.csv, /t002.csv, ...); the next press/release flushes and closes it.
// Power-up on battery or USB stays idle. That's the format the dashboard reads.
//
// It transmits peer-ranging beacons at about 5 Hz. It also radios a short
// report twice a second, so a node plugged into the
// laptop can show the flight live (optional).
//
// Flash with PlatformIO:  pio run -e drone1 -t upload   (drone2 for the other one)
// The first upload also needs the bigger storage partition (already set in
// platformio.ini). Uploading erases nothing else, but changing partitions
// wipes old logs, so download them first.
//
// ---------------------------------------------------------------- Wiring ----
// Same pins as ME74_combined:
//   LoRa RFM95:  SCK -> D8   MISO -> D9   MOSI -> D10   CS -> D3   RST -> D2   G0 -> D1
//   GPS:         GPS TX -> D7 (RX)   GPS RX -> D6 (TX)      (optional)
//   IMU:         SDA -> D4   SCL -> D5
//   All:         VIN/VCC -> 3V3, GND -> GND
//
// ------------------------------------------------------- How to use it ----
//  1. Support the moving node level at the anchors' antenna height and power it
//     from its battery. Press and release BOOT to start recording. Keep it still
//     while the IMU calibrates; wait for the regular logging blink before moving.
//     LED: off = idle, slow blink = logging, fast = recording calibration or fault.
//  2. Walk the straight path on the selected side of the anchor line.
//  3. Press/release BOOT to stop, wait for the LED to go off, then connect USB.
//     Battery may stay connected. USB attach/detach does not start a new file.
//     Do not hold BOOT while powering up/resetting: that enters the chip bootloader.
//     Dashboard: "Read log from drone" (sends "dump"). Verify the saved download
//     before using "Erase logs on drone".
//
// USB commands (115200, one per line):
//   status        what's running, file, free space
//   list          the saved files
//   dump [N]      print file N (default: the newest), then a line "END"
//   erase N       delete file N        eraseall    delete every file
//   start / stop  start a new file / stop logging
//   imu           toggle a live IMU printout       0 = recalibrate the IMU
// =============================================================================

#include <Arduino.h>
#include <esp_random.h>
#include <esp_partition.h>
#include <SPI.h>
#include <RH_RF95.h>
#include "../../common/radio_protocol.h"
#include "../../common/transfer_checksum.h"
#include "../../common/storage_safety.h"
#include "../../common/recording_button.h"
#include <Wire.h>
#include <Adafruit_ICM20X.h>
#include <Adafruit_ICM20948.h>
#include <Adafruit_Sensor.h>
#include <Adafruit_GPS.h>
#include "../../common/gps_link.h"
#include <LittleFS.h>
#include <stdarg.h>
#include <math.h>
#include <vector>
#include <atomic>

#ifndef DRONE_NUM
#define DRONE_NUM 1          // set by the PlatformIO environment (drone1 / drone2)
#endif
const uint8_t RADIO_ADDR = 100 + DRONE_NUM;   // nodes are 1..4, drones 101, 102
static_assert(DRONE_NUM == 1 || DRONE_NUM == 2, "DRONE_NUM must be 1 or 2; flash different IDs on the moving nodes");
char DRONE_ID[4];                              // "D1" / "D2", filled in setup()

#define IMUOUT Serial
#define LED_PIN 21           // XIAO ESP32-S3 user LED, on when LOW
#define BOOT_BUTTON_PIN 0    // Press after startup; holding during reset enters ROM download mode

bool storageIsBlank() {
  const esp_partition_t *partition = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "spiffs");
  if (!partition || partition->encrypted) return false;
  return p2storage::allErased(partition->size, [partition](size_t offset, uint8_t *data, size_t count) {
    if (offset % 32768 == 0) delay(1); // yield while scanning first-use flash
    return esp_partition_read_raw(partition, offset, data, count) == ESP_OK;
  });
}

// =============================================================================
// LOG: lines are collected in RAM and written to flash by a separate task on the
// other CPU core to reduce sensor-loop stalls. ESP32 flash/cache operations can
// still delay either core; dropped-line and IMU gap counters disclose the loss.
// =============================================================================
namespace logbuf {

const size_t BUF = 16384;
char bufA[BUF], bufB[BUF];
char *fill = bufA;
size_t fillLen = 0;
char *pendBuf = nullptr;
size_t pendLen = 0;
// Release/acquire on writerBusy publishes the buffer and completed file writes
// across the two ESP32 cores. volatile alone does not synchronize C++ threads.
std::atomic<bool> writerBusy{false};
std::atomic<bool> writeFailed{false};
TaskHandle_t writerTask = nullptr;
File file;
bool active = false;
int fileNum = 0;
std::atomic<uint32_t> bytesWritten{0};
uint32_t linesDropped = 0;
unsigned long lastSwap = 0, lastSpaceCheck = 0;
unsigned long lastHealth = 0;
bool memoryFull = false;
bool mounted = false;

void writerLoop(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (!writerBusy.load(std::memory_order_acquire)) continue;
    if (file && pendLen) {
      const size_t written = file.write((const uint8_t *)pendBuf, pendLen);
      file.flush();                       // reduce loss; flash latency/power failure still matter
      bytesWritten.fetch_add(written);
      if (written != pendLen) writeFailed = true;
    }
    writerBusy = false;
  }
}

bool swapBuffers() {
  if (writerBusy || !writerTask || !fillLen || writeFailed) return false;
  pendBuf = fill;
  pendLen = fillLen;
  fill = (fill == bufA) ? bufB : bufA;
  fillLen = 0;
  writerBusy = true;
  lastSwap = millis();
  xTaskNotifyGive(writerTask);
  return true;
}

void append(const char *s, size_t n) {
  if (!active) return;
  if (n > BUF || writeFailed) { linesDropped++; return; }
  if (fillLen + n > BUF && !swapBuffers()) { linesDropped++; return; }
  memcpy(fill + fillLen, s, n);
  fillLen += n;
  if (fillLen > BUF * 3 / 4) swapBuffers();
}

// One log line: "<millis>,<text>\n"
void linef(const char *fmt, ...) {
  if (!active) return;
  char line[256];
  int n = snprintf(line, sizeof(line), "%lu,", (unsigned long)millis());
  va_list ap;
  va_start(ap, fmt);
  const int formatted = vsnprintf(line + n, sizeof(line) - n - 1, fmt, ap);
  va_end(ap);
  // A truncated CSV row can look like a real (but wrong) reading. Discard the
  // entire row and count it, including the printf formatter's error case.
  if (formatted < 0 || formatted >= (int)sizeof(line) - n - 1) { linesDropped++; return; }
  n += formatted;
  line[n++] = '\n';
  append(line, n);
}

void waitIdle() { while (writerBusy) delay(1); }

int newestFile() {
  int best = 0;
  File root = LittleFS.open("/");
  for (File f = root.openNextFile(); f; f = root.openNextFile()) {
    int n = 0;
    if (sscanf(f.name(), "t%d.csv", &n) == 1 || sscanf(f.name(), "/t%d.csv", &n) == 1) best = max(best, n);
  }
  return best;
}
String pathOf(int n) { char p[16]; snprintf(p, sizeof(p), "/t%03d.csv", n); return String(p); }
size_t freeBytes() { return mounted ? LittleFS.totalBytes() - LittleFS.usedBytes() : 0; }

bool start() {
  if (active) return true;
  if (!mounted || !writerTask) { Serial.println("# Logging unavailable: filesystem or writer task failed; use status"); return false; }
  if (writeFailed) { Serial.println("# Previous write failed: download logs, check storage, then reboot"); return false; }
  if (freeBytes() < 64 * 1024) { memoryFull = true; Serial.println("# Memory full: download the logs, then eraseall"); return false; }
  fileNum = newestFile() + 1;
  file = LittleFS.open(pathOf(fileNum), "w");
  if (!file) { Serial.println("# Could not create a log file"); return false; }
  fill = bufA; fillLen = 0; bytesWritten = 0; linesDropped = 0; memoryFull = false;
  active = true;
  lastSwap = millis();
  lastHealth = lastSwap;
  char hdr[80];
  int hn = snprintf(hdr, sizeof(hdr), "# ME74 P2 drone logger %s, file t%03d\n", DRONE_ID, fileNum);
  append(hdr, hn);
  linef("LOG_START,%s,p2-peer-v5", DRONE_ID);
  Serial.printf("# Logging to %s\n", pathOf(fileNum).c_str());
  return true;
}

void stop() {
  if (!active) return;
  waitIdle();
  linef("LOG_END,%s,dropped_lines=%lu", DRONE_ID, (unsigned long)linesDropped);
  swapBuffers(); waitIdle();
  active = false;
  file.close();
  Serial.printf("# Stopped. t%03d is %lu bytes (%lu lines dropped)%s\n", fileNum, (unsigned long)bytesWritten.load(), (unsigned long)linesDropped, writeFailed ? " WRITE FAILED: log incomplete" : "");
}

void setup() {
  // Never erase an existing experiment automatically after a mount failure.
  mounted = LittleFS.begin(false);
  // Preserve the original power-on workflow on genuinely new boards, without
  // treating a damaged or unreadable filesystem as disposable.
  if (!mounted && storageIsBlank()) {
    if (LittleFS.format()) mounted = LittleFS.begin(false);
    if (mounted) Serial.println("# Initialized blank log storage");
  }
  if (!mounted) Serial.println("# LittleFS mount failed. Download/recover existing logs first. On NEW storage only, type formatlogs to initialize (ERASES ALL LOGS).");
  if (xTaskCreatePinnedToCore(writerLoop, "logwriter", 4096, nullptr, 1, &writerTask, 0) != pdPASS)
    Serial.println("# Log writer task creation failed");
}

void service() {
  if (!active) return;
  if (writeFailed) { stop(); Serial.println("# Flash write failed; recording stopped. Download the incomplete log."); return; }
  if (millis() - lastHealth >= 1000) {
    lastHealth = millis();
    linef("LOGSTAT,%s,%lu,%lu", DRONE_ID, (unsigned long)bytesWritten.load(), (unsigned long)linesDropped);
  }
  if (fillLen && millis() - lastSwap > 1000) swapBuffers();
  if (millis() - lastSpaceCheck > 5000) {          // stop cleanly before the flash fills up
    lastSpaceCheck = millis();
    if (freeBytes() < 48 * 1024) {
      const char note[] = "# memory full, logging stopped\n";
      append(note, sizeof(note) - 1); stop(); memoryFull = true;
    }
  }
}

}  // namespace logbuf

// Called by the IMU code at 50 Hz
void logImuSample(uint32_t tUs, float ax, float ay, float az, float gx, float gy, float gz,
                  float mx, float my, float mz, float rollDeg, float pitchDeg, float headDeg,
                  float dtMs, uint32_t overruns) {
  logbuf::linef("IMU,%s,%lu,%.4f,%.4f,%.4f,%.5f,%.5f,%.5f,%.2f,%.2f,%.2f,%.3f,%.3f,%.3f,%.3f,%lu",
                DRONE_ID, (unsigned long)tUs, ax, ay, az, gx, gy, gz, mx, my, mz, rollDeg, pitchDeg, headDeg,
                dtMs, (unsigned long)overruns);
}

// =============================================================================
// GPS (optional): Adafruit Ultimate GPS, same setup as ME74_combined.
// Logs every RMC sentence with a fix (5 per second) with the UTC time.
// =============================================================================
namespace gpsmod {

HardwareSerial GPSSerial(1);
Adafruit_GPS GPS(&GPSSerial);
const int RX_PIN = 44, TX_PIN = 43;   // D7, D6
GpsLink link(GPSSerial, GPS);
unsigned long lastHealth = 0;
uint32_t lastUsbGpsMs = 0;
bool usbGpsSent = false;
double lat = 0, lon = 0;

void setup() {
  link.begin(RX_PIN, TX_PIN);
}

bool present() { return link.present(); }
bool hasFix() { return link.hasFix(); }

// The dashboard's "Set node" survey needs live GPS even while recording is
// stopped. Send only validated fixes, at most once per second, without opening
// a log or waiting for a USB host. setup() gives Serial a zero TX timeout.
// service() calls this only after a newly accepted RMC; no cached fix is replayed.
void serviceUsbGps() {
  const uint32_t now = millis();
  if (!hasFix() || !Serial || (usbGpsSent && uint32_t(now - lastUsbGpsMs) < 1000)) return;
  char row[160];
  const int n = snprintf(row, sizeof(row), "GPS,%s,%.7f,%.7f,%.1f,%d,%.2f,%02d%02d%02d.%02d,%04d-%02d-%02d\n",
                         DRONE_ID, link.latitude, link.longitude,
                         link.freshGga() ? GPS.altitude : NAN, link.freshGga() ? (int)GPS.satellites : 0,
                         link.freshGga() ? GPS.HDOP : NAN, GPS.hour, GPS.minute, GPS.seconds, GPS.milliseconds / 10,
                         2000 + GPS.year, GPS.month, GPS.day);
  if (n <= 0 || n >= (int)sizeof(row) || Serial.availableForWrite() < n) return;
  lastUsbGpsMs = now;
  usbGpsSent = true;
  Serial.write(reinterpret_cast<const uint8_t *>(row), (size_t)n);
}

void status() {
  Serial.printf("# GPS: %s, UART %lu%s, bytes %lu, parsed %lu, rejected %lu, sats %d\n",
                link.state(), (unsigned long)link.baud(), link.locked ? " (locked)" : " (scanning)",
                (unsigned long)link.bytesRx, (unsigned long)link.parsedOk, (unsigned long)link.rejected,
                link.freshGga() ? (int)GPS.satellites : 0);
  Serial.printf("# GPS wiring: GPS TX -> D7/GPIO44, GPS RX -> D6/GPIO43, common GND. Last RMC age: %ld ms\n",
                link.haveRmc ? (long)(millis() - link.lastRmcMs) : -1L);
}

void service() {
  while (GPSSerial.available()) {
    bool isRmc = false;
    if (!link.poll(isRmc) || !isRmc || !hasFix()) continue;
    lat = link.latitude;
    lon = link.longitude;
    logbuf::linef("GPS,%s,%.7f,%.7f,%.1f,%d,%.2f,%02d%02d%02d.%02d,%04d-%02d-%02d", DRONE_ID, lat, lon,
                  link.freshGga() ? GPS.altitude : NAN, link.freshGga() ? (int)GPS.satellites : 0,
                  link.freshGga() ? GPS.HDOP : NAN, GPS.hour, GPS.minute, GPS.seconds, GPS.milliseconds / 10,
                  2000 + GPS.year, GPS.month, GPS.day);
    serviceUsbGps();
  }
  link.service();
  if (millis() - lastHealth >= 1000) {
    lastHealth = millis();
    logbuf::linef("GPSSTAT,%s,%s,%lu,%lu,%lu,%lu,%d", DRONE_ID, link.state(),
                  (unsigned long)link.baud(), (unsigned long)link.bytesRx, (unsigned long)link.parsedOk,
                  (unsigned long)link.rejected, link.freshGga() ? (int)GPS.satellites : 0);
  }
}

}  // namespace gpsmod

// =============================================================================
// RADIO: measures anchors AND moving peers independently of GPS.
// =============================================================================
namespace radio {

#define RFM95_CS  D3
#define RFM95_RST D2
#define RFM95_INT D1
#define LORA_FREQ 915.0
// Every board (nodes and drones) must use the same modem setting.
// 500 kHz / SF7 keeps the five-byte beacons short. Usable range needs field testing.
#define LORA_MODEM RH_RF95::Bw500Cr45Sf128

RH_RF95 rf95(RFM95_CS, RFM95_INT);
bool ok = false;
int lastRssi[5] = {0};
unsigned long lastHeard[5] = {0};
bool anchorSeen[5] = {false};
int peerRssi[3] = {0};
float peerSnr[3] = {0};
unsigned long peerHeard[3] = {0};
bool peerSeen[3] = {false};
uint32_t peerSequence[3] = {0};
uint32_t beaconSequence = 0, peerPackets = 0, beaconsSent = 0, txTimeouts = 0;
unsigned long nextReport = 0, nextBeacon = 0, txStart = 0, listenUntil = 0;
bool txBusy = false;

void setup() {
  randomSeed(esp_random());
  SPI.begin(D8, D9, D10, RFM95_CS);
  pinMode(RFM95_RST, OUTPUT);
  digitalWrite(RFM95_RST, HIGH); delay(10);
  digitalWrite(RFM95_RST, LOW);  delay(10);
  digitalWrite(RFM95_RST, HIGH); delay(10);
  if (!rf95.init() || rf95.getDeviceVersion() != 0x12 || !rf95.setFrequency(LORA_FREQ)) {
    Serial.println("# LoRa radio not found, check wiring");
    return;
  }
  rf95.setModemConfig(LORA_MODEM);
  rf95.setTxPower(13, false);
  rf95.setThisAddress(RADIO_ADDR);
  rf95.setHeaderFrom(RADIO_ADDR);
  rf95.setModeRx();
  ok = true;
  nextBeacon = millis() + random(30, 230);
  nextReport = millis() + random(450, 650);
}

int recentRssi(int node) {
  return (node >= 1 && node <= 4 && p2radio::fresh(anchorSeen[node], millis(), lastHeard[node])) ? lastRssi[node] : 0;
}

bool peerFresh(int drone) {
  return drone >= 1 && drone <= 2 && p2radio::fresh(peerSeen[drone], millis(), peerHeard[drone]);
}

void sendBeacon() {
  uint8_t msg[p2radio::BEACON_SIZE];
  p2radio::encodeBeacon(msg, 'P', beaconSequence++);
  rf95.setHeaderTo(RH_BROADCAST_ADDRESS);
  if (rf95.send(msg, sizeof(msg))) {
    txBusy = true; txStart = millis(); beaconsSent++;
  } else rf95.setModeRx();
}

void sendReport() {
  // R,<drone>,<ms>,<rssi A>,<rssi B>,<rssi C>,<rssi D>,<lat>,<lon>,<fix>   (0 = not heard)
  char msg[96];
  bool freshFix = gpsmod::hasFix();
  int n = snprintf(msg, sizeof(msg), "R,%s,%lu,%d,%d,%d,%d,%.7f,%.7f,%d", DRONE_ID, (unsigned long)millis(),
                   recentRssi(1), recentRssi(2), recentRssi(3), recentRssi(4),
                   freshFix ? gpsmod::lat : 0.0, freshFix ? gpsmod::lon : 0.0, freshFix ? 1 : 0);
  if (n <= 0 || n >= (int)sizeof(msg)) return;
  rf95.setHeaderTo(RH_BROADCAST_ADDRESS);
  if (rf95.send((uint8_t *)msg, n)) { txBusy = true; txStart = millis(); }
  else rf95.setModeRx();
}

void service() {
  if (!ok) return;
  if (txBusy) {                                      // finish a transmission without blocking
    if (rf95.mode() != RHGenericDriver::RHModeTx || millis() - txStart > 500) {
      if (rf95.mode() == RHGenericDriver::RHModeTx) { txTimeouts++; rf95.setModeIdle(); }
      txBusy = false;
      rf95.setModeRx();
      listenUntil = millis() + 20;  // leave a receive window between our beacon and report
    }
  }
  if (!txBusy && rf95.available()) {
    uint8_t buf[RH_RF95_MAX_MESSAGE_LEN];
    uint8_t len = sizeof(buf);
    if (rf95.recv(buf, &len)) {
      uint8_t from = rf95.headerFrom();
      uint32_t sequence = 0;
      if (from != RADIO_ADDR && p2radio::decodeBeacon(buf, len, from, sequence)) {
        int rssi = rf95.lastRssi();
        float snr = rf95.lastSNR();
        if (p2radio::isAnchor(from)) {
          lastRssi[from] = rssi;
          lastHeard[from] = millis();
          anchorSeen[from] = true;
          logbuf::linef("RSSI,%c,%s,%d,%.1f,%lu", 'A' + from - 1, DRONE_ID, rssi, snr, (unsigned long)sequence);
        } else {
          int peer = from - 100;
          peerRssi[peer] = rssi; peerSnr[peer] = snr;
          peerHeard[peer] = millis(); peerSeen[peer] = true;
          peerSequence[peer] = sequence; peerPackets++;
          // Sender, then receiver: never confuse this measurement with a distance
          // calculated from two global positions or with a relayed node report.
          logbuf::linef("RSSI,D%d,%s,%d,%.1f,%lu", peer, DRONE_ID, rssi, snr, (unsigned long)sequence);
        }
      }
      rf95.setModeRx();
    }
  }
  if (!txBusy && p2radio::due(millis(), listenUntil)) {
    // Independent jitter and hardware RNG seeding reduce repeated collisions.
    // This is unslotted broadcast; RSSI measurements can still be lost.
    if (p2radio::due(millis(), nextBeacon)) {
      nextBeacon = millis() + random(150, 251);    // ~5 direct peer measurements/s
      sendBeacon();
    } else if (p2radio::due(millis(), nextReport)) {
      nextReport = millis() + random(450, 551);
      sendReport();
    }
  }
}

void printPeerStatus() {
  int peer = DRONE_NUM == 1 ? 2 : 1;
  if (peerFresh(peer))
    Serial.printf("\n# Peer D%d: %d dBm, SNR %.1f dB, seq %lu, age %lu ms", peer,
                  peerRssi[peer], peerSnr[peer], (unsigned long)peerSequence[peer], millis() - peerHeard[peer]);
  else Serial.printf("\n# Peer D%d: no fresh beacon (2 s timeout)", peer);
  Serial.printf("\n# Peer beacons: %lu sent, %lu received; TX timeouts: %lu",
                (unsigned long)beaconsSent, (unsigned long)peerPackets, (unsigned long)txTimeouts);
}

}  // namespace radio

// =============================================================================
// IMU: ICM-20948 orientation, based on ME74_combined / IMU_initialtest.cpp.
// Samples go to flash; large sample gaps are rejected and Euler rates bounded.
// =============================================================================
// (ME74_combined notes:)
// Changes from the original: the 100 Hz loop and both calibrations no longer
// block (the board keeps serving the radios and GPS while you calibrate), the
// I2C pins moved to D4/D5, and a missing IMU no longer stops the whole board.
// =============================================================================
namespace imu {

// --- I2C pins (D4 = GPIO5 = SDA, D5 = GPIO6 = SCL) ---
#define IMU_SDA_PIN 5
#define IMU_SCL_PIN 6

// --- Timing ---
const int LOOP_HZ = 100;
const int PRINT_HZ = 10;
const int LOG_HZ = 50;

// --- Startup calibration ---
const float CAL_SECONDS = 3.0f;
const int SETTLE_MS = 1000;
const float GYRO_STILL_LIMIT = 0.05f;   // rad/s
const float ACCEL_STILL_LIMIT = 0.30f;  // m/s^2

const bool LEVEL_ACCEL_CAL = true;
const float LEVEL_TOLERANCE = 1.0f;     // m/s^2

const float ACCEL_BIAS_X_FIXED = -0.10805f;
const float ACCEL_BIAS_Y_FIXED = -0.11242f;
const float ACCEL_BIAS_Z_FIXED = +0.34704f;

// --- Magnetometer ---
const bool USE_MAGNETOMETER = false;
const float MAG_OFFSET_X_FIXED = -101.97f;
const float MAG_OFFSET_Y_FIXED = 115.34f;
const float MAG_OFFSET_Z_FIXED = 126.82f;
const float MAG_CAL_SECONDS = 20.0f;
const float DECLINATION_DEG = 0.0f;

// --- Complementary filter ---
const float TAU_TILT = 1.0f;
const float TAU_HEADING = 2.0f;
const float ACCEL_TRUST_BAND = 0.10f * 9.80665f;
const float MAG_MIN_UT = 20.0f;
const float MAG_MAX_UT = 70.0f;

const float GRAVITY = 9.80665f;

struct Vec3 {
  float x, y, z;
};

Adafruit_ICM20948 icm;
uint8_t icmAddress = 0x69;
bool ok = false;
bool sampleFault = false;

Vec3 gyroBias = {0, 0, 0};
Vec3 accelBias = {ACCEL_BIAS_X_FIXED, ACCEL_BIAS_Y_FIXED, ACCEL_BIAS_Z_FIXED};
Vec3 magOffset = {MAG_OFFSET_X_FIXED, MAG_OFFSET_Y_FIXED, MAG_OFFSET_Z_FIXED};

float roll = 0, pitch = 0, heading = 0;
bool filterStarted = false;

const uint32_t LOOP_PERIOD_US = 1000000UL / LOOP_HZ;
uint32_t nextLoopUs = 0;
uint32_t lastSampleUs = 0;
uint32_t loopCount = 0;
uint32_t overruns = 0;

bool logMode = false;

// What the IMU is doing right now (replaces the original blocking loops)
enum State { SETTLING, CALIBRATING, MAG_CALIBRATING, RUNNING };
State state = SETTLING;
uint32_t settleUntilMs = 0;

// Startup-calibration accumulators
const int CAL_N = (int)(CAL_SECONDS * LOOP_HZ);
int calCount = 0;
Vec3 sumA, sumG, minG, maxG, minA, maxA;
Vec3 savedAccelBias;

// Magnetometer-calibration accumulators
uint32_t magCalStartMs = 0;
Vec3 magLo, magHi;

float wrapPi(float a) {
  while (a > PI) a -= TWO_PI;
  while (a < -PI) a += TWO_PI;
  return a;
}

// The Adafruit library's enableGyrolDLPF() writes the wrong register,
// so set the gyro low-pass filter directly (bank 2, GYRO_CONFIG_1).
bool setGyroLowPass(uint8_t dlpfcfg) {
  const uint8_t REG_BANK_SEL = 0x7F;
  const uint8_t GYRO_CONFIG_1 = 0x01;

  Wire.beginTransmission(icmAddress);
  Wire.write(REG_BANK_SEL);
  Wire.write(2 << 4);
  if (Wire.endTransmission() != 0) return false;

  Wire.beginTransmission(icmAddress);
  Wire.write(GYRO_CONFIG_1);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(icmAddress, (uint8_t)1) != 1) return false;
  const int readValue = Wire.read();
  if (readValue < 0) return false;
  uint8_t value = (uint8_t)readValue;

  value &= ~0b00111001;
  value |= (dlpfcfg & 0b111) << 3;
  value |= 0b1;

  Wire.beginTransmission(icmAddress);
  Wire.write(GYRO_CONFIG_1);
  Wire.write(value);
  if (Wire.endTransmission() != 0) return false;

  Wire.beginTransmission(icmAddress);
  Wire.write(REG_BANK_SEL);
  Wire.write(0);
  return Wire.endTransmission() == 0;
}

bool writeImuRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(icmAddress);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

bool readImuRegisters(uint8_t reg, uint8_t *data, uint8_t count) {
  Wire.beginTransmission(icmAddress);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(icmAddress, count) != count) {
    while (Wire.available()) Wire.read();
    return false;
  }
  for (uint8_t i = 0; i < count; ++i) {
    const int value = Wire.read();
    if (value < 0) return false;
    data[i] = (uint8_t)value;
  }
  return true;
}

bool verifySensorConfig() {
  // Library setters return void for some settings. Check actual registers before
  // trusting the fixed 2 g / 250 degree/s scales used by readSensors().
  if (!writeImuRegister(0x7F, 0x20)) return false;
  uint8_t gyroConfig[2], accelConfig[5];
  const bool readOk = readImuRegisters(0x00, gyroConfig, sizeof(gyroConfig)) &&
                      readImuRegisters(0x10, accelConfig, sizeof(accelConfig));
  const bool restored = writeImuRegister(0x7F, 0);
  return readOk && restored && gyroConfig[0] == 4 && (gyroConfig[1] & 0x3F) == 0x21 &&
         accelConfig[0] == 0 && accelConfig[1] == 4 && (accelConfig[4] & 0x3F) == 0x21;
}

bool readSensors(Vec3 &accel, Vec3 &gyro, Vec3 &mag) {
  // ICM20X 2.0.7 getEvent() ignores failed reads and can decode uninitialized
  // stack bytes; an address probe alone misses failures during the transfer.
  // Read the same bank-0 block as the library, but require every byte. Register
  // layout/scales follow its _read(), scaleValues() and fill*Event() functions.
  if (!writeImuRegister(0x7F, 0)) return false;
  uint8_t power[2], raw[23];
  if (!readImuRegisters(0x06, power, sizeof(power)) ||
      (power[0] & 0xC0) || (power[1] & 0x3F) ||
      !readImuRegisters(0x2D, raw, sizeof(raw))) return false;
  // A sensor power cycle returns it to sleep. Report a fault until reinitialized
  // rather than treating its all-zero output as motion data.
  const auto be = [&raw](size_t i) { return (int16_t)((uint16_t(raw[i]) << 8) | raw[i + 1]); };
  const auto le = [&raw](size_t i) { return (int16_t)((uint16_t(raw[i + 1]) << 8) | raw[i]); };
  const float accelScale = 9.80665f / 16384.0f;
  const float gyroScale = 0.01745329252f / 131.0f;
  accel = {be(0) * accelScale - accelBias.x, be(2) * accelScale - accelBias.y,
           be(4) * accelScale - accelBias.z};
  gyro = {be(6) * gyroScale - gyroBias.x, be(8) * gyroScale - gyroBias.y,
          be(10) * gyroScale - gyroBias.z};
  // Magnetometer Y/Z are reversed relative to the accel/gyro axes.
  mag = {le(15) * 0.15f - magOffset.x, -le(17) * 0.15f - magOffset.y,
         -le(19) * 0.15f - magOffset.z};
  return isfinite(accel.x) && isfinite(accel.y) && isfinite(accel.z) &&
         isfinite(gyro.x) && isfinite(gyro.y) && isfinite(gyro.z) &&
         (!USE_MAGNETOMETER || (isfinite(mag.x) && isfinite(mag.y) && isfinite(mag.z)));
}

void restartLoopTimer() {
  nextLoopUs = micros();
  lastSampleUs = nextLoopUs;
  filterStarted = false;
}

// ---- Startup calibration (sensor must be still) ----
void startBiasCal() {
  IMUOUT.println("Calibrating... keep the sensor still.");
  gyroBias = {0, 0, 0};
  savedAccelBias = accelBias;
  accelBias = {0, 0, 0};
  calCount = 0;
  sumA = sumG = {0, 0, 0};
  minG = minA = {1e9, 1e9, 1e9};
  maxG = maxA = {-1e9, -1e9, -1e9};
  state = CALIBRATING;
}

void biasCalSample(const Vec3 &a, const Vec3 &g) {
  sumA.x += a.x;  sumA.y += a.y;  sumA.z += a.z;
  sumG.x += g.x;  sumG.y += g.y;  sumG.z += g.z;
  minG.x = min(minG.x, g.x);  maxG.x = max(maxG.x, g.x);
  minG.y = min(minG.y, g.y);  maxG.y = max(maxG.y, g.y);
  minG.z = min(minG.z, g.z);  maxG.z = max(maxG.z, g.z);
  minA.x = min(minA.x, a.x);  maxA.x = max(maxA.x, a.x);
  minA.y = min(minA.y, a.y);  maxA.y = max(maxA.y, a.y);
  minA.z = min(minA.z, a.z);  maxA.z = max(maxA.z, a.z);
  if (++calCount < CAL_N) return;

  // ---- Enough samples: evaluate ----
  bool gyroMoved = (maxG.x - minG.x > GYRO_STILL_LIMIT) || (maxG.y - minG.y > GYRO_STILL_LIMIT) ||
                   (maxG.z - minG.z > GYRO_STILL_LIMIT);
  bool accelMoved = (maxA.x - minA.x > ACCEL_STILL_LIMIT) || (maxA.y - minA.y > ACCEL_STILL_LIMIT) ||
                    (maxA.z - minA.z > ACCEL_STILL_LIMIT);
  if (gyroMoved || accelMoved) {
    IMUOUT.println("Movement detected during calibration, trying again.");
    accelBias = savedAccelBias;
    startBiasCal();
    return;
  }

  const float N = (float)CAL_N;
  Vec3 meanA = {sumA.x / N, sumA.y / N, sumA.z / N};
  gyroBias = {sumG.x / N, sumG.y / N, sumG.z / N};

  bool isLevel = fabs(meanA.x) < LEVEL_TOLERANCE && fabs(meanA.y) < LEVEL_TOLERANCE &&
                 fabs(meanA.z - GRAVITY) < LEVEL_TOLERANCE;
  if (LEVEL_ACCEL_CAL && isLevel) {
    accelBias = {meanA.x, meanA.y, meanA.z - GRAVITY};
  } else {
    accelBias = {ACCEL_BIAS_X_FIXED, ACCEL_BIAS_Y_FIXED, ACCEL_BIAS_Z_FIXED};
    if (LEVEL_ACCEL_CAL) IMUOUT.println("WARNING: sensor is not level (Z up), using fixed accel bias values.");
  }

  IMUOUT.printf("Gyro bias  (rad/s): %.5f  %.5f  %.5f\n", gyroBias.x, gyroBias.y, gyroBias.z);
  IMUOUT.printf("Accel bias (m/s^2): %.4f  %.4f  %.4f\n", accelBias.x, accelBias.y, accelBias.z);
  IMUOUT.println("Calibration done.");
  logbuf::linef("IMUCAL,%s,gyro,%.5f,%.5f,%.5f,accel,%.5f,%.5f,%.5f,%s", DRONE_ID,
                gyroBias.x, gyroBias.y, gyroBias.z, accelBias.x, accelBias.y, accelBias.z,
                LEVEL_ACCEL_CAL && isLevel ? "level" : "fixed_fallback");
  restartLoopTimer();
  state = RUNNING;
}

// ---- Hard-iron magnetometer calibration (rotate the sensor every way) ----
void startMagCal() {
  IMUOUT.println("Magnetometer calibration: slowly rotate the sensor through");
  IMUOUT.printf("every orientation (figure-8s, flip it over) for %.0f seconds...\n", MAG_CAL_SECONDS);
  magOffset = {0, 0, 0};
  magLo = {1e9, 1e9, 1e9};
  magHi = {-1e9, -1e9, -1e9};
  magCalStartMs = millis();
  state = MAG_CALIBRATING;
}

void magCalSample(const Vec3 &m) {
  magLo.x = min(magLo.x, m.x);  magHi.x = max(magHi.x, m.x);
  magLo.y = min(magLo.y, m.y);  magHi.y = max(magHi.y, m.y);
  magLo.z = min(magLo.z, m.z);  magHi.z = max(magHi.z, m.z);
  if (millis() - magCalStartMs < (uint32_t)(MAG_CAL_SECONDS * 1000)) return;

  magOffset = {(magHi.x + magLo.x) / 2, (magHi.y + magLo.y) / 2, (magHi.z + magLo.z) / 2};
  IMUOUT.println("Done. Paste these into the MAG_OFFSET_*_FIXED constants:");
  IMUOUT.printf("  MAG_OFFSET_X_FIXED = %.2ff;\n", magOffset.x);
  IMUOUT.printf("  MAG_OFFSET_Y_FIXED = %.2ff;\n", magOffset.y);
  IMUOUT.printf("  MAG_OFFSET_Z_FIXED = %.2ff;\n", magOffset.z);
  logbuf::linef("IMUCAL,%s,mag,%.5f,%.5f,%.5f", DRONE_ID,
                magOffset.x, magOffset.y, magOffset.z);
  restartLoopTimer();
  state = RUNNING;
}

// ---- Complementary filter with gap and singularity guards ----
void updateOrientation(const Vec3 &a, const Vec3 &g, const Vec3 &m, float dt) {
  // A new gyro sample cannot describe motion during a USB/IO sampling gap.
  // Keep the previous attitude instead of integrating it over an unknown interval.
  if (!isfinite(dt) || dt <= 0 || dt > 0.1f) return;
  float rollAcc = atan2(a.y, a.z);
  float pitchAcc = atan2(-a.x, sqrt(a.y * a.y + a.z * a.z));

  float r = filterStarted ? roll : rollAcc;
  float p = filterStarted ? pitch : pitchAcc;
  float mxLevel = m.x * cos(p) + (m.y * sin(r) + m.z * cos(r)) * sin(p);
  float myLevel = m.y * cos(r) - m.z * sin(r);
  float headingMag = atan2(myLevel, mxLevel);

  if (!filterStarted) {
    roll = rollAcc;
    pitch = pitchAcc;
    heading = USE_MAGNETOMETER ? headingMag : 0;
    filterStarted = true;
    return;
  }

  float sr = sin(roll), cr = cos(roll);
  float cp = cos(pitch);
  if (fabs(cp) < 0.1f) cp = (cp < 0 ? -0.1f : 0.1f);
  float tp = sin(pitch) / cp;  // bound both Euler divisions near vertical pitch

  float rollRate = g.x + (g.y * sr + g.z * cr) * tp;
  float pitchRate = g.y * cr - g.z * sr;
  float yawRate = (g.y * sr + g.z * cr) / cp;

  roll += rollRate * dt;
  pitch += pitchRate * dt;
  heading -= yawRate * dt;

  float alphaTilt = TAU_TILT / (TAU_TILT + dt);
  float accelMag = sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
  if (fabs(accelMag - GRAVITY) < ACCEL_TRUST_BAND) {
    roll += (1 - alphaTilt) * wrapPi(rollAcc - roll);
    pitch += (1 - alphaTilt) * wrapPi(pitchAcc - pitch);
  }

  float alphaHead = TAU_HEADING / (TAU_HEADING + dt);
  float fieldUT = sqrt(m.x * m.x + m.y * m.y + m.z * m.z);
  if (USE_MAGNETOMETER && fieldUT > MAG_MIN_UT && fieldUT < MAG_MAX_UT) {
    heading += (1 - alphaHead) * wrapPi(headingMag - heading);
  }

  roll = wrapPi(roll);
  heading = wrapPi(heading);
}

// Returns true if the command belonged to the IMU module
bool command(const String &cmd) {
  if (cmd == "imu") {
    logMode = !logMode;
  } else if (cmd == "0") {
    if (ok) startBiasCal();
  } else if (cmd == "m") {
    if (ok) startMagCal();
  } else {
    return false;
  }
  if (!ok && (cmd == "0" || cmd == "m")) IMUOUT.println("Failed to find ICM20948 chip! Check wiring.");
  return true;
}

void setup() {
  Wire.begin(IMU_SDA_PIN, IMU_SCL_PIN);
  Wire.setClock(400000);
  Wire.setTimeOut(5); // a disconnected sensor must not block radio/GPS for 50 ms

  bool found = icm.begin_I2C(0x69, &Wire);
  if (!found) {
    icmAddress = 0x68;
    found = icm.begin_I2C(0x68, &Wire);
  }
  if (!found) {
    IMUOUT.println("Failed to find ICM20948 chip! Check wiring.");
    return;
  }
  IMUOUT.printf("ICM20948 found at 0x%02X\n", icmAddress);

  icm.setAccelRange(ICM20948_ACCEL_RANGE_2_G);
  icm.setGyroRange(ICM20948_GYRO_RANGE_250_DPS);
  icm.setGyroRateDivisor(4);    // 220 Hz
  icm.setAccelRateDivisor(4);   // 225 Hz
  icm.setMagDataRate(AK09916_MAG_DATARATE_100_HZ);
  icm.enableAccelDLPF(true, ICM20X_ACCEL_FREQ_23_9_HZ);
  if (!setGyroLowPass(4) || !verifySensorConfig()) {     // 23.9 Hz
    IMUOUT.println("IMU register setup failed; check I2C wiring and reboot.");
    return;
  }

  ok = true;
  settleUntilMs = millis() + SETTLE_MS;   // let the sensor settle, then calibrate
  state = SETTLING;
  restartLoopTimer();
}

// (Re)start: settle briefly, then run the still-calibration again
void start() {
  if (!ok) {
    IMUOUT.println("Failed to find ICM20948 chip! Check wiring.");
    return;
  }
  settleUntilMs = millis() + SETTLE_MS;
  state = SETTLING;
  restartLoopTimer();
}

void stop() {
  if (ok) IMUOUT.println("IMU stopped.");
}

// Called every pass of loop(); does one 100 Hz step when it's time
void service() {
  if (!ok) return;

  uint32_t now = micros();
  if ((int32_t)(now - nextLoopUs) < 0) return;   // not time yet
  nextLoopUs += LOOP_PERIOD_US;
  if ((int32_t)(now - nextLoopUs) > 0) {         // fell behind: resync
    nextLoopUs = now + LOOP_PERIOD_US;
    if (state == RUNNING) overruns++;
  }

  float dt = (now - lastSampleUs) * 1e-6f;
  lastSampleUs = now;
  if (dt > 0.1f && state != SETTLING) {
    logbuf::linef("IMUSTAT,%s,gap,%.1f", DRONE_ID, dt * 1000);
    // A USB dump or other long service gap breaks the consecutive still-sample
    // calibration window just as an I2C fault does.
    if (state == CALIBRATING) startBiasCal();
    else if (state == MAG_CALIBRATING) startMagCal();
    return;
  }

  Vec3 accel, gyro, mag;
  if (!readSensors(accel, gyro, mag)) {
    if (!sampleFault) logbuf::linef("IMUSTAT,%s,i2c_or_sample_error", DRONE_ID);
    sampleFault = true;
    return;
  }
  if (sampleFault) {
    sampleFault = false;
    logbuf::linef("IMUSTAT,%s,samples_resumed", DRONE_ID);
    // Bias calibration requires consecutive stationary samples.
    if (state == CALIBRATING) startBiasCal();
    else if (state == MAG_CALIBRATING) startMagCal();
  }

  switch (state) {
    case SETTLING:
      if ((int32_t)(millis() - settleUntilMs) >= 0) startBiasCal();
      return;
    case CALIBRATING:
      biasCalSample(accel, gyro);
      return;
    case MAG_CALIBRATING:
      magCalSample(mag);
      return;
    case RUNNING:
      break;
  }

  updateOrientation(accel, gyro, mag, dt);

  loopCount++;
  float headingDeg = heading * RAD_TO_DEG + DECLINATION_DEG;
  if (headingDeg < 0) headingDeg += 360;
  if (headingDeg >= 360) headingDeg -= 360;

  // Every LOG_HZ step: hand the sample to the logger (same 15 fields as the old LOG line)
  if (loopCount % (LOOP_HZ / LOG_HZ) == 0) {
    logImuSample(now, accel.x, accel.y, accel.z, gyro.x, gyro.y, gyro.z, mag.x, mag.y, mag.z,
                 roll * RAD_TO_DEG, pitch * RAD_TO_DEG, headingDeg, dt * 1000, overruns);
  }
  // Optional live printout over USB (command "imu" toggles it)
  if (logMode && loopCount % (LOOP_HZ / PRINT_HZ) == 0) {
    IMUOUT.printf("Ax:%.3f,Ay:%.3f,Az:%.3f,Roll:%.2f,Pitch:%.2f,Heading:%.1f,dt_ms:%.2f,Overruns:%lu\n",
                  accel.x, accel.y, accel.z, roll * RAD_TO_DEG, pitch * RAD_TO_DEG, headingDeg,
                  dt * 1000, (unsigned long)overruns);
  }
}

}  // namespace imu

// =============================================================================
// Recording control: battery stays connected between experiments/downloads.
// =============================================================================
namespace recording {

p2recording::Button button;
bool startFailed = false;
bool readyTimerActive = false;
uint32_t readySince = 0;
const uint32_t STATIONARY_RECORD_MS = 1000;

void resetButton() { button.reset(digitalRead(BOOT_BUTTON_PIN) == LOW, millis()); }

// Clear a press that spans a blocking operation, including early-return paths.
struct SuppressButton {
  SuppressButton() { resetButton(); }
  ~SuppressButton() { resetButton(); }
};

void updateLed() {
  // Replay needs several stationary, valid IMU rows after firmware calibration
  // to establish its own zero. Keep the "hold still" blink for one more second
  // while recording those rows; restart that interval after calibration/faults.
  if (!logbuf::active || !imu::ok || imu::sampleFault || imu::state != imu::RUNNING) {
    readyTimerActive = false;
  } else if (!readyTimerActive) {
    readySince = millis();
    readyTimerActive = true;
  }
  const bool fault = startFailed || !imu::ok || imu::sampleFault || !radio::ok ||
                    !logbuf::mounted || !logbuf::writerTask || logbuf::memoryFull || logbuf::writeFailed;
  const bool calibrating = logbuf::active &&
      (!readyTimerActive || uint32_t(millis() - readySince) < STATIONARY_RECORD_MS);
  const uint32_t period = fault || calibrating ? 200 : 1000;
  const bool on = (logbuf::active || fault) && (millis() % period < period / 2);
  digitalWrite(LED_PIN, on ? LOW : HIGH);
}

bool start() {
  SuppressButton suppress;
  if (logbuf::active) return true; // repeated serial start must not reset a live experiment
  digitalWrite(LED_PIN, LOW);
  if (!logbuf::start()) {
    startFailed = true;
    Serial.println("# Recording did NOT start; use status and check storage.");
    updateLed();
    return false;
  }
  startFailed = false;
  // Recalibrate once per new recording, so repeated trials do not reuse an old
  // heading/gyro origin. Radios and GPS remain powered and continue operating.
  imu::start();
  Serial.println("# Recording started. Keep level and still; wait for slow LED blink before moving.");
  updateLed();
  return true;
}

void stop() {
  SuppressButton suppress;
  if (logbuf::active) {
    digitalWrite(LED_PIN, LOW); // solid while buffered data is being saved
    logbuf::stop();            // waits for writer, flushes final buffer, closes file
  }
  updateLed();                 // healthy idle goes OFF only after stop has returned
}

void service() {
  if (button.update(digitalRead(BOOT_BUTTON_PIN) == LOW, millis())) {
    if (logbuf::active) stop();
    else start();
  }
}

}  // namespace recording

// =============================================================================
// USB commands
// =============================================================================
namespace commands {

String line;

void dumpFile(int n) {
  recording::SuppressButton suppress;
  if (!logbuf::mounted) { Serial.println("# ERROR filesystem not mounted"); Serial.println("END"); return; }
  if (n <= 0) n = logbuf::newestFile();
  recording::stop();
  File f = n > 0 ? LittleFS.open(logbuf::pathOf(n), "r") : File();
  if (!f) { Serial.println("# No log file to send"); Serial.println("END"); return; }
  Serial.setTxTimeoutMs(2000);                // wait for the laptop instead of dropping data
  Serial.printf("# DUMP_BEGIN,%lu\n", (unsigned long)f.size());
  uint8_t buf[1024];
  bool lastWasNewline = true;
  bool complete = true;
  uint32_t sentBytes = 0, checksum = 0xffffffffu;
  while (f.available()) {
    size_t k = f.read(buf, sizeof(buf));
    if (!k) { Serial.println("\n# ERROR log read failed; download incomplete"); complete = false; break; }
    size_t sent = 0;
    while (sent < k) {
      size_t written = Serial.write(buf + sent, k - sent);
      if (!written) break;
      sent += written;
    }
    if (sent != k) { Serial.println("\n# ERROR USB write failed; download incomplete"); complete = false; break; }
    checksum = p2transfer::crc32Update(checksum, buf, k);
    sentBytes += k;
    if (k) lastWasNewline = buf[k - 1] == '\n';
  }
  f.close();
  if (!lastWasNewline) Serial.println();
  if (complete) Serial.printf("# DUMP_END,%lu,%08lX\n", (unsigned long)sentBytes,
                               (unsigned long)p2transfer::crc32Finish(checksum));
  Serial.println("END");
  Serial.flush();
  Serial.setTxTimeoutMs(0);
}

void list() {
  if (!logbuf::mounted) { Serial.println("# Filesystem not mounted; existing logs have NOT been erased"); return; }
  logbuf::waitIdle();
  File root = LittleFS.open("/");
  int count = 0;
  for (File f = root.openNextFile(); f; f = root.openNextFile()) {
    Serial.printf("# %s  %lu bytes\n", f.name(), (unsigned long)f.size());
    count++;
  }
  Serial.printf("# %d file(s), %lu KB free of %lu KB\n", count, (unsigned long)(logbuf::freeBytes() / 1024),
                (unsigned long)(LittleFS.totalBytes() / 1024));
}

void status() {
  Serial.printf("# Drone %s (radio address %d)\n", DRONE_ID, RADIO_ADDR);
  Serial.println("# Firmware: p2-peer-v5 (BOOT starts/stops recording; live GPS survey; 2D analysis in dashboard)");
  Serial.printf("# Recording control: BOOT press/release; startup idle%s\n", recording::startFailed ? "; LAST START FAILED" : "");
  Serial.printf("# Logging: %s", logbuf::active ? "yes" : "no");
  if (logbuf::active) Serial.printf(", t%03d, %lu bytes, %lu lines dropped", logbuf::fileNum, (unsigned long)logbuf::bytesWritten.load(), (unsigned long)logbuf::linesDropped);
  Serial.printf("\n# Storage: %s, writer: %s%s", logbuf::mounted ? "mounted" : "NOT MOUNTED", logbuf::writerTask ? "ready" : "FAILED", logbuf::writeFailed ? ", WRITE FAILED" : "");
  Serial.printf("\n# Free memory: %lu KB%s\n", (unsigned long)(logbuf::freeBytes() / 1024), logbuf::memoryFull ? " (FULL)" : "");
  Serial.printf("# Radio: %s", radio::ok ? "ok" : "NOT FOUND");
  for (int k = 1; k <= 4; k++) if (radio::recentRssi(k)) Serial.printf(", node %c %d dBm", 'A' + k - 1, radio::recentRssi(k));
  radio::printPeerStatus();
  Serial.printf("\n# IMU: %s\n", !imu::ok ? "NOT FOUND" : imu::sampleFault ? "READ ERROR" : imu::state == imu::RUNNING ? "running" : "calibrating (keep still)");
  gpsmod::status();
}

void run(String cmd) {
  cmd.trim();
  if (!cmd.length()) return;
  if (cmd == "status") status();
  else if (cmd == "gps") {
    gpsmod::status();
    Serial.printf("# GPS raw: %s\n", gpsmod::link.rawLine);
  }
  else if (cmd == "gpsscan") gpsmod::link.rescan();
  else if (cmd == "list") list();
  else if (cmd == "dump") dumpFile(0);
  else if (cmd.startsWith("dump ")) dumpFile(cmd.substring(5).toInt());
  else if (cmd == "start") recording::start();
  else if (cmd == "stop") recording::stop();
  else if (cmd == "formatlogs") {
    recording::stop();
    LittleFS.end();
    logbuf::mounted = false;
    if (LittleFS.format()) logbuf::mounted = LittleFS.begin(false);
    if (logbuf::mounted) { logbuf::memoryFull = false; logbuf::writeFailed = false; }
    Serial.println(logbuf::mounted ? "# Storage formatted. ALL previous logs erased. Type start to record." : "# Storage format failed");
  }
  else if (cmd == "eraseall") {
    recording::stop();
    File root = LittleFS.open("/");
    std::vector<String> names;
    for (File f = root.openNextFile(); f; f = root.openNextFile()) {
      String p = f.name();
      if (!p.startsWith("/")) p = String("/") + p;
      if (!f.isDirectory()) names.push_back(p);
    }
    int erased = 0;
    for (auto &p : names) if (LittleFS.remove(p)) erased++;
    logbuf::memoryFull = false;
    Serial.printf("# Erased %d of %d file(s)\n", erased, (int)names.size());
  } else if (cmd.startsWith("erase ")) {
    int n = cmd.substring(6).toInt();
    if (logbuf::active && n == logbuf::fileNum) recording::stop();
    Serial.println(LittleFS.remove(logbuf::pathOf(n)) ? "# Erased" : "# No such file");
  } else if (!imu::command(cmd)) {
    Serial.println("# Commands: status, gps, gpsscan, list, dump [N], erase N, eraseall, formatlogs (ERASES ALL), start, stop, imu, 0");
  }
}

void service() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { run(line); line = ""; }
    else if (line.length() < 80) line += c;
  }
}

}  // namespace commands

// =============================================================================
void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);                 // never stall when no laptop is listening
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);
  snprintf(DRONE_ID, sizeof(DRONE_ID), "D%d", DRONE_NUM);

  logbuf::setup();
  radio::setup();
  imu::setup();
  gpsmod::setup();

  recording::resetButton(); // require release before accepting any startup-held button
  recording::updateLed();
  Serial.printf("# ME74 P2 drone %s. Idle: press/release BOOT or type start to record; press again or stop to save. USB does not change recording state.\n", DRONE_ID);
}

void loop() {
  radio::service();
  imu::service();
  gpsmod::service();
  logbuf::service();
  recording::service();
  commands::service();

  recording::updateLed();
}
