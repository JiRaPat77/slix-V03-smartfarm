#pragma once
#include <Arduino.h>
#include <Wire.h>
#include <math.h>
#include <string.h>
#include "config.h"

// =============================================================================
// Sensirion SPS30 I2C Driver
// Reference: Sensirion_SPS30_Particulate_Matter_Sensor_v0.9_D1__1_.pdf
//   - I2C Address : 0x69 (max 100 kHz, no clock stretching)
//   - Pin 4 (SEL) : MUST be pulled to GND before power-up to enable I2C mode
//   - Measurements: 10 IEEE754 big-endian floats (60 bytes with CRC-8)
// =============================================================================

struct SPS30Data {
    // Mass Concentration [ug/m3] (0 - 1000 ug/m3)
    float mc_1p0;
    float mc_2p5;
    float mc_4p0;
    float mc_10p0;

    // Number Concentration [#/cm3] (0 - 3000 #/cm3)
    float nc_0p5;
    float nc_1p0;
    float nc_2p5;
    float nc_4p0;
    float nc_10p0;

    // Typical Particle Size [um]
    float typical_particle_size;

    bool valid;
    unsigned long lastUpdateMs;
};

class SPS30Sensor {
public:
    SPS30Sensor(uint8_t i2cAddr = SPS30_I2C_ADDR)
        : _wire(nullptr), _addr(i2cAddr), _online(false), _failCount(0),
          _lastPollMs(0), _lastInitAttemptMs(0) {
        memset(&_data, 0, sizeof(_data));
    }

    // Sensirion CRC-8 (Polynomial 0x31, Init 0xFF, Final XOR 0x00)
    // Datasheet p.13 example: calcCrc({0xBE, 0xEF}) == 0x92
    static uint8_t calcCrc(const uint8_t data[2]) {
        uint8_t crc = 0xFF;
        for (int i = 0; i < 2; i++) {
            crc ^= data[i];
            for (uint8_t bit = 8; bit > 0; --bit) {
                if (crc & 0x80) {
                    crc = (uint8_t)((crc << 1) ^ 0x31u);
                } else {
                    crc = (uint8_t)(crc << 1);
                }
            }
        }
        return crc;
    }

    bool begin(TwoWire &wire) {
        _wire = &wire;
        _lastInitAttemptMs = millis();

        // Start continuous measurement in IEEE754 float mode (0x03, 0x00)
        if (!startMeasurement()) {
            _online = false;
            return false;
        }

        _online = true;
        _failCount = 0;
        return true;
    }

    // CMD 0x0010: Start Measurement (Measurement-Mode = 0x03 IEEE754 float)
    bool startMeasurement() {
        if (!_wire) return false;
        uint8_t payload[2] = { 0x03, 0x00 };
        uint8_t crc = calcCrc(payload);

        _wire->beginTransmission(_addr);
        _wire->write(0x00);
        _wire->write(0x10);
        _wire->write(payload[0]);
        _wire->write(payload[1]);
        _wire->write(crc);
        return (_wire->endTransmission() == 0);
    }

    // CMD 0x0104: Stop Measurement (return to Idle-Mode)
    bool stopMeasurement() {
        return sendPointer(0x0104);
    }

    // CMD 0x5607: Start Manual Fan Cleaning (accelerates fan for 10 s)
    bool startFanCleaning() {
        return sendPointer(0x5607);
    }

    // CMD 0xD304: Soft Reset
    bool softReset() {
        return sendPointer(0xD304);
    }

    // CMD 0x0202: Read Data-Ready Flag
    bool readDataReady(bool &ready) {
        ready = false;
        if (!sendPointer(0x0202)) return false;

        uint8_t buf[3];
        if (!readBytes(buf, 3)) return false;
        if (calcCrc(buf) != buf[2]) return false;

        ready = (buf[1] == 0x01);
        return true;
    }

    // CMD 0x0300: Read all 10 Measured Values (60 bytes: 20 x [2 data + 1 CRC])
    bool readMeasuredValues(SPS30Data &out) {
        if (!sendPointer(0x0300)) return false;

        uint8_t raw[60];
        if (!readBytes(raw, 60)) return false;

        float vals[10];
        for (int i = 0; i < 10; i++) {
            const uint8_t *hi = &raw[i * 6];
            const uint8_t *lo = &raw[i * 6 + 3];

            if (calcCrc(hi) != hi[2] || calcCrc(lo) != lo[2]) {
                return false;
            }

            uint32_t bits = ((uint32_t)hi[0] << 24) |
                            ((uint32_t)hi[1] << 16) |
                            ((uint32_t)lo[0] << 8)  |
                            ((uint32_t)lo[1]);
            float f = 0.0f;
            memcpy(&f, &bits, sizeof(float));
            if (isnan(f) || isinf(f) || f < 0.0f) {
                f = 0.0f;
            }
            vals[i] = f;
        }

        out.mc_1p0                = vals[0];
        out.mc_2p5                = vals[1];
        out.mc_4p0                = vals[2];
        out.mc_10p0               = vals[3];
        out.nc_0p5                = vals[4];
        out.nc_1p0                = vals[5];
        out.nc_2p5                = vals[6];
        out.nc_4p0                = vals[7];
        out.nc_10p0               = vals[8];
        out.typical_particle_size = vals[9];
        out.valid                 = true;
        out.lastUpdateMs          = millis();
        return true;
    }

    // Non-blocking periodic polling called from loop()
    void tick(unsigned long nowMs) {
        if (!_wire) return;

        if (!_online) {
            if (nowMs - _lastInitAttemptMs >= SPS30_RETRY_INIT_MS) {
                _lastInitAttemptMs = nowMs;
                if (startMeasurement()) {
                    _online = true;
                    _failCount = 0;
                    Serial.println(F("[SPS30] Sensor online, measurement started."));
                }
            }
            return;
        }

        if (nowMs - _lastPollMs < SPS30_POLL_MS) return;
        _lastPollMs = nowMs;

        bool ready = false;
        if (!readDataReady(ready)) {
            handleError();
            return;
        }

        if (!ready) return;

        SPS30Data sample;
        if (readMeasuredValues(sample)) {
            _data = sample;
            _failCount = 0;
        } else {
            handleError();
        }
    }

    const SPS30Data &data() const { return _data; }
    bool isOnline() const { return _online; }

    // True only when SPS30 is online, has valid data, and updated recently
    bool isHealthy(unsigned long nowMs) const {
        if (!_online || !_data.valid) return false;
        return ((nowMs - _data.lastUpdateMs) <= SPS30_STALE_TIMEOUT_MS);
    }

    const char *faultReason(unsigned long nowMs) const {
        if (!_online)     return "SPS30_I2C_OFFLINE";
        if (!_data.valid) return "SPS30_NO_DATA";
        if ((nowMs - _data.lastUpdateMs) > SPS30_STALE_TIMEOUT_MS) return "SPS30_STALE_TIMEOUT";
        return "OK";
    }

    // Map SPS30 measurements to 16-bit Modbus Holding Registers (0x0000 - 0x0009)
    // Order matches SLIX v4 main board (pnp_categories.h):
    //   reg 0 = PM2.5, reg 1 = PM10, followed by PM1.0, PM4.0, NC0.5..NC10, TPS*100
    uint16_t getModbusRegister(uint16_t regIndex) const {
        if (!_data.valid) return 0;
        switch (regIndex) {
            case 0: return clampU16(_data.mc_2p5);                  // PM2.5 [ug/m3]
            case 1: return clampU16(_data.mc_10p0);                 // PM10  [ug/m3]
            case 2: return clampU16(_data.mc_1p0);                  // PM1.0 [ug/m3]
            case 3: return clampU16(_data.mc_4p0);                  // PM4.0 [ug/m3]
            case 4: return clampU16(_data.nc_0p5);                  // NC0.5 [#/cm3]
            case 5: return clampU16(_data.nc_1p0);                  // NC1.0 [#/cm3]
            case 6: return clampU16(_data.nc_2p5);                  // NC2.5 [#/cm3]
            case 7: return clampU16(_data.nc_4p0);                  // NC4.0 [#/cm3]
            case 8: return clampU16(_data.nc_10p0);                 // NC10  [#/cm3]
            case 9: return clampU16(_data.typical_particle_size * 100.0f); // Size [0.01 um]
            default: return 0;
        }
    }

private:
    TwoWire *_wire;
    uint8_t _addr;
    bool _online;
    uint8_t _failCount;
    unsigned long _lastPollMs;
    unsigned long _lastInitAttemptMs;
    SPS30Data _data;

    static uint16_t clampU16(float v) {
        if (v <= 0.0f) return 0;
        if (v >= 65535.0f) return 65535;
        return (uint16_t)lroundf(v);
    }

    bool sendPointer(uint16_t ptr) {
        if (!_wire) return false;
        _wire->beginTransmission(_addr);
        _wire->write((uint8_t)(ptr >> 8));
        _wire->write((uint8_t)(ptr & 0xFF));
        return (_wire->endTransmission() == 0);
    }

    bool readBytes(uint8_t *buf, size_t len) {
        if (!_wire) return false;
        size_t got = _wire->requestFrom(_addr, len);
        if (got != len) {
            while (_wire->available()) (void)_wire->read();
            return false;
        }
        for (size_t i = 0; i < len; i++) {
            buf[i] = (uint8_t)_wire->read();
        }
        return true;
    }

    void handleError() {
        _failCount++;
        if (_failCount >= 5) {
            _online = false;
            _failCount = 0;
            Serial.println(F("[SPS30] Communication lost, will retry init..."));
        }
    }
};
