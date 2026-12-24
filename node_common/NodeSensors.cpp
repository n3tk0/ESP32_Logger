// ============================================================================
// node_common/NodeSensors.cpp — the runtime sensor layer (NodeSensors.h)
//
// Built by BOTH node firmwares through a one-line wrapper in each one's src/
// (PlatformIO compiles only what is under src/):
//
//   node/src/node_sensors_impl.cpp          ESP8266, Arduino core 3.x
//   node_espnow/src/<its wrapper>.cpp       ESP32-C3, arduino-esp32 2.x
//
// EVERY DRIVER IS COMPILED IN; ONLY THE LISTED ONES ARE BROUGHT UP
// ----------------------------------------------------------------
// The sensor set used to be NODE_SENSOR_* at build time (node/src/sensors.cpp
// before this file). It is now the `sensors` list of the applied config, so a
// node on a wall can be given a rain gauge by the collector. The drivers cost
// a few KB of flash between them, and nothing at all in RAM until an entry
// names them — the per-entry state below is a few bytes, the one big object
// (a DS18B20 bus: 8 ROM codes) is allocated only for a ds18b20 entry.
//
// The BMx280 / BME688 / DS18B20 drivers are the collector's, included
// unmodified from src/drivers/, so the compensation maths cannot drift between
// a wired sensor and a remote one. BH1750, SDS011 and the pulse counter are
// small enough to implement here, as node/ always did.
//
// PORTABILITY, THE PARTS THAT DIFFER
// ----------------------------------
//   SDS011 UART   ESP8266: SoftwareSerial (its only free hardware UART is the
//                 console). ESP32-C3: HardwareSerial(1), which the GPIO
//                 matrix routes to any pins.
//   1-Wire        DS18B20_Mini guards each bit with portDISABLE_INTERRUPTS,
//                 which the ESP8266 core lacks — shimmed below onto
//                 noInterrupts(), exactly as node/ has shipped it.
//   Pulse ISR     IRAM_ATTR on both. The counter is read under noInterrupts()
//                 on the ESP8266 and a portMUX spinlock on the ESP32, whose
//                 noInterrupts() is not a critical section.
//   I2C re-init   arduino-esp32 ignores Wire.begin() on a bus that is already
//                 up (it keeps the old pins), so a changed pair ends it first.
//
// RE-INIT ON A CHANGED CONFIG
// ---------------------------
// nodeSensorsBegin() with a different sensor set (or I2C pair) releases
// everything first — detachInterrupt, the serial port's end(), the 1-Wire bus
// objects — and only then brings the new set up. Attaching a second ISR to a
// pin that SoftwareSerial still owns is the kind of fault that compiles and
// only shows on hardware.
// ============================================================================
#include <Arduino.h>
#include <Wire.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <new>

#include "NodeSensors.h"
#include "src/nodecfg/HwPins.h"

#include "src/drivers/BME280_Mini.h"
#include "src/drivers/BME688_Mini.h"

// DS18B20_Mini.h guards each bit of its 1-Wire timing with the FreeRTOS
// portDISABLE_INTERRUPTS / portENABLE_INTERRUPTS pair, which the ESP8266 core
// does not define. They map cleanly onto the Arduino pair it does provide —
// the driver only needs "nothing preempts this timed sequence".
//
// Shimmed here rather than changed in the driver: that file is the
// collector's, it is on a shipped code path, and portENTER/portEXIT have
// per-core semantics on the ESP32 that its author chose deliberately.
//
// Safe on this part despite WiFi: the critical sections are one bit each,
// roughly 70 µs, far short of the window where the ESP8266 starts dropping
// beacons. A whole-frame lock would not be.
#if defined(ESP8266)
#  ifndef portDISABLE_INTERRUPTS
#    define portDISABLE_INTERRUPTS() noInterrupts()
#  endif
#  ifndef portENABLE_INTERRUPTS
#    define portENABLE_INTERRUPTS()  interrupts()
#  endif
#endif
#include "src/drivers/DS18B20_Mini.h"

#if defined(ESP8266)
#  include <SoftwareSerial.h>
#else
#  include <HardwareSerial.h>
#endif

// Log lines with their format in flash: on the ESP8266 every string literal
// otherwise sits in RAM. arduino-esp32 maps printf_P and PSTR straight
// through, so the same line builds on both.
// A firmware that keeps its own copy of the log (the WiFi node's /api/log)
// defines NS_LOG before including this file.
#ifndef NS_LOG
#  define NS_LOG(fmt, ...) Serial.printf_P(PSTR(fmt), ##__VA_ARGS__)
#endif

using nodecfg::NodeConfig;
using nodecfg::SensorCfg;
using nodecfg::SensorType;
using nodecfg::PulseMode;
using nodecfg::MAX_SENSORS;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

namespace {

/// What begin() did with one entry of the list. Indexed like cfg.sensors[],
/// and carries the type it was set up as, so a read against a list that
/// changed without a new begin() skips the entry instead of reading the wrong
/// device.
struct EntryState {
    SensorType    type  = SensorType::None;
    bool          ok    = false;
    uint8_t       addr  = 0;        ///< the I2C address that answered
    uint8_t       found = 0;        ///< ds18b20: probes on the bus
    DS18B20_Mini* ds    = nullptr;  ///< ds18b20: this entry's bus
    // Diagnostics (nodeSensorsDiag()): reads that gave at least one value,
    // reads that gave none, and when the last good one was.
    uint32_t      reads  = 0;
    uint32_t      empty  = 0;
    uint32_t      lastOkMs = 0;
    uint8_t       misses = 0;       ///< due reads in a row that gave nothing
};

/// The hardware part of one entry — everything but the ds18b20 metric name.
/// A renamed bus reads the same probes and needs no re-init.
struct HwSig {
    SensorType type;
    uint8_t    addr, pin, count, rx, tx;
    PulseMode  mode;
    float      per_pulse;
    uint32_t   debounce_us;
};

/// The hardware part of the config the current state was built from — what
/// decides whether a new begin() is a retry or a re-init. Zero-initialised
/// (so .bss, not .data: RAM either way, but no flash copy of an image).
struct Setup {
    uint8_t count;
    uint8_t sda;
    uint8_t scl;
    HwSig   sensors[MAX_SENSORS];
};

/// An entry that gives nothing this many times in a row is brought up again. A
/// sensor that lost power or was unplugged for a minute comes back needing its
/// setup (a BMx280 its calibration, a 1-Wire bus its search), and "it answered
/// at boot" used to mean it was never set up again.
const uint8_t REBEGIN_AFTER = 3;

EntryState s_entry[MAX_SENSORS];
Setup      s_setup;
bool       s_haveSetup = false;
nodecfg::Hw s_hw       = nodecfg::Hw::Esp8266;
uint8_t    s_board     = 0;

// How a DS18B20 conversion is waited out (nodeSensorsSetWait); null = delay().
void (*s_waitConv)(uint32_t ms) = nullptr;

/// Wait for a sensor to finish measuring: the node's hook, else delay().
void waitMeasure(uint32_t ms) {
    if (s_waitConv) s_waitConv(ms);
    else            delay(ms);
}

/// One command byte to a BH1750. True when it ACKed.
bool bh1750Cmd(uint8_t addr, uint8_t cmd) {
    Wire.beginTransmission(addr);
    Wire.write(cmd);
    return Wire.endTransmission() == 0;
}

/// One measurement per read (see BH1750_CMD_ONCE_HRES) on a node that deep
/// sleeps between reads. A switch between sleep and mains always passes
/// through a restart or a deep sleep on the ESP-NOW node (main.cpp), so
/// begin() and read always agree on the mode.
bool bh1750OneShot(const NodeConfig& cfg) {
    return cfg.transport == nodecfg::Transport::EspNow && cfg.sleep;
}

// I2C: one bus shared by every I2C entry.
bool    s_wireUp  = false;
bool    s_wireSuspect = false;   ///< a sensor on it stopped answering: restart the bus
uint8_t s_wireSda = 0xFF;
uint8_t s_wireScl = 0xFF;

// The singletons: the validator allows at most one entry of each of these
// types (§1.2), so one driver object each is all there can be.
BME280_Mini s_bmx;
BME688_Mini s_bme688;

// BH1750 (ROHM BH1750FVI datasheet): high-resolution mode, 1 lx steps,
// 1.2 counts per lux at the default MTreg — matching the collector's BH1750
// plugin so the two agree. An H-resolution measurement takes 120 ms typical,
// 180 ms at most.
//
// Two ways to run it, chosen by bh1750OneShot():
//  * continuous (0x10), the collector's way: it measures for ever, so any
//    read returns a reading at most one measurement old. Right for a node
//    that stays awake, and what the WiFi node always did.
//  * one-time (0x20) on a sleeping ESP-NOW node: every nodeSensorsRead()
//    powers it on and starts ONE measurement, waited out together with any
//    DS18B20 conversion, after which the part powers itself down (0.01 uA
//    typical). Continuous mode would keep measuring at ~120 uA typical
//    (190 max) through every deep sleep — more than the whole board's
//    ~44 uA — and cost a 200 ms wait in begin() on every wake besides.
const uint8_t  BH1750_CMD_POWER_DOWN = 0x00;
const uint8_t  BH1750_CMD_POWER_ON   = 0x01;
const uint8_t  BH1750_CMD_CONT_HRES  = 0x10;
const uint8_t  BH1750_CMD_ONCE_HRES  = 0x20;
const uint32_t BH1750_HRES_MAX_MS    = 180;   // datasheet maximum
const float    BH1750_DIVIDER        = 1.2f;
/// One-shot: nodeSensorsRead() started a measurement and waited it out. One
/// flag, not one per entry: the validator allows a single bh1750 entry.
bool s_bhFresh = false;

// SDS011
#if defined(ESP8266)
SoftwareSerial s_sdsPort;
#else
HardwareSerial s_sdsPort(1);
#endif
bool    s_sdsUp   = false;
float   s_sdsPm25 = NAN;
float   s_sdsPm10 = NAN;
uint8_t s_sdsFrame[10];
uint8_t s_sdsPos  = 0;
// Sleep between readings (sdsSleeps()). The SDS011 keeps its work/sleep state
// for as long as it has power, through a node restart, so begin() always
// sends "work" rather than assume the fan is running.
bool     s_sdsAwake   = false;   ///< what we last told it
uint32_t s_sdsWokeMs  = 0;       ///< when we last told it to work
uint32_t s_sdsCmdMs   = 0;       ///< when we last sent any command
uint32_t s_sdsFrameMs = 0;       ///< when the newest valid frame arrived
/// A frame arrived warmup_s or more after the last wake. Latched, so a sensor
/// that never sleeps does not depend on millis() since a wake at boot, which
/// stops meaning anything when millis() wraps.
bool     s_sdsWarmed  = false;
/// A read fell due and has not been sent yet: the fan had not run its
/// warm-up (the first send after boot), so it is taken on the next send.
bool     s_sdsPending = false;
/// Diagnostics (nodeSensorsSdsDiag()); kept across re-inits so a sensor that
/// is brought up again does not hide what it did before.
NodeSdsDiag s_sdsDiag;

// Pulse counter. Touched by the ISR, so volatile and read in a critical
// section.
volatile uint32_t s_pulses      = 0;
volatile uint32_t s_lastPulseUs = 0;
volatile uint32_t s_debounceUs  = 0;
int8_t            s_pulsePin    = -1;   ///< attached pin, -1 = none
uint32_t          s_lastDrainMs = 0;
float             s_pulseTotal  = 0.0f;

/// The running rain/flow total, kept through a restart (not a power cut): a
/// new config, a new firmware or a crash used to start the day's rain again
/// from zero.
struct PulseKeep {
    uint32_t magic;
    uint32_t pinMode;      ///< pin | mode << 8: another input's total is not this one's
    float    total;
    uint32_t check;
};
const uint32_t PULSE_KEEP_MAGIC = 0x504C5331;   // "PLS1"
#if defined(ESP8266)
// In 4-byte blocks of the RTC user memory: eboot has the first 32, the WiFi
// node's crash counter (NodeBoot.cpp) 64-67.
const uint32_t PULSE_KEEP_BLOCK = 72;
#else
RTC_NOINIT_ATTR PulseKeep s_pulseKeep;
#endif
#if !defined(ESP8266)
portMUX_TYPE      s_pulseMux    = portMUX_INITIALIZER_UNLOCKED;
#endif

char s_describe[160];   ///< empty = "none"

}  // namespace

// Must live in IRAM on both chips: an ISR in flash faults the moment it fires
// while the flash cache is busy (a WiFi write, an NVS commit).
static void IRAM_ATTR pulseIsr() {
    const uint32_t now = micros();
#if !defined(ESP8266)
    portENTER_CRITICAL_ISR(&s_pulseMux);
#endif
    // Contact bounce on a reed switch arrives as a burst; anything closer
    // than the debounce window is the same tip. A flow sensor runs with 0.
    if (s_debounceUs == 0 || (uint32_t)(now - s_lastPulseUs) >= s_debounceUs) {
        s_lastPulseUs = now;
        s_pulses = s_pulses + 1;
    }
#if !defined(ESP8266)
    portEXIT_CRITICAL_ISR(&s_pulseMux);
#endif
}

static uint32_t pulseKeepCheck(const PulseKeep& k) {
    uint32_t bits;
    memcpy(&bits, &k.total, sizeof(bits));
    return ~(k.magic ^ (k.pinMode * 2654435761u) ^ bits);
}

static void savePulseTotal(const SensorCfg& s) {
    PulseKeep k;
    k.magic   = PULSE_KEEP_MAGIC;
    k.pinMode = (uint32_t)s.pin | ((uint32_t)s.mode << 8);
    k.total   = s_pulseTotal;
    k.check   = pulseKeepCheck(k);
#if defined(ESP8266)
    ESP.rtcUserMemoryWrite(PULSE_KEEP_BLOCK, reinterpret_cast<uint32_t*>(&k), sizeof(k));
#else
    s_pulseKeep = k;
#endif
}

/// The kept total of this input, or 0. After a power cut the memory holds
/// noise, which the check refuses.
static float loadPulseTotal(const SensorCfg& s) {
    PulseKeep k;
#if defined(ESP8266)
    if (!ESP.rtcUserMemoryRead(PULSE_KEEP_BLOCK, reinterpret_cast<uint32_t*>(&k), sizeof(k)))
        return 0.0f;
#else
    k = s_pulseKeep;
#endif
    if (k.magic != PULSE_KEEP_MAGIC || k.check != pulseKeepCheck(k)) return 0.0f;
    if (k.pinMode != ((uint32_t)s.pin | ((uint32_t)s.mode << 8))) return 0.0f;
    return isfinite(k.total) && k.total >= 0.0f ? k.total : 0.0f;
}

/// Take and clear the count in one critical section, so a pulse arriving
/// mid-read is counted exactly once — in the next interval rather than
/// neither.
static uint32_t takePulses() {
#if defined(ESP8266)
    noInterrupts();
    const uint32_t n = s_pulses;
    s_pulses = 0;
    interrupts();
#else
    portENTER_CRITICAL(&s_pulseMux);
    const uint32_t n = s_pulses;
    s_pulses = 0;
    portEXIT_CRITICAL(&s_pulseMux);
#endif
    return n;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/// "GPIO12 (D6)" — both ways of writing the same pin, because a wiring mistake
/// is the likeliest reason anyone is reading these lines, and the two
/// numbering schemes are exactly what people mix up.
static void describePin(char* out, size_t n, uint8_t gpio) {
    const char* d = nodecfg::pinLabel(s_hw, s_board, gpio);
    if (d && *d && strcmp(d, "") != 0) {
        // The SuperMini's labels ARE the GPIO numbers; "GPIO4 (4)" says nothing.
        char num[4];
        snprintf(num, sizeof(num), "%u", (unsigned)gpio);
        if (strcmp(d, num) != 0) {
            snprintf(out, n, "GPIO%u (%s)", (unsigned)gpio, d);
            return;
        }
    }
    snprintf(out, n, "GPIO%u", (unsigned)gpio);
}

/// A pin this chip cannot give a sensor. validate() refuses all of these; the
/// check is repeated because a config migrated from the old flat file is run
/// even when it would not validate today (see migrateLegacyWifi()), and a
/// driver must never be pointed at the flash bus.
static bool pinUnusable(uint8_t gpio) {
    return nodecfg::pinRisk(s_hw, gpio) == nodecfg::PIN_FORBIDDEN;
}

static HwSig sigOf(const SensorCfg& s) {
    HwSig h;
    h.type = s.type; h.addr = s.addr; h.pin = s.pin; h.count = s.count;
    h.rx = s.rx; h.tx = s.tx; h.mode = s.mode;
    h.per_pulse = s.per_pulse; h.debounce_us = s.debounce_us;
    return h;
}

/// Same hardware? Metric names are left out on purpose: a renamed ds18b20
/// bus reads the same probes, and needs no re-init. So is `per_pulse`: it is
/// a scale applied at read time from the live config, so a new one needs no
/// re-init — and comparing it with == would re-init (and zero the running
/// total) on the few-ULP drift a float picks up on its JSON round trips
/// between node, file and collector.
static bool sameSensor(const SensorCfg& a, const HwSig& b) {
    return a.type == b.type && a.addr == b.addr && a.pin == b.pin &&
           a.count == b.count && a.rx == b.rx && a.tx == b.tx &&
           a.mode == b.mode && a.debounce_us == b.debounce_us;
}

static bool sameSetup(const NodeConfig& cfg) {
    if (!s_haveSetup) return false;
    const uint8_t k = cfg.sensor_count <= MAX_SENSORS ? cfg.sensor_count : MAX_SENSORS;
    if (k != s_setup.count) return false;
    bool i2c = false;
    for (uint8_t i = 0; i < k; i++) {
        if (!sameSensor(cfg.sensors[i], s_setup.sensors[i])) return false;
        if (nodecfg::sensorIsI2c(cfg.sensors[i].type)) i2c = true;
    }
    if (i2c && (cfg.i2c.sda != s_setup.sda || cfg.i2c.scl != s_setup.scl)) return false;
    return true;
}

static void rememberSetup(const NodeConfig& cfg) {
    const uint8_t k = cfg.sensor_count <= MAX_SENSORS ? cfg.sensor_count : MAX_SENSORS;
    s_setup.count = k;
    s_setup.sda   = cfg.i2c.sda;
    s_setup.scl   = cfg.i2c.scl;
    for (uint8_t i = 0; i < k; i++) s_setup.sensors[i] = sigOf(cfg.sensors[i]);
    s_haveSetup = true;
}

/// Station pressure falls about 12 Pa per metre near sea level, so a node
/// 300 m up reads ~35 hPa below what a forecast quotes. Without the
/// conversion, comparing the node's reading against a forecast's figure
/// compares two different quantities.
static float toSeaLevel(float stationHpa, float tempC, float altitudeM) {
    if (altitudeM == 0.0f || !isfinite(stationHpa) || !isfinite(tempC)) return NAN;
    return stationHpa * powf(1.0f - (0.0065f * altitudeM)
                                    / (tempC + 0.0065f * altitudeM + 273.15f),
                             -5.257f);
}

static void appendDescribe(const char* s) {
    const size_t used = strlen(s_describe);
    if (used + 1 >= sizeof(s_describe)) return;
    strncat(s_describe, s, sizeof(s_describe) - used - 1);
}

// ---------------------------------------------------------------------------
// Tear down
// ---------------------------------------------------------------------------

static void releaseAll() {
    if (s_pulsePin >= 0) {
        detachInterrupt(digitalPinToInterrupt((uint8_t)s_pulsePin));
        s_pulsePin = -1;
    }
    if (s_sdsUp) {
        s_sdsPort.end();
        s_sdsUp = false;
    }
    for (uint8_t i = 0; i < MAX_SENSORS; i++) {
        delete s_entry[i].ds;
        s_entry[i] = EntryState();
    }
    s_sdsPm25 = NAN;
    s_sdsPm10 = NAN;
    s_sdsPos  = 0;
    s_sdsAwake   = false;
    s_sdsFrameMs = 0;
    s_sdsWarmed  = false;
    s_sdsPending = false;
    s_pulses  = 0;
    s_pulseTotal = 0.0f;
    s_bhFresh   = false;
    s_haveSetup = false;
}

void nodeSensorsEnd() {
    // A BH1750 left in continuous mode measures through a deep sleep at
    // ~120 uA; one-shot ones are already down, and a second 0x00 is harmless.
    for (uint8_t i = 0; i < MAX_SENSORS; i++)
        if (s_wireUp && s_entry[i].ok && s_entry[i].type == SensorType::Bh1750)
            bh1750Cmd(s_entry[i].addr, BH1750_CMD_POWER_DOWN);
    releaseAll();
#if !defined(ESP8266)
    if (s_wireUp) Wire.end();
#endif
    s_wireUp = false;
    s_wireSda = s_wireScl = 0xFF;
    s_describe[0] = '\0';
}

// ---------------------------------------------------------------------------
// Bring-up, one entry at a time
// ---------------------------------------------------------------------------

/// A sensor cut off in the middle of a byte (the node restarted, the supply
/// dipped) goes on holding SDA low, waiting for the clocks of the rest of it,
/// and nothing on the bus answers until it gets them. Nine always finish it.
static void freeI2c(uint8_t sda, uint8_t scl) {
    pinMode(sda, INPUT_PULLUP);
    pinMode(scl, INPUT_PULLUP);
    delayMicroseconds(10);
    if (digitalRead(sda) == HIGH) return;
    for (int i = 0; i < 9 && digitalRead(sda) == LOW; i++) {
        digitalWrite(scl, LOW);
        pinMode(scl, OUTPUT);
        delayMicroseconds(5);
        pinMode(scl, INPUT_PULLUP);
        delayMicroseconds(5);
    }
    // STOP: SDA rises while SCL is high.
    digitalWrite(sda, LOW);
    pinMode(sda, OUTPUT);
    delayMicroseconds(5);
    pinMode(sda, INPUT_PULLUP);
    delayMicroseconds(5);
    NS_LOG("[sensor] I2C bus was held low; %s\n",
           digitalRead(sda) == HIGH ? "freed" : "still held");
}

static bool ensureWire(const NodeConfig& cfg) {
    if (pinUnusable(cfg.i2c.sda) || pinUnusable(cfg.i2c.scl)) {
        NS_LOG("[sensor] I2C on GPIO%u/GPIO%u refused: flash bus\n",
                      (unsigned)cfg.i2c.sda, (unsigned)cfg.i2c.scl);
        return false;
    }
    if (s_wireUp && !s_wireSuspect && s_wireSda == cfg.i2c.sda && s_wireScl == cfg.i2c.scl)
        return true;
#if !defined(ESP8266)
    if (s_wireUp) Wire.end();
#endif
    freeI2c(cfg.i2c.sda, cfg.i2c.scl);
    s_wireSuspect = false;
    Wire.begin((int)cfg.i2c.sda, (int)cfg.i2c.scl);
    s_wireUp  = true;
    s_wireSda = cfg.i2c.sda;
    s_wireScl = cfg.i2c.scl;
    // Printed on every bring-up. "No sensor found" and "no sensor found ON
    // THESE TWO PINS" are the same sentence to the firmware and very different
    // ones to whoever is holding the board: the commonest cause is a
    // silkscreen D-number entered as a GPIO, and this line is where it shows.
    char sda[20], scl[20];
    describePin(sda, sizeof(sda), cfg.i2c.sda);
    describePin(scl, sizeof(scl), cfg.i2c.scl);
    NS_LOG("[sensor] I2C on SDA=%s SCL=%s\n", sda, scl);
    return true;
}

/// Breakouts strap the address either way; try the configured one first and
/// then the other, so a board that shipped as 0x77 works untouched. addr 0
/// ("probe both") starts at 0x76, as node/ always did.
static void addrCandidates(uint8_t addr, uint8_t a, uint8_t b, uint8_t out[2]) {
    out[0] = (addr == b) ? b : a;
    out[1] = (out[0] == a) ? b : a;
}

static bool beginBmx(EntryState& e, const SensorCfg& s, const NodeConfig& cfg) {
    uint8_t cand[2];
    addrCandidates(s.addr, 0x76, 0x77, cand);
    for (uint8_t i = 0; i < 2; i++) {
        if (s_bmx.begin(cand[i], &Wire)) {
            e.addr = cand[i];
            NS_LOG("[sensor] %s at 0x%02X\n", s_bmx.isBME280() ? "BME280" : "BMP280",
                          cand[i]);
            return true;
        }
    }
    char sda[20], scl[20];
    describePin(sda, sizeof(sda), cfg.i2c.sda);
    describePin(scl, sizeof(scl), cfg.i2c.scl);
    NS_LOG("[sensor] no BME280/BMP280 at 0x%02X or 0x%02X (SDA=%s SCL=%s)\n",
                  cand[0], cand[1], sda, scl);
    return false;
}

static bool beginBme688(EntryState& e, const SensorCfg& s, const NodeConfig& cfg) {
    uint8_t cand[2];
    addrCandidates(s.addr, 0x76, 0x77, cand);
    for (uint8_t i = 0; i < 2; i++) {
        if (s_bme688.begin(cand[i], &Wire)) {
            e.addr = cand[i];
            NS_LOG("[sensor] BME688 at 0x%02X\n", cand[i]);
            return true;
        }
    }
    char sda[20], scl[20];
    describePin(sda, sizeof(sda), cfg.i2c.sda);
    describePin(scl, sizeof(scl), cfg.i2c.scl);
    NS_LOG("[sensor] no BME680/BME688 at 0x%02X or 0x%02X (SDA=%s SCL=%s)\n",
                  cand[0], cand[1], sda, scl);
    return false;
}

static bool beginBh1750(EntryState& e, const SensorCfg& s, const NodeConfig& cfg) {
    // ADDR low is 0x23, ADDR high 0x5C. The configured one first, then the
    // other, for the same reason as the BMx280.
    uint8_t cand[2];
    addrCandidates(s.addr, 0x23, 0x5C, cand);
    const bool once = bh1750OneShot(cfg);
    for (uint8_t i = 0; i < 2; i++) {
        if (once) {
            // Presence only, and the state it should sleep in: the read
            // powers it on and measures. No wait here at all.
            if (!bh1750Cmd(cand[i], BH1750_CMD_POWER_DOWN)) continue;
        } else {
            if (!bh1750Cmd(cand[i], BH1750_CMD_POWER_ON)) continue;
            if (!bh1750Cmd(cand[i], BH1750_CMD_CONT_HRES)) continue;
            // The first continuous measurement: until it completes the data
            // register holds nothing worth reading.
            waitMeasure(BH1750_HRES_MAX_MS + 20);
        }
        e.addr    = cand[i];
        s_bhFresh = false;
        if (once) NS_LOG("[sensor] BH1750 at 0x%02X, one-shot\n", cand[i]);
        else      NS_LOG("[sensor] BH1750 at 0x%02X, continuous\n", cand[i]);
        return true;
    }
    char sda[20], scl[20];
    describePin(sda, sizeof(sda), cfg.i2c.sda);
    describePin(scl, sizeof(scl), cfg.i2c.scl);
    NS_LOG("[sensor] no BH1750 at 0x%02X or 0x%02X (SDA=%s SCL=%s)\n",
                  cand[0], cand[1], sda, scl);
    return false;
}

static bool beginDs(EntryState& e, const SensorCfg& s) {
    char pin[20];
    describePin(pin, sizeof(pin), s.pin);
    if (pinUnusable(s.pin)) {
        NS_LOG("[sensor] DS18B20 on %s refused: flash bus\n", pin);
        return false;
    }
    if (!e.ds) e.ds = new (std::nothrow) DS18B20_Mini();
    if (!e.ds) return false;
    if (e.ok) {
        // Up, but with fewer probes than the config expects: look again, and
        // take the new list only when it is longer. A search that went wrong
        // must not cost the probes that answer.
        DS18B20_Mini again;
        if (again.begin(s.pin) && again.deviceCount() > e.found) {
            *e.ds   = again;
            e.found = (uint8_t)again.deviceCount();
            NS_LOG("[sensor] DS18B20 on %s: now %u of %u\n", pin, (unsigned)e.found,
                   (unsigned)s.count);
        }
        return true;
    }
    if (!e.ds->begin(s.pin)) {
        NS_LOG("[sensor] no DS18B20 on %s (4.7k pull-up to 3V3 fitted?)\n", pin);
        e.found = 0;
        return false;
    }
    e.found = (uint8_t)e.ds->deviceCount();
    NS_LOG("[sensor] DS18B20 x%u on %s (%u expected)\n",
                  (unsigned)e.found, pin, (unsigned)s.count);
    return true;
}

/// How much earlier than its warm-up a sleeping SDS011 is woken. Frames come
/// once a second and the node's loop is not to the millisecond, so a wake at
/// exactly warmup_s would usually leave the newest frame just short of it at
/// send time and the read would slip to the next send.
const uint32_t SDS_WAKE_LEAD_MS = 5000;

/// Put the SDS011 to work (fan and laser on) or to sleep. The datasheet's
/// "set sleep and work" query, 0xB4 / 0x06, as a set (0x01), for every
/// sensor (device id FF FF). It answers with an AA C5 frame, which
/// drainSds() steps over: it only keeps AA C0 measurement frames.
/// One "set" command (0xB4 / `cmd`, data byte `value`) to every sensor
/// (device id FF FF).
static void sdsSet(uint8_t cmd, uint8_t value) {
    uint8_t c[19] = {0xAA, 0xB4, cmd, 0x01, value,
                     0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0, 0xAB};
    uint8_t sum = 0;
    for (int i = 2; i <= 16; i++) sum += c[i];
    c[17] = sum;
    s_sdsPort.write(c, sizeof(c));
}

/// Ask a "query" (0xB4 / `cmd`, mode 0x00) and wait up to `ms` for its
/// AA C5 `cmd` answer, stepping over measurement frames; the setting's value
/// (byte 4), or -1 when nothing answered.
static int sdsQuery(uint8_t cmd, uint32_t ms) {
    uint8_t c[19] = {0xAA, 0xB4, cmd, 0x00, 0,
                     0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0, 0xAB};
    uint8_t sum = 0;
    for (int i = 2; i <= 16; i++) sum += c[i];
    c[17] = sum;
    while (s_sdsPort.available()) s_sdsPort.read();
    s_sdsPort.write(c, sizeof(c));
    uint8_t f[10];
    uint8_t pos = 0;
    const uint32_t t0 = millis();
    while ((uint32_t)(millis() - t0) < ms) {
        if (!s_sdsPort.available()) { delay(2); continue; }
        const uint8_t b = (uint8_t)s_sdsPort.read();
        s_sdsDiag.bytes++;
        if (pos == 0 && b != 0xAA) continue;
        f[pos++] = b;
        if (pos < sizeof(f)) continue;
        pos = 0;
        if (f[1] != 0xC5 || f[2] != cmd || f[9] != 0xAB) continue;
        uint8_t fs = 0;
        for (int i = 2; i <= 7; i++) fs += f[i];
        if (fs == f[8]) return f[4];
    }
    return -1;
}

static void sdsSetWorking(bool work) {
    sdsSet(0x06, work ? 1 : 0);
    const uint32_t now = millis();
    s_sdsCmdMs = now;
    if (work && !s_sdsAwake) {
        s_sdsWokeMs = now;
        s_sdsPos    = 0;
        s_sdsWarmed = false;
    }
    s_sdsAwake = work;
    if (!work) {
        s_sdsPm25 = NAN;
        s_sdsPm10 = NAN;
    }
}

static bool beginSds(const SensorCfg& s) {
    if (pinUnusable(s.rx) || pinUnusable(s.tx) ||
        !nodecfg::pinHasInterrupt(s_hw, s.rx)) {
        NS_LOG("[sensor] SDS011 on RX=GPIO%u TX=GPIO%u refused\n",
                      (unsigned)s.rx, (unsigned)s.tx);
        return false;
    }
    if (!s_sdsUp) {
#if defined(ESP8266)
        s_sdsPort.begin(9600, SWSERIAL_8N1, s.rx, s.tx, false);
#else
        s_sdsPort.begin(9600, SERIAL_8N1, s.rx, s.tx);
#endif
        s_sdsUp = true;
    }
    // Awake to start with, whatever it was left in: the first send reads
    // every entry (sensorDue() at tick 0), and a sensor that sleeps between
    // readings is put back to sleep after that one.
    s_sdsAwake = false;
    sdsSetWorking(true);
    // Streaming, whatever it was left in. Both settings live in the SDS011's
    // own flash and survive a power cycle, and the collector's SDS011 plugin
    // writes a working period of 1 minute by default: a sensor that was ever
    // wired to the collector then sends one frame a minute, and in query mode
    // none at all. This node reads a frame a second and wants one under 5 s
    // old at send time (sdsWarm()), so either one silences pm25/pm10 for
    // good. Continuous (period 0) and active reporting; the node does its own
    // sleeping with the work/sleep command (sdsSetWorking()).
    //
    // Asked first and written only when the sensor says it is wrong: each
    // set is a write to its flash, and the ESP-NOW node comes through here on
    // every wake. After the wake above, and given a moment and a second try,
    // because a sensor that was asleep can miss the first command. One that
    // never answers is left alone: a write it could not hear would only be
    // repeated on every wake.
    delay(200);
    for (uint8_t cmd : {(uint8_t)0x02, (uint8_t)0x08}) {   // reporting mode, period
        int v = sdsQuery(cmd, 400);
        if (v < 0) v = sdsQuery(cmd, 400);
        if (cmd == 0x02) s_sdsDiag.reportMode = (int16_t)v;
        else             s_sdsDiag.period     = (int16_t)v;
        if (v > 0) {
            NS_LOG("[sensor] SDS011 setting 0x%02X was %d; set to 0\n", (unsigned)cmd, v);
            sdsSet(cmd, 0);
            delay(100);
            // What it is now, for the diagnostics page; the log line above
            // keeps what it was.
            if (cmd == 0x02) s_sdsDiag.reportMode = 0;
            else             s_sdsDiag.period     = 0;
        } else if (v < 0) {
            NS_LOG("[sensor] SDS011 did not answer query 0x%02X\n", (unsigned)cmd);
        }
    }
    // No handshake to confirm: the SDS011 streams a frame a second while it
    // works. The port being up is "ok"; whether a valid frame arrives decides
    // whether pm25/pm10 are published.
    char rx[20], tx[20];
    describePin(rx, sizeof(rx), s.rx);
    describePin(tx, sizeof(tx), s.tx);
    NS_LOG("[sensor] SDS011 listening on RX=%s TX=%s\n", rx, tx);
    return true;
}

static bool beginPulse(const SensorCfg& s) {
    char pin[20];
    describePin(pin, sizeof(pin), s.pin);
    if (pinUnusable(s.pin) || !nodecfg::pinHasInterrupt(s_hw, s.pin)) {
        NS_LOG("[sensor] pulse input on %s refused: no interrupt\n", pin);
        return false;
    }
    if (s_pulsePin < 0) {
        s_debounceUs = s.debounce_us;
        pinMode(s.pin, INPUT_PULLUP);
        attachInterrupt(digitalPinToInterrupt(s.pin), pulseIsr, FALLING);
        s_pulsePin    = (int8_t)s.pin;
        s_lastDrainMs = millis();
        s_pulseTotal  = loadPulseTotal(s);
    }
    NS_LOG("[sensor] pulse input on %s (%s, %g per pulse, %lu us debounce)\n",
                  pin, nodecfg::pulseModeName(s.mode), (double)s.per_pulse,
                  (unsigned long)s.debounce_us);
    return true;
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

int nodeSensorsBegin(const NodeConfig& cfg) {
    s_hw    = cfg.hw;
    s_board = cfg.board;

    if (!sameSetup(cfg)) {
        // A different set: release every interrupt, port and bus object the
        // old one held BEFORE anything new claims a pin.
        releaseAll();
        rememberSetup(cfg);
    }

    const uint8_t k = s_setup.count;
    bool wireOk = true, wireTried = false;
    int ok = 0;
    for (uint8_t i = 0; i < k; i++) {
        const SensorCfg& s = cfg.sensors[i];
        EntryState& e = s_entry[i];
        e.type = s.type;
        const bool fewer = s.type == SensorType::Ds18b20 && e.found < s.count;
        if (e.ok && !fewer) { ok++; continue; }   // answered before: nothing to retry

        if (nodecfg::sensorIsI2c(s.type)) {
            if (!wireTried) { wireOk = ensureWire(cfg); wireTried = true; }
            if (!wireOk) continue;
        }
        switch (s.type) {
            case SensorType::Bmx280:  e.ok = beginBmx(e, s, cfg);    break;
            case SensorType::Bme688:  e.ok = beginBme688(e, s, cfg); break;
            case SensorType::Bh1750:  e.ok = beginBh1750(e, s, cfg); break;
            case SensorType::Ds18b20: e.ok = beginDs(e, s);          break;
            case SensorType::Sds011:  e.ok = beginSds(s);            break;
            case SensorType::Pulse:   e.ok = beginPulse(s);          break;
            default: break;
        }
        if (e.ok) ok++;
    }

    // "bmx280@0x76 ok, ds18b20x2@GPIO12 ok, pulse@GPIO4 rain"
    s_describe[0] = '\0';
    for (uint8_t i = 0; i < k; i++) {
        const SensorCfg& s = cfg.sensors[i];
        const EntryState& e = s_entry[i];
        char part[40];
        const char* tn = nodecfg::sensorTypeName(s.type);
        switch (s.type) {
            case SensorType::Bmx280:
            case SensorType::Bme688:
            case SensorType::Bh1750:
                snprintf(part, sizeof(part), "%s@0x%02X %s", tn,
                         (unsigned)(e.ok ? e.addr : s.addr), e.ok ? "ok" : "missing");
                break;
            case SensorType::Ds18b20:
                snprintf(part, sizeof(part), "%sx%u@GPIO%u %s", tn, (unsigned)e.found,
                         (unsigned)s.pin, e.ok ? "ok" : "missing");
                break;
            case SensorType::Sds011:
                snprintf(part, sizeof(part), "%s@GPIO%u %s", tn, (unsigned)s.rx,
                         e.ok ? "ok" : "refused");
                break;
            case SensorType::Pulse:
                snprintf(part, sizeof(part), "%s@GPIO%u %s", tn, (unsigned)s.pin,
                         e.ok ? nodecfg::pulseModeName(s.mode) : "refused");
                break;
            default:
                snprintf(part, sizeof(part), "?");
                break;
        }
        if (i) appendDescribe(", ");
        appendDescribe(part);
    }
    return ok;
}

bool nodeSensorsReady() {
    for (uint8_t i = 0; i < s_setup.count && i < MAX_SENSORS; i++)
        if (s_entry[i].ok) return true;
    return false;
}

int nodeSensorsUp() {
    int n = 0;
    for (uint8_t i = 0; i < s_setup.count && i < MAX_SENSORS; i++) {
        const EntryState& e = s_entry[i];
        if (e.ok && !(e.type == SensorType::Ds18b20 && e.found < s_setup.sensors[i].count)) n++;
    }
    return n;
}

const char* nodeSensorsDescribe() { return s_describe[0] ? s_describe : "none"; }

void nodeSensorsSetWait(void (*wait)(uint32_t ms)) { s_waitConv = wait; }

int nodeSensorsDiag(NodeSensorDiag* out, int maxOut) {
    int n = 0;
    for (uint8_t i = 0; i < s_setup.count && i < MAX_SENSORS && n < maxOut; i++) {
        const EntryState& e = s_entry[i];
        NodeSensorDiag& d = out[n++];
        d.type     = nodecfg::sensorTypeName(e.type);
        d.ok       = e.ok;
        d.addr     = e.addr;
        d.found    = e.found;
        d.reads    = e.reads;
        d.empty    = e.empty;
        d.lastOkMs = e.lastOkMs;
    }
    return n;
}

const NodeSdsDiag& nodeSensorsSdsDiag() {
    s_sdsDiag.up      = s_sdsUp;
    s_sdsDiag.awake   = s_sdsAwake;
    s_sdsDiag.warmed  = s_sdsWarmed;
    s_sdsDiag.pending = s_sdsPending;
    s_sdsDiag.wokeMs  = s_sdsWokeMs;
    s_sdsDiag.frameMs = s_sdsFrameMs;
    return s_sdsDiag;
}

// ---------------------------------------------------------------------------
// Read
// ---------------------------------------------------------------------------

/// Drain whatever the SDS011 sent since the last read and keep the newest
/// complete frame. It streams at 1 Hz and a node reads once a minute, so the
/// buffer holds many; the latest is the one to send. Frame: AA C0 pm25L pm25H
/// pm10L pm10H id1 id2 sum AB, values in tenths of a ug/m3 — matching the
/// collector's SDS011 plugin.
static void drainSds(uint8_t warmupS) {
    while (s_sdsPort.available()) {
        const uint8_t b = (uint8_t)s_sdsPort.read();
        s_sdsDiag.bytes++;
        if (s_sdsPos == 0 && b != 0xAA) continue;
        s_sdsFrame[s_sdsPos++] = b;
        if (s_sdsPos < sizeof(s_sdsFrame)) continue;
        s_sdsPos = 0;
        if (s_sdsFrame[1] != 0xC0 || s_sdsFrame[9] != 0xAB) {
            s_sdsDiag.other++;                         // a reply, or misaligned
            continue;
        }
        uint8_t sum = 0;
        for (int i = 2; i <= 7; i++) sum += s_sdsFrame[i];
        if (sum != s_sdsFrame[8]) { s_sdsDiag.badSum++; continue; }   // corrupt frame, drop it
        s_sdsDiag.frames++;
        s_sdsPm25 = (float)((s_sdsFrame[3] << 8) | s_sdsFrame[2]) / 10.0f;
        s_sdsPm10 = (float)((s_sdsFrame[5] << 8) | s_sdsFrame[4]) / 10.0f;
        s_sdsFrameMs = millis();
        // Unsigned is right here: the wake was at most a warm-up and some
        // seconds ago whenever this is still being decided.
        if (!s_sdsWarmed && s_sdsAwake &&
            (uint32_t)(s_sdsFrameMs - s_sdsWokeMs) >= (uint32_t)warmupS * 1000u)
            s_sdsWarmed = true;
    }
}

/// Has the fan run its warm-up, and is the newest frame from after it? A
/// frame from the first seconds after waking is the sensor still clearing
/// the chamber, and a frame older than a few seconds is from before a stall.
static bool sdsWarm() {
    if (!s_sdsAwake || !s_sdsWarmed || !isfinite(s_sdsPm25)) return false;
    return (uint32_t)(millis() - s_sdsFrameMs) < 5000u;
}

/// A due read that has waited this long past its warm-up with no usable frame
/// is given up: the sensor is unplugged or stalled, and keeping it awake for
/// ever waiting on it would undo the point of sleeping it.
static bool sdsGiveUp(const SensorCfg& s) {
    return (uint32_t)(millis() - s_sdsWokeMs) > (uint32_t)s.warmup_s * 1000u + SDS_WAKE_LEAD_MS + 30000u;
}

/// One entry's values, in the order sensorTypeMetricIds() lists them (for a
/// ds18b20, probe by probe). NAN for anything it could not produce.
static uint8_t readEntry(uint8_t si, const SensorCfg& s, float altitude, bool bhOnce, float* v,
                         uint8_t cap) {
    EntryState& e = s_entry[si];
    for (uint8_t i = 0; i < cap; i++) v[i] = NAN;
    switch (s.type) {
        case SensorType::Bmx280: {
            if (!s_bmx.measure()) return 4;   // forced mode: all four stay NAN
            const float t  = s_bmx.readTemperature();
            const float pa = s_bmx.readPressure();
            const float hPa = isfinite(pa) ? pa / 100.0f : NAN;
            v[0] = t;
            v[1] = s_bmx.readHumidity();   // NAN on a BMP280
            v[2] = hPa;
            v[3] = toSeaLevel(hPa, t, altitude);
            return 4;
        }
        case SensorType::Bme688: {
            if (!s_bme688.performReading()) return 5;
            const float hPa = s_bme688.pressure / 100.0f;
            v[0] = s_bme688.temperature;
            v[1] = s_bme688.humidity;
            v[2] = hPa;
            v[3] = toSeaLevel(hPa, s_bme688.temperature, altitude);
            // 0 is the driver's "no valid gas reading", not zero ohms.
            v[4] = s_bme688.gas_resistance > 0.0f ? s_bme688.gas_resistance : NAN;
            return 5;
        }
        case SensorType::Bh1750: {
            // One-shot: only a measurement nodeSensorsRead() started (and
            // waited out) this time. Otherwise the register holds the last
            // wake's value, or nothing after a power-on.
            if (bhOnce) {
                if (!s_bhFresh) return 1;
                s_bhFresh = false;
            }
            Wire.requestFrom((uint8_t)e.addr, (uint8_t)2);
            if (Wire.available() >= 2) {
                // Two separate statements on purpose: `(read() << 8) | read()`
                // leaves the operand order unsequenced, and a right-first
                // evaluation swaps the bytes into a value that still looks
                // like a plausible lux reading.
                const uint8_t hi = (uint8_t)Wire.read();
                const uint8_t lo = (uint8_t)Wire.read();
                v[0] = (float)(((uint16_t)hi << 8) | lo) / BH1750_DIVIDER;
            }
            // Continuous mode is lost when the supply dips, and the register
            // then reads 0 lx, which looks like night. Asked for again after
            // every read: by the next one (10 s at the least) it has long
            // measured.
            if (!bhOnce) {
                bh1750Cmd(e.addr, BH1750_CMD_POWER_ON);
                bh1750Cmd(e.addr, BH1750_CMD_CONT_HRES);
            }
            return 1;
        }
        case SensorType::Sds011:
            drainSds(s.warmup_s);
            if (!sdsWarm()) return 2;           // both stay NAN: not yet
            v[0] = s_sdsPm25;
            v[1] = s_sdsPm10;
            // Used up: the next send needs a frame of its own, never this one
            // again (a sensor asleep since sends no new one).
            s_sdsPm25 = NAN;
            s_sdsPm10 = NAN;
            return 2;
        case SensorType::Pulse: {
            const uint32_t pulses  = takePulses();
            const uint32_t nowMs   = millis();
            const uint32_t elapsed = nowMs - s_lastDrainMs;   // wrap-safe
            s_lastDrainMs = nowMs;
            const float units = (float)pulses * s.per_pulse;
            s_pulseTotal += units;
            savePulseTotal(s);
            // Rate as an average over the interval just ended, not
            // extrapolated from the gap between the last two pulses: one tip
            // near the deadline is not a downpour.
            float rate = NAN;
            if (elapsed > 0) {
                rate = (s.mode == PulseMode::Rain)
                           ? units * 3600000.0f / (float)elapsed    // mm per hour
                           : units * 60000.0f / (float)elapsed;     // litres per minute
            }
            v[0] = rate;
            v[1] = s_pulseTotal;
            return 2;
        }
        case SensorType::Ds18b20: {
            // The probes were asked to convert by nodeSensorsRead(), which
            // waited out the conversion once for every bus.
            const uint8_t n = s.count < cap ? s.count : cap;
            for (uint8_t p = 0; p < n && p < e.found; p++) {
                const float t = e.ds->getTempC(p);
                // The driver reports a missing probe as -127, which is a
                // plausible-looking float the collector would happily store.
                if (t > DS18B20_Mini::DISCONNECTED + 0.5f) v[p] = t;
            }
            return n;
        }
        default:
            return 0;
    }
}

/// Is entry `i` read this send? Due by its own interval, or an SDS011 whose
/// due read is still waiting for its warm-up.
static bool entryDue(const NodeConfig& cfg, uint8_t i, uint32_t tick) {
    if (nodecfg::sensorDue(cfg, i, tick)) return true;
    return cfg.sensors[i].type == SensorType::Sds011 && s_sdsPending;
}

int nodeSensorsRead(const NodeConfig& cfg, NodeReading* out, int maxOut, uint32_t tick) {
    if (!out || maxOut <= 0) return 0;

    nodecfg::MetricSlot slots[nodecfg::MAX_METRIC_SLOTS];
    const uint8_t total = nodecfg::listMetrics(cfg, slots, nodecfg::MAX_METRIC_SLOTS, false);
    const uint8_t nslots = total < nodecfg::MAX_METRIC_SLOTS ? total : nodecfg::MAX_METRIC_SLOTS;

    const uint8_t k = cfg.sensor_count <= MAX_SENSORS ? cfg.sensor_count : MAX_SENSORS;

    // Every 1-Wire bus converts at once, and the wait is paid once. The
    // driver's requestTemperatures() does not wait, and reading straight after
    // it returns the PREVIOUS conversion — 85 °C, the power-on value, on the
    // first cycle after boot. The collector's DS18B20 plugin waits; so does
    // this — through the node's hook when it has one (NodeSensors.h: the
    // ESP-NOW node light-sleeps it on a battery), else with delay().
    //
    // A one-shot BH1750 (see BH1750_CMD_ONCE_HRES) is started here too, so a
    // node with both waits once, for the longer of the two.
    uint32_t convMs = 0;
    const bool bhOnce = bh1750OneShot(cfg);
    for (uint8_t i = 0; i < k; i++) {
        EntryState& e = s_entry[i];
        if (e.type != cfg.sensors[i].type || !e.ok) continue;
        if (!entryDue(cfg, i, tick)) continue;
        if (e.type == SensorType::Ds18b20) {
            if (!e.ds || e.found == 0) continue;
            e.ds->requestTemperatures();
            if (e.ds->conversionTimeMs() > convMs) convMs = e.ds->conversionTimeMs();
        } else if (e.type == SensorType::Bh1750 && bhOnce) {
            s_bhFresh = bh1750Cmd(e.addr, BH1750_CMD_POWER_ON) &&
                        bh1750Cmd(e.addr, BH1750_CMD_ONCE_HRES);
            if (s_bhFresh && BH1750_HRES_MAX_MS > convMs) convMs = BH1750_HRES_MAX_MS;
        }
    }
    if (convMs) waitMeasure(convMs);

    int n = 0;
    uint8_t si = 0;
    uint8_t slot = 0;
    for (; si < k; si++) {
        const SensorCfg& s = cfg.sensors[si];
        const EntryState& e = s_entry[si];
        // Skip an entry that is not the one begin() set up (the list changed
        // without a new nodeSensorsBegin()), that is not answering, or whose
        // interval has not come round.
        const bool live = (e.type == s.type) && e.ok && entryDue(cfg, si, tick);

        float v[nodecfg::DS_MAX_COUNT];
        uint8_t nv = 0;
        if (live) {
            nv = readEntry(si, s, cfg.altitude_m, bhOnce, v, (uint8_t)(sizeof(v) / sizeof(v[0])));
            bool any = false;
            for (uint8_t q = 0; q < nv; q++) if (isfinite(v[q])) any = true;
            EntryState& es = s_entry[si];
            if (any) { es.reads++; es.misses = 0; es.lastOkMs = millis(); }
            else {
                es.empty++;
                if (es.misses < 0xFF) es.misses++;
                // An SDS011 has its own rules (warm-up, sdsGiveUp()) and a
                // pulse input always reads.
                const bool bus = nodecfg::sensorIsI2c(s.type);
                if (es.misses >= REBEGIN_AFTER && (bus || s.type == SensorType::Ds18b20)) {
                    es.ok     = false;   // the next nodeSensorsBegin() starts it again
                    es.misses = 0;
                    if (bus) s_wireSuspect = true;
                    NS_LOG("[sensor] %s gave nothing %u times in a row; starting it again\n",
                           nodecfg::sensorTypeName(s.type), (unsigned)REBEGIN_AFTER);
                }
            }
        }

        if (live && s.type == SensorType::Sds011) {
            const bool got = nv >= 2 && isfinite(v[0]);
            s_sdsPending = !got && !sdsGiveUp(s);
            if (got) {
                s_sdsDiag.used++;
                s_sdsDiag.pm25 = v[0];
                s_sdsDiag.pm10 = v[1];
            }
            if (!got && !s_sdsPending) {
                s_sdsDiag.giveUps++;
                NS_LOG("[sensor] SDS011 sent nothing usable in %us; skipped\n",
                       (unsigned)s.warmup_s + 30u);
            }
            // Read (or given up on): back to sleep until the next one is due.
            if (!s_sdsPending && nodecfg::sdsSleeps(cfg, s) && s_sdsAwake)
                sdsSetWorking(false);
        }

        // The slots of this entry, in order: the k-th of them is v[k].
        uint8_t j = 0;
        while (slot < nslots && slots[slot].sensor == si) {
            const nodecfg::MetricSlot& m = slots[slot];
            slot++;
            const uint8_t idx = j++;
            if (!live || idx >= nv) continue;
            if (m.needsAltitude && cfg.altitude_m == 0.0f) continue;
            if (!isfinite(v[idx])) continue;   // omit rather than send a NaN
            if (n >= maxOut) continue;
            NodeReading& r = out[n++];
            r.metricId = m.id;
            r.index    = m.index;
            r.value    = v[idx];
            memcpy(r.name, m.name, sizeof(r.name));
            r.name[sizeof(r.name) - 1] = '\0';
            r.unit     = m.unit;
        }
    }
    return n;
}

void nodeSensorsIdle(const NodeConfig& cfg, uint32_t nextTick, uint32_t msToNext) {
    if (!s_sdsUp) return;
    const uint8_t k = cfg.sensor_count <= MAX_SENSORS ? cfg.sensor_count : MAX_SENSORS;
    for (uint8_t i = 0; i < k; i++) {
        const SensorCfg& s = cfg.sensors[i];
        if (s.type != SensorType::Sds011) continue;
        if (s_entry[i].type != s.type || !s_entry[i].ok) return;

        // Frames are taken as they come, so each one's arrival time is real
        // (the warm-up test needs it) and the port's buffer never overflows.
        if (s_sdsAwake) drainSds(s.warmup_s);

        // Due within its warm-up: not only the next send but any send that
        // close. With a node interval shorter than the warm-up (10 s against
        // 30 s) the next send is never more than one interval away, so
        // looking at it alone woke the fan one interval ahead instead of a
        // warm-up ahead, and every read waited out the rest of the warm-up
        // as empty sends.
        const uint32_t leadMs = (uint32_t)s.warmup_s * 1000u + SDS_WAKE_LEAD_MS;
        const uint32_t ivMs   = (uint32_t)cfg.interval_s * 1000u;
        bool dueSoon = false;
        for (uint32_t k = 0, at = msToNext; at <= leadMs; k++, at += ivMs) {
            if (nodecfg::sensorDue(cfg, i, nextTick + k)) { dueSoon = true; break; }
            if (ivMs == 0) break;
        }
        const bool sleeps = nodecfg::sdsSleeps(cfg, s);
        const bool wanted = !sleeps || s_sdsPending || dueSoon;
        const uint32_t now = millis();
        if (wanted && !s_sdsAwake) {
            sdsSetWorking(true);
        } else if (wanted && (uint32_t)(now - s_sdsFrameMs) > 5000u &&
                   (uint32_t)(now - s_sdsCmdMs) > 5000u) {
            // Awake by our account but silent: a sensor that was asleep can
            // miss the first command. Ask again, without resetting the
            // warm-up clock — it may well have been running all along.
            sdsSetWorking(true);
        } else if (!wanted && s_sdsAwake) {
            // A config change made it a sleeper between reads.
            sdsSetWorking(false);
        }
        return;   // one sds011 per node (§1.2)
    }
}
