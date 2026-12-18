#pragma once
#include <Arduino.h>
#include <Wire.h>
#include <math.h>
#include "config.h"

// =============================================================================
// ADS1115 (16-bit I2C ADC) + Winsen ZE03-CO Electrochemical Gas Sensor Driver
// Reference: ze03-electrochemical-module-manualv2_8(5).pdf (pages 4 - 5)
//   - ZE03-CO Detection Range : 0 - 1000 ppm, Resolution: 1 ppm
//   - ZE03-CO VO Output Range : (0.6 - 3.0) V (analog linear voltage)
//   - Conversion Formula (p.5):
//       N = (C_cal / (Vout1 - Vout0)) * (Voutx - Vout0)
//   - ADS1115 Config          : Single-ended AIN0, PGA = +/-4.096 V (0.125 mV/bit),
//                               128 SPS single-shot mode
// =============================================================================

enum COFaultState : uint8_t {
    CO_OK                = 0,
    CO_FAULT_ADC_OFFLINE = 1, // ADS1115 I2C not responding
    CO_FAULT_NO_DATA     = 2, // No sample captured yet
    CO_FAULT_STALE       = 3, // ADS1115 sample expired
    CO_FAULT_VO_LOW      = 4, // VO < ZE03_FAULT_LOW_V (ZE03 unpowered / disconnected / GND short)
    CO_FAULT_VO_HIGH     = 5  // VO > ZE03_FAULT_HIGH_V (short to VCC / ADC saturated)
};

struct ZE03Data {
    int16_t rawAdc;         // Latest raw ADS1115 signed 16-bit count
    float   voltageV;       // Filtered VO voltage [V]
    float   coPpm;          // Calculated CO concentration [ppm]
    bool    valid;
    unsigned long lastUpdateMs;
};

class ADS1115_ZE03 {
public:
    static constexpr uint8_t  REG_CONVERSION = 0x00;
    static constexpr uint8_t  REG_CONFIG     = 0x01;
    // PGA +/-4.096 V => 4.096 / 32768 = 0.000125 V/LSB (0.125 mV)
    static constexpr float    LSB_VOLTS      = 0.000125f;
    static constexpr uint8_t  MEDIAN_SIZE    = 5;

    ADS1115_ZE03(uint8_t i2cAddr = ADS1115_I2C_ADDR, uint8_t channel = ADS1115_CO_CHANNEL)
        : _wire(nullptr), _addr(i2cAddr), _channel(channel & 0x03),
          _vout0(ZE03_DEFAULT_VOUT0), _vout1(ZE03_DEFAULT_VOUT1), _calPpm(ZE03_DEFAULT_CAL_PPM),
          _online(false), _convPending(false), _lastStartMs(0), _lastRetryMs(0),
          _bufIdx(0), _bufCount(0) {
        memset(&_data, 0, sizeof(_data));
        memset(_vBuf, 0, sizeof(_vBuf));
    }

    bool begin(TwoWire &wire) {
        _wire = &wire;
        _lastRetryMs = millis();
        _online = probe();
        return _online;
    }

    void setCalibration(float vout0, float vout1, float calPpm) {
        if (vout1 > vout0 && calPpm > 0.0f) {
            _vout0  = vout0;
            _vout1  = vout1;
            _calPpm = calPpm;
            if (_data.valid) {
                _data.coPpm = voltageToPpm(_data.voltageV);
            }
        }
    }

    float getVout0() const  { return _vout0; }
    float getVout1() const  { return _vout1; }
    float getCalPpm() const { return _calPpm; }
    bool  isOnline() const  { return _online; }
    const ZE03Data &data() const { return _data; }

    COFaultState getFaultState(unsigned long nowMs) const {
        if (!_online)     return CO_FAULT_ADC_OFFLINE;
        if (!_data.valid) return CO_FAULT_NO_DATA;
        if ((nowMs - _data.lastUpdateMs) > CO_STALE_TIMEOUT_MS) return CO_FAULT_STALE;
        if (_data.voltageV < ZE03_FAULT_LOW_V) return CO_FAULT_VO_LOW;
        if (_data.voltageV > ZE03_FAULT_HIGH_V || _data.rawAdc >= 32760) return CO_FAULT_VO_HIGH;
        return CO_OK;
    }

    bool isHealthy(unsigned long nowMs) const {
        return (getFaultState(nowMs) == CO_OK);
    }

    const char *faultReason(unsigned long nowMs) const {
        switch (getFaultState(nowMs)) {
            case CO_OK:                return "OK";
            case CO_FAULT_ADC_OFFLINE: return "ADS1115_I2C_OFFLINE";
            case CO_FAULT_NO_DATA:     return "CO_NO_DATA";
            case CO_FAULT_STALE:       return "ADS1115_STALE_TIMEOUT";
            case CO_FAULT_VO_LOW:      return "ZE03_VO_LOW (<0.25V: unpowered/open/GND-short)";
            case CO_FAULT_VO_HIGH:     return "ZE03_VO_HIGH (>3.25V: VCC-short/over-range)";
            default:                   return "UNKNOWN";
        }
    }

    // Winsen ZE03 Manual V2.8 (Page 5) linear equation:
    //   N = (C_cal / (Vout1 - Vout0)) * (Voutx - Vout0)
    float voltageToPpm(float voutx) const {
        float spanV = _vout1 - _vout0;
        if (spanV <= 0.0001f) return 0.0f;
        if (voutx <= _vout0)  return 0.0f;

        float ppm = (_calPpm / spanV) * (voutx - _vout0);
        if (ppm < 0.0f)         ppm = 0.0f;
        if (ppm > ZE03_MAX_PPM) ppm = ZE03_MAX_PPM;
        return ppm;
    }

    // Non-blocking periodic ADC sampling called from loop()
    void tick(unsigned long nowMs) {
        if (!_wire) return;

        if (!_online) {
            if (nowMs - _lastRetryMs >= 5000UL) {
                _lastRetryMs = nowMs;
                if (probe()) {
                    _online = true;
                    _convPending = false;
                    Serial.println(F("[ADS1115] ADC online."));
                }
            }
            return;
        }

        if (!_convPending) {
            if (nowMs - _lastStartMs >= ADS_POLL_MS) {
                if (startSingleShot()) {
                    _convPending = true;
                    _lastStartMs = nowMs;
                } else {
                    _online = false;
                    Serial.println(F("[ADS1115] Write error, will retry..."));
                }
            }
        } else {
            if (nowMs - _lastStartMs >= ADS_CONV_WAIT_MS) {
                _convPending = false;
                int16_t raw = 0;
                if (readConversion(raw)) {
                    pushSample(raw, nowMs);
                } else {
                    _online = false;
                    Serial.println(F("[ADS1115] Read error, will retry..."));
                }
            }
        }
    }

    // Blocking immediate sample (used only by USB Serial CLI 'read' command)
    bool readImmediate() {
        if (!_wire) return false;
        if (!startSingleShot()) {
            _online = false;
            return false;
        }
        delay(ADS_CONV_WAIT_MS);
        int16_t raw = 0;
        if (!readConversion(raw)) {
            _online = false;
            return false;
        }
        _online = true;
        pushSample(raw, millis());
        return true;
    }

    // Map ZE03-CO values to 16-bit Modbus Holding Registers (0x0000 - 0x0002)
    //   reg 0 = CO concentration [ppm] (matches SLIX v4 CO2/Gas band reg 0x0000, qty=1)
    //   reg 1 = CO concentration x 10 [0.1 ppm]
    //   reg 2 = ZE03 VO voltage [mV]
    uint16_t getModbusRegister(uint16_t regIndex) const {
        if (!_data.valid) return 0;
        switch (regIndex) {
            case 0: return clampU16(_data.coPpm);
            case 1: return clampU16(_data.coPpm * 10.0f);
            case 2: return clampU16(_data.voltageV * 1000.0f);
            default: return 0;
        }
    }

private:
    TwoWire *_wire;
    uint8_t  _addr;
    uint8_t  _channel;
    float    _vout0;
    float    _vout1;
    float    _calPpm;

    bool          _online;
    bool          _convPending;
    unsigned long _lastStartMs;
    unsigned long _lastRetryMs;

    float   _vBuf[MEDIAN_SIZE];
    uint8_t _bufIdx;
    uint8_t _bufCount;

    ZE03Data _data;

    static uint16_t clampU16(float v) {
        if (v <= 0.0f) return 0;
        if (v >= 65535.0f) return 65535;
        return (uint16_t)lroundf(v);
    }

    bool probe() {
        if (!_wire) return false;
        _wire->beginTransmission(_addr);
        return (_wire->endTransmission() == 0);
    }

    bool startSingleShot() {
        // Config register:
        //   OS   [15]    = 1   (start single conversion)
        //   MUX  [14:12] = 100 + channel (single-ended AIN0..AIN3 vs GND)
        //   PGA  [11:9]  = 001 (+/- 4.096 V, 0.125 mV/bit)
        //   MODE [8]     = 1   (single-shot)
        //   DR   [7:5]   = 100 (128 SPS, ~7.8 ms conversion)
        //   COMP [4:0]   = 00011 (comparator disabled)
        uint16_t mux = (uint16_t)(0x04 + _channel) << 12;
        uint16_t cfg = 0x8000 | mux | 0x0200 | 0x0100 | 0x0080 | 0x0003;

        _wire->beginTransmission(_addr);
        _wire->write(REG_CONFIG);
        _wire->write((uint8_t)(cfg >> 8));
        _wire->write((uint8_t)(cfg & 0xFF));
        return (_wire->endTransmission() == 0);
    }

    bool readConversion(int16_t &rawOut) {
        _wire->beginTransmission(_addr);
        _wire->write(REG_CONVERSION);
        if (_wire->endTransmission() != 0) return false;

        if (_wire->requestFrom(_addr, (size_t)2) != 2) {
            while (_wire->available()) (void)_wire->read();
            return false;
        }
        uint8_t hi = (uint8_t)_wire->read();
        uint8_t lo = (uint8_t)_wire->read();
        rawOut = (int16_t)(((uint16_t)hi << 8) | lo);
        return true;
    }

    void pushSample(int16_t raw, unsigned long nowMs) {
        float volts = (raw > 0) ? ((float)raw * LSB_VOLTS) : 0.0f;
        _vBuf[_bufIdx] = volts;
        _bufIdx = (uint8_t)((_bufIdx + 1) % MEDIAN_SIZE);
        if (_bufCount < MEDIAN_SIZE) _bufCount++;

        float medV = calcMedianVoltage();
        _data.rawAdc       = raw;
        _data.voltageV     = medV;
        _data.coPpm        = voltageToPpm(medV);
        _data.valid        = true;
        _data.lastUpdateMs = nowMs;
    }

    float calcMedianVoltage() const {
        if (_bufCount == 0) return 0.0f;
        float tmp[MEDIAN_SIZE];
        for (uint8_t i = 0; i < _bufCount; i++) tmp[i] = _vBuf[i];

        for (uint8_t i = 0; i < _bufCount - 1; i++) {
            for (uint8_t j = 0; j < _bufCount - i - 1; j++) {
                if (tmp[j] > tmp[j + 1]) {
                    float t = tmp[j];
                    tmp[j] = tmp[j + 1];
                    tmp[j + 1] = t;
                }
            }
        }
        return tmp[_bufCount / 2];
    }
};
