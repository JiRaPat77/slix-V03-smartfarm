/*
 * =============================================================================
 * Project      : RS-485 Dual Virtual-Slave Sensor Node (CO Gas + PM SPS30)
 * Controller   : Raspberry Pi Pico W (RP2040) via PlatformIO
 * Sensors      :
 *   1. Sensirion SPS30 Particulate Matter Sensor (I2C @ 0x69, SDA=GP6, SCL=GP7)
 *      - Reads all 10 values: PM1.0, PM2.5, PM4.0, PM10 (mass),
 *        NC0.5, NC1.0, NC2.5, NC4.0, NC10 (number), Typical Particle Size
 *   2. Winsen ZE03-CO Electrochemical CO Sensor -> ADS1115 A0 (I2C @ 0x48)
 *      - Uses ZE03 Manual V2.8 (p.5) formula:
 *        N = (C_cal / (Vout1 - Vout0)) * (Voutx - Vout0)
 * RS-485       : UART1 TX=GP8, RX=GP9 (9600 bps, 8N1), Optional DE/RE pin
 *
 * Dual Virtual Slave Address Bands (SLIX v4 PnP Compatible):
 *   - CO Gas Slave : 144 - 156 (0x90 - 0x9C), Default: 144 (0x90)
 *   - PM     Slave : 157 - 169 (0x9D - 0xA9), Default: 157 (0x9D)
 * =============================================================================
 */

#include <Arduino.h>
#include <Wire.h>
#include <string.h>
#include <stdlib.h>
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "hardware/gpio.h"

#include "config.h"
#include "sps30_i2c.h"
#include "ads1115_ze03.h"

// =============================================================================
// 1. Hardware Interfaces (I2C1 on GP6/GP7, UART1 on GP8/GP9)
// =============================================================================

#if defined(ARDUINO_ARCH_MBED)
arduino::MbedI2C i2cBus(I2C_SDA_PIN, I2C_SCL_PIN);
arduino::UART    rs485Serial(RS485_TX_PIN, RS485_RX_PIN);
#else
#define i2cBus      Wire1
#define rs485Serial Serial1
#endif

SPS30Sensor  pmSensor(SPS30_I2C_ADDR);
ADS1115_ZE03 coSensor(ADS1115_I2C_ADDR, ADS1115_CO_CHANNEL);

// =============================================================================
// 2. Non-Volatile Flash Storage (RP2040 Last 4 KB Sector)
// =============================================================================

#define FLASH_CONFIG_OFFSET (PICO_FLASH_SIZE_BYTES - FLASH_SECTOR_SIZE)
#define CONFIG_MAGIC        0xC053

struct DeviceConfig {
    uint16_t magic;
    uint8_t  co_addr;
    uint8_t  pm_addr;
    float    ze03_vout0;
    float    ze03_vout1;
    float    ze03_cal_ppm;
    uint32_t checksum;
};

uint8_t CO_DEVICE_ID = CO_DEFAULT_ADDR;
uint8_t PM_DEVICE_ID = PM_DEFAULT_ADDR;

// Modbus RTU RX buffer
uint8_t       rxBuf[32];
int           rxIndex      = 0;
unsigned long lastRxTimeMs = 0;

// USB Serial CLI input line
String usbSerialBuffer = "";

// =============================================================================
// 3. Utility Helpers (CRC16-Modbus, Config Checksum, Hex Dump)
// =============================================================================

uint16_t modbusCRC(const uint8_t *buf, int len) {
    uint16_t crc = 0xFFFF;
    for (int pos = 0; pos < len; pos++) {
        crc ^= (uint16_t)buf[pos];
        for (int i = 8; i != 0; i--) {
            if ((crc & 0x0001) != 0) {
                crc >>= 1;
                crc ^= 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

uint32_t calcConfigChecksum(const DeviceConfig &cfg) {
    // Simple FNV-1a 32-bit hash over all fields preceding checksum
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&cfg);
    size_t len = offsetof(DeviceConfig, checksum);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= bytes[i];
        h *= 16777619u;
    }
    return h;
}

void printHexPacket(const char *prefix, const uint8_t *buf, int len) {
    Serial.print(prefix);
    for (int i = 0; i < len; i++) {
        if (buf[i] < 0x10) Serial.print('0');
        Serial.print(buf[i], HEX);
        Serial.print(' ');
    }
    Serial.println();
}

// =============================================================================
// 4. RS-485 Interface Functions
// =============================================================================

void rs485Begin(uint32_t baud) {
#if defined(ARDUINO_ARCH_MBED)
    rs485Serial.begin(baud);
    gpio_set_function(RS485_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(RS485_RX_PIN, GPIO_FUNC_UART);
    gpio_pull_up(RS485_RX_PIN);
#else
    Serial1.setTX(RS485_TX_PIN);
    Serial1.setRX(RS485_RX_PIN);
    Serial1.begin(baud);
#endif

    if (RS485_DE_RE_PIN >= 0) {
        pinMode(RS485_DE_RE_PIN, OUTPUT);
        digitalWrite(RS485_DE_RE_PIN, LOW); // Receive mode
    }
}

void rs485SendBytes(const uint8_t *data, size_t len) {
    if (RS485_DE_RE_PIN >= 0) {
        digitalWrite(RS485_DE_RE_PIN, HIGH); // Transmit mode
        delayMicroseconds(50);
    }

    rs485Serial.write(data, len);
    rs485Serial.flush();

    if (RS485_DE_RE_PIN >= 0) {
        delayMicroseconds(50);
        digitalWrite(RS485_DE_RE_PIN, LOW); // Back to Receive mode
    }
}

// =============================================================================
// 5. Flash Configuration Load / Save / Reset
// =============================================================================

void saveDeviceConfig() {
    uint8_t page_buffer[FLASH_PAGE_SIZE];
    memset(page_buffer, 0xFF, sizeof(page_buffer));

    DeviceConfig cfg;
    cfg.magic        = CONFIG_MAGIC;
    cfg.co_addr      = CO_DEVICE_ID;
    cfg.pm_addr      = PM_DEVICE_ID;
    cfg.ze03_vout0   = coSensor.getVout0();
    cfg.ze03_vout1   = coSensor.getVout1();
    cfg.ze03_cal_ppm = coSensor.getCalPpm();
    cfg.checksum     = calcConfigChecksum(cfg);

    memcpy(page_buffer, &cfg, sizeof(DeviceConfig));

    uint32_t ints = save_and_disable_interrupts();
    flash_range_erase(FLASH_CONFIG_OFFSET, FLASH_SECTOR_SIZE);
    flash_range_program(FLASH_CONFIG_OFFSET, page_buffer, FLASH_PAGE_SIZE);
    restore_interrupts(ints);

    Serial.print(F("[CONFIG] Saved to Flash | CO Addr="));
    Serial.print(CO_DEVICE_ID);
    Serial.print(F(" (0x")); Serial.print(CO_DEVICE_ID, HEX);
    Serial.print(F("), PM Addr="));
    Serial.print(PM_DEVICE_ID);
    Serial.print(F(" (0x")); Serial.print(PM_DEVICE_ID, HEX);
    Serial.println(F(")"));
}

void loadDeviceConfig() {
    const uint8_t *flash_target = (const uint8_t *)(XIP_BASE + FLASH_CONFIG_OFFSET);
    DeviceConfig cfg;
    memcpy(&cfg, flash_target, sizeof(DeviceConfig));

    bool validMagic = (cfg.magic == CONFIG_MAGIC);
    bool validCrc   = validMagic && (cfg.checksum == calcConfigChecksum(cfg));
    bool validCO    = (cfg.co_addr >= CO_MIN_ADDR && cfg.co_addr <= CO_MAX_ADDR);
    bool validPM    = (cfg.pm_addr >= PM_MIN_ADDR && cfg.pm_addr <= PM_MAX_ADDR);
    bool validCal   = (!isnan(cfg.ze03_vout0) && !isnan(cfg.ze03_vout1) && !isnan(cfg.ze03_cal_ppm) &&
                       cfg.ze03_vout0 >= 0.0f && cfg.ze03_vout1 > cfg.ze03_vout0 &&
                       cfg.ze03_vout1 <= 4.0f && cfg.ze03_cal_ppm > 0.0f && cfg.ze03_cal_ppm <= 5000.0f);

    if (validCrc && validCO && validPM && validCal) {
        CO_DEVICE_ID = cfg.co_addr;
        PM_DEVICE_ID = cfg.pm_addr;
        coSensor.setCalibration(cfg.ze03_vout0, cfg.ze03_vout1, cfg.ze03_cal_ppm);
        Serial.println(F("[CONFIG] Loaded configuration from Flash."));
        return;
    }

    // Fallback to defaults
    CO_DEVICE_ID = CO_DEFAULT_ADDR;
    PM_DEVICE_ID = PM_DEFAULT_ADDR;
    coSensor.setCalibration(ZE03_DEFAULT_VOUT0, ZE03_DEFAULT_VOUT1, ZE03_DEFAULT_CAL_PPM);
    Serial.println(F("[CONFIG] No valid Flash config found. Initializing defaults."));
    saveDeviceConfig();
}

// =============================================================================
// 6. Modbus Response Builders
// =============================================================================

void sendReadRegistersResponse(uint8_t slaveAddr, uint8_t func, const uint16_t *regs, uint8_t count) {
    // Max frame size: 1(addr) + 1(func) + 1(byteCount) + 2*10(data) + 2(crc) = 25 bytes
    uint8_t resp[32];
    if (count == 0 || count > 12) return;

    resp[0] = slaveAddr;
    resp[1] = func;
    resp[2] = (uint8_t)(count * 2);

    for (uint8_t i = 0; i < count; i++) {
        resp[3 + i * 2]     = highByte(regs[i]);
        resp[3 + i * 2 + 1] = lowByte(regs[i]);
    }

    int bodyLen = 3 + count * 2;
    uint16_t crc = modbusCRC(resp, bodyLen);
    resp[bodyLen]     = lowByte(crc);
    resp[bodyLen + 1] = highByte(crc);

    printHexPacket("[MODBUS TX] ", resp, bodyLen + 2);
    rs485SendBytes(resp, (size_t)(bodyLen + 2));
}

void sendWriteSingleEcho(const uint8_t *frame8) {
    printHexPacket("[MODBUS TX FC06] ", frame8, MODBUS_REQ_LEN);
    rs485SendBytes(frame8, MODBUS_REQ_LEN);
}

void sendModbusException(uint8_t slaveAddr, uint8_t func, uint8_t exCode) {
    uint8_t resp[5];
    resp[0] = slaveAddr;
    resp[1] = (uint8_t)(func | 0x80);
    resp[2] = exCode;
    uint16_t crc = modbusCRC(resp, 3);
    resp[3] = lowByte(crc);
    resp[4] = highByte(crc);

    printHexPacket("[MODBUS TX EX] ", resp, 5);
    rs485SendBytes(resp, 5);
}

// =============================================================================
// 7. Dual Virtual-Slave Modbus RTU Request Handler
// =============================================================================

static inline bool isInCOBand(uint8_t addr) {
    return (addr >= CO_MIN_ADDR && addr <= CO_MAX_ADDR);
}

static inline bool isInPMBand(uint8_t addr) {
    return (addr >= PM_MIN_ADDR && addr <= PM_MAX_ADDR);
}

static inline bool isAcceptedStartByte(uint8_t addr) {
    if (addr == BROADCAST_ADDR || addr == WILDCARD_ADDR) return true;
#if ACCEPT_ANY_ADDR_IN_RANGE
    return isInCOBand(addr) || isInPMBand(addr);
#else
    return (addr == CO_DEVICE_ID || addr == PM_DEVICE_ID);
#endif
}

void handleModbusRequest() {
    uint8_t reqAddr = rxBuf[0];
    uint8_t func    = rxBuf[1];

#if ACCEPT_ANY_ADDR_IN_RANGE
    bool matchCO = isInCOBand(reqAddr);
    bool matchPM = isInPMBand(reqAddr);
#else
    bool matchCO = (reqAddr == CO_DEVICE_ID);
    bool matchPM = (reqAddr == PM_DEVICE_ID);
#endif
    bool isBroadcast = (reqAddr == BROADCAST_ADDR || reqAddr == WILDCARD_ADDR);

    if (!matchCO && !matchPM && !isBroadcast) {
        return;
    }

    // Verify Modbus CRC-16
    uint16_t crc_calc = modbusCRC(rxBuf, 6);
    uint16_t crc_recv = (uint16_t)rxBuf[6] | ((uint16_t)rxBuf[7] << 8);
    if (crc_calc != crc_recv) {
        Serial.print(F("[MODBUS] CRC mismatch! Recv=0x"));
        Serial.print(crc_recv, HEX);
        Serial.print(F(" Calc=0x"));
        Serial.println(crc_calc, HEX);
        return;
    }

    printHexPacket("[MODBUS RX] ", rxBuf, MODBUS_REQ_LEN);

    uint16_t regAddr = ((uint16_t)rxBuf[2] << 8) | rxBuf[3];
    uint16_t regVal  = ((uint16_t)rxBuf[4] << 8) | rxBuf[5];

    // =========================================================================
    // Function 0x03 (Read Holding) / 0x04 (Read Input)
    // =========================================================================
    if (func == FUNC_READ_HOLDING || func == FUNC_READ_INPUT) {
        uint16_t qty = regVal;
        unsigned long nowMs = millis();

        // ---- CO Virtual Slave (Addresses 144 - 156) ----
        if (matchCO) {
            if (regAddr < CO_REG_COUNT && qty >= 1 && (regAddr + qty) <= CO_REG_COUNT) {
                if (!coSensor.isHealthy(nowMs)) {
                    Serial.print(F("[RESP CO FAULT] Addr=")); Serial.print(reqAddr);
                    Serial.print(F(" -> Modbus Exception 0x04 ("));
                    Serial.print(coSensor.faultReason(nowMs));
                    Serial.println(F(")"));
                    sendModbusException(reqAddr, func, MODBUS_EX_SLAVE_FAILURE);
                    return;
                }
                uint16_t regs[CO_REG_COUNT];
                for (uint16_t i = 0; i < qty; i++) {
                    regs[i] = coSensor.getModbusRegister(regAddr + i);
                }
                Serial.print(F("[RESP CO] Addr=")); Serial.print(reqAddr);
                Serial.print(F(" Reg=0x")); Serial.print(regAddr, HEX);
                Serial.print(F(" Qty=")); Serial.print(qty);
                Serial.print(F(" | CO=")); Serial.print(coSensor.data().coPpm, 1);
                Serial.print(F(" ppm (V=")); Serial.print(coSensor.data().voltageV, 3);
                Serial.println(F(" V)"));
                sendReadRegistersResponse(reqAddr, func, regs, (uint8_t)qty);
            } else if (regAddr == REG_DEVICE_ADDR && qty == 1) {
                uint16_t idVal = CO_DEVICE_ID;
                Serial.print(F("[RESP CO] Scan Addr -> ")); Serial.println(CO_DEVICE_ID);
                sendReadRegistersResponse(reqAddr, func, &idVal, 1);
            } else {
                sendModbusException(reqAddr, func, MODBUS_EX_ILLEGAL_ADDR);
            }
            return;
        }

        // ---- PM Virtual Slave (Addresses 157 - 169) ----
        if (matchPM) {
            if (regAddr < PM_REG_COUNT && qty >= 1 && (regAddr + qty) <= PM_REG_COUNT) {
                if (!pmSensor.isHealthy(nowMs)) {
                    Serial.print(F("[RESP PM FAULT] Addr=")); Serial.print(reqAddr);
                    Serial.print(F(" -> Modbus Exception 0x04 ("));
                    Serial.print(pmSensor.faultReason(nowMs));
                    Serial.println(F(")"));
                    sendModbusException(reqAddr, func, MODBUS_EX_SLAVE_FAILURE);
                    return;
                }
                uint16_t regs[PM_REG_COUNT];
                for (uint16_t i = 0; i < qty; i++) {
                    regs[i] = pmSensor.getModbusRegister(regAddr + i);
                }
                Serial.print(F("[RESP PM] Addr=")); Serial.print(reqAddr);
                Serial.print(F(" Reg=0x")); Serial.print(regAddr, HEX);
                Serial.print(F(" Qty=")); Serial.print(qty);
                Serial.print(F(" | PM2.5=")); Serial.print(pmSensor.data().mc_2p5, 1);
                Serial.print(F(" PM10=")); Serial.print(pmSensor.data().mc_10p0, 1);
                Serial.print(F(" PM1.0=")); Serial.print(pmSensor.data().mc_1p0, 1);
                Serial.print(F(" PM4.0=")); Serial.print(pmSensor.data().mc_4p0, 1);
                Serial.println(F(" ug/m3"));
                sendReadRegistersResponse(reqAddr, func, regs, (uint8_t)qty);
            } else if (regAddr == REG_DEVICE_ADDR && qty == 1) {
                uint16_t idVal = PM_DEVICE_ID;
                Serial.print(F("[RESP PM] Scan Addr -> ")); Serial.println(PM_DEVICE_ID);
                sendReadRegistersResponse(reqAddr, func, &idVal, 1);
            } else {
                sendModbusException(reqAddr, func, MODBUS_EX_ILLEGAL_ADDR);
            }
            return;
        }

        // ---- Broadcast / Wildcard Scan ----
        if (isBroadcast && regAddr == REG_DEVICE_ADDR && qty == 1) {
            uint16_t idVal = CO_DEVICE_ID;
            Serial.print(F("[RESP BROADCAST] Scan Addr -> CO=")); Serial.println(CO_DEVICE_ID);
            sendReadRegistersResponse(CO_DEVICE_ID, func, &idVal, 1);
            return;
        }
    }
    // =========================================================================
    // Function 0x06 (Write Single Register): Address Management
    // =========================================================================
    else if (func == FUNC_WRITE_SINGLE) {
        uint8_t newAddr = rxBuf[5];

        // 1. Change Device Address (Reg 0x0100)
        //    Automatically routes to CO slave if newAddr in 144-156,
        //    or to PM slave if newAddr in 157-169.
        if (regAddr == REG_DEVICE_ADDR) {
            if ((matchCO || isBroadcast) && isInCOBand(newAddr)) {
                Serial.print(F("[MODBUS] Change CO Addr: "));
                Serial.print(CO_DEVICE_ID); Serial.print(F(" -> ")); Serial.println(newAddr);

                uint8_t resp[MODBUS_REQ_LEN];
                memcpy(resp, rxBuf, MODBUS_REQ_LEN);
                if (isBroadcast) {
                    resp[0] = newAddr;
                    uint16_t crc = modbusCRC(resp, 6);
                    resp[6] = lowByte(crc);
                    resp[7] = highByte(crc);
                }
                sendWriteSingleEcho(resp);
                delay(20);

                CO_DEVICE_ID = newAddr;
                saveDeviceConfig();
            } else if ((matchPM || isBroadcast) && isInPMBand(newAddr)) {
                Serial.print(F("[MODBUS] Change PM Addr: "));
                Serial.print(PM_DEVICE_ID); Serial.print(F(" -> ")); Serial.println(newAddr);

                uint8_t resp[MODBUS_REQ_LEN];
                memcpy(resp, rxBuf, MODBUS_REQ_LEN);
                if (isBroadcast) {
                    resp[0] = newAddr;
                    uint16_t crc = modbusCRC(resp, 6);
                    resp[6] = lowByte(crc);
                    resp[7] = highByte(crc);
                }
                sendWriteSingleEcho(resp);
                delay(20);

                PM_DEVICE_ID = newAddr;
                saveDeviceConfig();
            } else {
                Serial.print(F("[MODBUS ERROR] Address "));
                Serial.print(newAddr);
                Serial.println(F(" not valid for target slave (CO: 144-156, PM: 157-169)."));
            }
        }
        // 2. Reset Device Address (Reg 0x0200)
        else if (regAddr == REG_RESET_ADDR) {
            uint8_t resp[MODBUS_REQ_LEN];
            memcpy(resp, rxBuf, MODBUS_REQ_LEN);

            if (matchCO) {
                resp[0] = reqAddr;
                resp[4] = 0x00;
                resp[5] = CO_DEFAULT_ADDR;
                uint16_t crc = modbusCRC(resp, 6);
                resp[6] = lowByte(crc);
                resp[7] = highByte(crc);
                sendWriteSingleEcho(resp);
                delay(20);

                CO_DEVICE_ID = CO_DEFAULT_ADDR;
                saveDeviceConfig();
            } else if (matchPM) {
                resp[0] = reqAddr;
                resp[4] = 0x00;
                resp[5] = PM_DEFAULT_ADDR;
                uint16_t crc = modbusCRC(resp, 6);
                resp[6] = lowByte(crc);
                resp[7] = highByte(crc);
                sendWriteSingleEcho(resp);
                delay(20);

                PM_DEVICE_ID = PM_DEFAULT_ADDR;
                saveDeviceConfig();
            } else if (isBroadcast) {
                resp[0] = CO_DEFAULT_ADDR;
                resp[4] = 0x00;
                resp[5] = CO_DEFAULT_ADDR;
                uint16_t crc = modbusCRC(resp, 6);
                resp[6] = lowByte(crc);
                resp[7] = highByte(crc);
                sendWriteSingleEcho(resp);
                delay(20);

                CO_DEVICE_ID = CO_DEFAULT_ADDR;
                PM_DEVICE_ID = PM_DEFAULT_ADDR;
                saveDeviceConfig();
            }
        }
    }
}

// =============================================================================
// 8. Diagnostics & Interactive USB Serial Monitor CLI
// =============================================================================

void printSensorReadings() {
    unsigned long nowMs = millis();
    const ZE03Data  &co = coSensor.data();
    const SPS30Data &pm = pmSensor.data();

    Serial.println(F("----------------------------------------------------------"));
    Serial.print(F("[CO  | Addr ")); Serial.print(CO_DEVICE_ID);
    Serial.print(F(" (0x")); Serial.print(CO_DEVICE_ID, HEX); Serial.print(F(")] "));
    if (coSensor.isHealthy(nowMs)) {
        Serial.print(F("CO = ")); Serial.print(co.coPpm, 1); Serial.print(F(" ppm | "));
        Serial.print(F("VO = ")); Serial.print(co.voltageV, 4); Serial.print(F(" V (raw="));
        Serial.print(co.rawAdc); Serial.println(F(")"));
    } else {
        Serial.print(F("FAULT: ")); Serial.print(coSensor.faultReason(nowMs));
        if (co.valid) {
            Serial.print(F(" | VO = ")); Serial.print(co.voltageV, 4);
            Serial.print(F(" V (raw=")); Serial.print(co.rawAdc); Serial.print(F(")"));
        }
        Serial.println();
    }

    Serial.print(F("[PM  | Addr ")); Serial.print(PM_DEVICE_ID);
    Serial.print(F(" (0x")); Serial.print(PM_DEVICE_ID, HEX); Serial.print(F(")] "));
    if (pmSensor.isHealthy(nowMs)) {
        Serial.print(F("Mass [ug/m3]: PM1.0=")); Serial.print(pm.mc_1p0, 1);
        Serial.print(F(", PM2.5=")); Serial.print(pm.mc_2p5, 1);
        Serial.print(F(", PM4.0=")); Serial.print(pm.mc_4p0, 1);
        Serial.print(F(", PM10="));  Serial.println(pm.mc_10p0, 1);

        Serial.print(F("                    Num  [#/cm3]: NC0.5=")); Serial.print(pm.nc_0p5, 1);
        Serial.print(F(", NC1.0=")); Serial.print(pm.nc_1p0, 1);
        Serial.print(F(", NC2.5=")); Serial.print(pm.nc_2p5, 1);
        Serial.print(F(", NC4.0=")); Serial.print(pm.nc_4p0, 1);
        Serial.print(F(", NC10="));  Serial.println(pm.nc_10p0, 1);

        Serial.print(F("                    Typ. Particle Size: "));
        Serial.print(pm.typical_particle_size, 2);
        Serial.println(F(" um"));
    } else {
        Serial.print(F("FAULT: "));
        Serial.println(pmSensor.faultReason(nowMs));
    }
    Serial.println(F("----------------------------------------------------------"));
}

void runI2CScan() {
    Serial.println(F("[I2C] Scanning bus (SDA=GP6, SCL=GP7 @ 100kHz)..."));
    int found = 0;
    for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
        i2cBus.beginTransmission(addr);
        if (i2cBus.endTransmission() == 0) {
            Serial.print(F("  Found device at 0x"));
            if (addr < 0x10) Serial.print('0');
            Serial.print(addr, HEX);
            if (addr == ADS1115_I2C_ADDR) Serial.print(F("  <-- ADS1115 (ZE03-CO)"));
            if (addr == SPS30_I2C_ADDR)   Serial.print(F("  <-- Sensirion SPS30 (PM)"));
            Serial.println();
            found++;
        }
    }
    if (found == 0) {
        Serial.println(F("  No I2C devices found! Check pull-ups, power, and SPS30 SEL->GND."));
    }
}

void processSerialCommand(String line) {
    line.trim();
    if (line.length() == 0) return;

    Serial.print(F(">> [INPUT]: "));
    Serial.println(line);

    // 1. Raw 8-byte Modbus RTU hex frame simulation (16 hex characters)
    bool isHex = true;
    String hexOnly = "";
    for (size_t i = 0; i < line.length(); i++) {
        char c = line.charAt(i);
        if (isHexadecimalDigit(c)) {
            hexOnly += c;
        } else if (c != ' ' && c != ',') {
            isHex = false;
            break;
        }
    }
    if (isHex && hexOnly.length() == 16) {
        for (int i = 0; i < MODBUS_REQ_LEN; i++) {
            String byteStr = hexOnly.substring(i * 2, i * 2 + 2);
            rxBuf[i] = (uint8_t)strtoul(byteStr.c_str(), nullptr, 16);
        }
        rxIndex = MODBUS_REQ_LEN;
        Serial.println(F("[USB] Simulating Modbus RTU frame:"));
        handleModbusRequest();
        rxIndex = 0;
        return;
    }

    // 2. Text CLI commands
    String upper = line;
    upper.toUpperCase();

    if (upper == "READ" || upper == "R") {
        coSensor.readImmediate();
        printSensorReadings();
    } else if (upper == "SCAN" || upper == "ADDR" || upper == "S") {
        Serial.print(F("[CLI] CO Address : ")); Serial.print(CO_DEVICE_ID);
        Serial.print(F(" (0x")); Serial.print(CO_DEVICE_ID, HEX);
        Serial.println(F(") [Range: 144-156]"));
        Serial.print(F("[CLI] PM Address : ")); Serial.print(PM_DEVICE_ID);
        Serial.print(F(" (0x")); Serial.print(PM_DEVICE_ID, HEX);
        Serial.println(F(") [Range: 157-169]"));
        Serial.print(F("[CLI] ZE03 Cal   : Vout0=")); Serial.print(coSensor.getVout0(), 4);
        Serial.print(F(" V, Vout1=")); Serial.print(coSensor.getVout1(), 4);
        Serial.print(F(" V @ ")); Serial.print(coSensor.getCalPpm(), 1);
        Serial.println(F(" ppm"));
    } else if (upper == "I2C") {
        runI2CScan();
    } else if (upper.startsWith("SETCO ")) {
        int val = upper.substring(6).toInt();
        if (val >= CO_MIN_ADDR && val <= CO_MAX_ADDR) {
            CO_DEVICE_ID = (uint8_t)val;
            saveDeviceConfig();
        } else {
            Serial.println(F("[CLI ERROR] CO address must be 144 - 156."));
        }
    } else if (upper.startsWith("SETPM ")) {
        int val = upper.substring(6).toInt();
        if (val >= PM_MIN_ADDR && val <= PM_MAX_ADDR) {
            PM_DEVICE_ID = (uint8_t)val;
            saveDeviceConfig();
        } else {
            Serial.println(F("[CLI ERROR] PM address must be 157 - 169."));
        }
    } else if (upper.startsWith("CAL ")) {
        // Format: cal <vout0> <vout1> <cal_ppm>  (e.g., "cal 0.60 0.90 200")
        float v0 = 0.0f, v1 = 0.0f, ppm = 0.0f;
        if (sscanf(line.c_str() + 4, "%f %f %f", &v0, &v1, &ppm) == 3 &&
            v0 >= 0.0f && v1 > v0 && v1 <= 4.0f && ppm > 0.0f) {
            coSensor.setCalibration(v0, v1, ppm);
            saveDeviceConfig();
            Serial.print(F("[CLI] ZE03 calibration updated: Vout0=")); Serial.print(v0, 4);
            Serial.print(F(" V, Vout1=")); Serial.print(v1, 4);
            Serial.print(F(" V, C_cal=")); Serial.print(ppm, 1); Serial.println(F(" ppm"));
        } else {
            Serial.println(F("[CLI ERROR] Usage: cal <vout0> <vout1> <cal_ppm>  (e.g. cal 0.60 0.90 200)"));
        }
    } else if (upper == "CALZERO") {
        if (coSensor.readImmediate()) {
            float span = coSensor.getVout1() - coSensor.getVout0();
            float newV0 = coSensor.data().voltageV;
            coSensor.setCalibration(newV0, newV0 + span, coSensor.getCalPpm());
            saveDeviceConfig();
            Serial.print(F("[CLI] Zero point set to current VO = "));
            Serial.print(newV0, 4); Serial.println(F(" V"));
        } else {
            Serial.println(F("[CLI ERROR] Failed to read ADS1115."));
        }
    } else if (upper == "CLEAN") {
        if (pmSensor.startFanCleaning()) {
            Serial.println(F("[SPS30] Manual fan cleaning started (10 seconds)..."));
        } else {
            Serial.println(F("[SPS30] Failed to start fan cleaning."));
        }
    } else if (upper == "RESET") {
        CO_DEVICE_ID = CO_DEFAULT_ADDR;
        PM_DEVICE_ID = PM_DEFAULT_ADDR;
        saveDeviceConfig();
        Serial.println(F("[CLI] Addresses reset to defaults (CO=144, PM=157)."));
    } else if (upper == "RESETCAL") {
        coSensor.setCalibration(ZE03_DEFAULT_VOUT0, ZE03_DEFAULT_VOUT1, ZE03_DEFAULT_CAL_PPM);
        saveDeviceConfig();
        Serial.println(F("[CLI] ZE03 calibration reset to manual defaults (0.6V, 0.9V, 200ppm)."));
    } else if (upper == "HELP" || upper == "?") {
        Serial.println(F("=========================================================="));
        Serial.println(F("      Serial Monitor Interactive Test Console (115200)    "));
        Serial.println(F("=========================================================="));
        Serial.println(F("  read                : Show live CO & all 10 SPS30 values"));
        Serial.println(F("  scan                : Show CO/PM addresses & ZE03 cal"));
        Serial.println(F("  i2c                 : Scan I2C bus (GP6/GP7)"));
        Serial.println(F("  setco <144-156>     : Set CO Modbus address"));
        Serial.println(F("  setpm <157-169>     : Set PM Modbus address"));
        Serial.println(F("  cal <v0> <v1> <ppm> : Set ZE03 inspection-report cal"));
        Serial.println(F("  calzero             : Capture current clean-air Vout0"));
        Serial.println(F("  clean               : Trigger SPS30 10s fan cleaning"));
        Serial.println(F("  reset               : Reset CO=144, PM=157"));
        Serial.println(F("  resetcal            : Reset ZE03 cal to 0.6V/0.9V/200ppm"));
        Serial.println(F("  <8-byte Hex Frame>  : Simulate Modbus RTU request"));
        Serial.println(F("=========================================================="));
    } else {
        Serial.println(F("[CLI ERROR] Unknown command. Type 'help'."));
    }
}

// =============================================================================
// 9. Arduino Setup
// =============================================================================

void setup() {
    Serial.begin(115200);
    delay(300);

    // Initialize RS-485 UART1 (GP8=TX, GP9=RX @ 9600 bps)
    rs485Begin(RS485_BAUD);

    // Initialize shared I2C1 bus (GP6=SDA, GP7=SCL @ 100 kHz)
#if defined(ARDUINO_ARCH_MBED)
    i2cBus.begin();
#else
    i2cBus.setSDA(I2C_SDA_PIN);
    i2cBus.setSCL(I2C_SCL_PIN);
    i2cBus.begin();
#endif
    i2cBus.setClock(I2C_CLOCK_HZ);

    // Load persisted CO/PM addresses and ZE03 calibration from Flash
    loadDeviceConfig();

    // Initialize sensors
    bool adsOk = coSensor.begin(i2cBus);
    bool spsOk = pmSensor.begin(i2cBus);

    Serial.println(F("=========================================================="));
    Serial.println(F("   Raspberry Pi Pico W - Dual RS-485 Sensor Slave (CO+PM) "));
    Serial.println(F("   I2C1 Pins : SDA=GP6, SCL=GP7 (100 kHz)"));
    Serial.println(F("   RS485 Pins: TX=GP8, RX=GP9 (9600 bps)"));
    Serial.print(F("   ADS1115 (0x48, A0 -> ZE03-CO): "));
    Serial.println(adsOk ? F("ONLINE") : F("NOT FOUND (will auto-retry)"));
    Serial.print(F("   SPS30   (0x69, SEL -> GND)   : "));
    Serial.println(spsOk ? F("ONLINE") : F("NOT FOUND (will auto-retry)"));
    Serial.print(F("   CO Slave Addr : ")); Serial.print(CO_DEVICE_ID);
    Serial.print(F(" (0x")); Serial.print(CO_DEVICE_ID, HEX); Serial.println(F(") [Band: 144-156]"));
    Serial.print(F("   PM Slave Addr : ")); Serial.print(PM_DEVICE_ID);
    Serial.print(F(" (0x")); Serial.print(PM_DEVICE_ID, HEX); Serial.println(F(") [Band: 157-169]"));
    Serial.println(F("   >> Type 'help' in Serial Monitor for commands <<"));
    Serial.println(F("=========================================================="));
}

// =============================================================================
// 10. Main Loop (Non-Blocking Sensor Polling + RS-485 Slave)
// =============================================================================

void loop() {
    unsigned long now = millis();

    // 1. Non-blocking periodic polling of both I2C sensors
    coSensor.tick(now);
    pmSensor.tick(now);

    // 2. Periodic USB Serial debug log
    static unsigned long lastLog = 0;
    if (now - lastLog >= STATUS_LOG_MS) {
        lastLog = now;
        printSensorReadings();
    }

    // 3. Interactive USB Serial Monitor input
    while (Serial.available() > 0) {
        char c = (char)Serial.read();
        if (c == '\r' || c == '\n') {
            if (usbSerialBuffer.length() > 0) {
                processSerialCommand(usbSerialBuffer);
                usbSerialBuffer = "";
            }
        } else {
            usbSerialBuffer += c;
        }
    }

    // 4. Receive and process RS-485 Modbus RTU frames
    while (rs485Serial.available() > 0) {
        uint8_t incoming = (uint8_t)rs485Serial.read();
        unsigned long tNow = millis();

        // Inter-frame gap timeout resets stale partial buffer
        if (rxIndex > 0 && (tNow - lastRxTimeMs > INTER_FRAME_GAP_MS)) {
            rxIndex = 0;
        }
        lastRxTimeMs = tNow;

        // Frame start sync: accept only CO addr, PM addr, Broadcast, or Wildcard
        if (rxIndex == 0 && !isAcceptedStartByte(incoming)) {
            continue;
        }

        rxBuf[rxIndex++] = incoming;

        if (rxIndex >= (int)sizeof(rxBuf)) {
            rxIndex = 0;
            continue;
        }

        // Standard FC03 / FC04 / FC06 requests are exactly 8 bytes
        if (rxIndex == MODBUS_REQ_LEN) {
            uint8_t func = rxBuf[1];
            if (func == FUNC_READ_HOLDING || func == FUNC_READ_INPUT || func == FUNC_WRITE_SINGLE) {
                handleModbusRequest();
                rxIndex = 0;
            }
        }
    }

    // Safety timeout for incomplete frames
    if (rxIndex > 0 && (millis() - lastRxTimeMs > INTER_FRAME_GAP_MS)) {
        rxIndex = 0;
    }
}
