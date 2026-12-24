// Host tests for what DS18B20_Mini and BME280_Mini take for a measurement.
#include "check.h"
#include <Wire.h>

// The 1-Wire half needs pins; nothing here drives one.
#define portDISABLE_INTERRUPTS()
#define portENABLE_INTERRUPTS()
#ifndef INPUT_PULLUP
#  define INPUT_PULLUP 2
#endif
#ifndef constrain
#  define constrain(x, lo, hi) ((x) < (lo) ? (lo) : ((x) > (hi) ? (hi) : (x)))
#endif
#include "src/drivers/DS18B20_Mini.h"
#include "src/drivers/BME280_Mini.h"

static void seal(uint8_t* d) {
    uint8_t crc = 0;
    for (int i = 0; i < 8; i++) {
        uint8_t b = d[i];
        for (int j = 0; j < 8; j++) {
            const uint8_t mix = (crc ^ b) & 1;
            crc >>= 1;
            if (mix) crc ^= 0x8C;
            b >>= 1;
        }
    }
    d[8] = crc;
}

static void test_a_shorted_bus_is_not_zero_degrees() {
    uint8_t zeros[9] = {0};                               // and its CRC is right
    CHECK(!DS18B20_Mini::scratchpadOk(zeros));
    uint8_t zeroC[9] = {0x00, 0x00, 0, 0, 0x7F, 0xFF, 0x10, 0x10};
    seal(zeroC);
    CHECK(DS18B20_Mini::scratchpadOk(zeroC));             // a real 0.0 °C
    zeroC[8] ^= 1;
    CHECK(!DS18B20_Mini::scratchpadOk(zeroC));
}

static void test_the_power_on_value_is_not_85_degrees() {
    uint8_t d[9] = {0x50, 0x05, 0, 0, 0x7F, 0xFF, 0x0C, 0x10};
    seal(d);
    CHECK(!DS18B20_Mini::scratchpadOk(d));
    d[6] = 0x10;                                          // converted: a real 85.0 °C
    seal(d);
    CHECK(DS18B20_Mini::scratchpadOk(d));
    uint8_t s20[9] = {0xAA, 0x00, 0, 0, 0xFF, 0xFF, 0x0C, 0x10};
    seal(s20);
    CHECK(!DS18B20_Mini::scratchpadOk(s20));
}

static void test_humidity_comes_back_after_a_supply_dip() {
    TwoWire w;
    w.addr = 0x76;
    w.regs[0xD0] = 0x60;
    BME280_Mini b;
    CHECK(b.begin(0x76, &w));
    w.regs[0xF2] = 0;                                     // the chip reset itself
    w.regs[0xF4] = 0;
    CHECK(b.measure());
    CHECK_EQ(w.regs[0xF2], 1);
}

int main() {
    RUN(test_a_shorted_bus_is_not_zero_degrees);
    RUN(test_the_power_on_value_is_not_85_degrees);
    RUN(test_humidity_comes_back_after_a_supply_dip);
    return SUMMARY();
}
