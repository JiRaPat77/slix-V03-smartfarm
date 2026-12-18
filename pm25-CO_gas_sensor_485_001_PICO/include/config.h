#pragma once
#include <Arduino.h>

// =============================================================================
// 1. Hardware Pin Configuration (Raspberry Pi Pico W / RP2040)
// =============================================================================

// Shared I2C Bus (I2C1 on RP2040): Sensirion SPS30 + ADS1115 (ZE03-CO)
#define I2C_SDA_PIN          6       // GP6 (Pin 9)  -> I2C1 SDA
#define I2C_SCL_PIN          7       // GP7 (Pin 10) -> I2C1 SCL
#define I2C_CLOCK_HZ         100000  // 100 kHz standard mode (SPS30 max speed)

// RS-485 Interface (UART1 on RP2040, matching rain_485_004_PICO / ultra_485_004_PICO)
#define RS485_TX_PIN         8       // GP8 (Pin 11) -> RS-485 DI / RXD
#define RS485_RX_PIN         9       // GP9 (Pin 12) -> RS-485 RO / TXD
#define RS485_BAUD           9600    // 9600 bps, 8N1

// Set to -1 for auto-direction RS-485 modules (e.g. XY-017 / MAX13487 / Waveshare).
// Set to GPIO pin number if using a manual MAX485 DE/RE control pin.
#define RS485_DE_RE_PIN      -1

// =============================================================================
// 2. I2C Sensor Addresses & Calibration Parameters
// =============================================================================

// Sensirion SPS30 Particulate Matter Sensor
// IMPORTANT: Pull SPS30 Pin 4 (SEL) to GND before power-up to select I2C mode.
#define SPS30_I2C_ADDR       0x69

// ADS1115 16-bit ADC (ADDR pin to GND = 0x48)
#define ADS1115_I2C_ADDR     0x48
#define ADS1115_CO_CHANNEL   0       // Channel A0 connected to ZE03 VO pin

// Winsen ZE03-CO Electrochemical Gas Sensor (Manual V2.8, page 4-5)
// Formula (page 5):
//   N = (C_cal / (Vout1 - Vout0)) * (Voutx - Vout0)
//
// IMPORTANT: Vout0 and Vout1 are printed on the factory Inspection Report
// delivered with each ZE03-CO module. The values below are the example values
// from the ZE03 manual (page 5):
//   - Zero voltage (clean air): Vout0 = 0.6 V
//   - Test gas concentration  : C_cal = 200 ppm CO -> Vout1 = 0.9 V
// Update these constants (or calibrate via Serial CLI 'cal') to match your unit!
#define ZE03_DEFAULT_VOUT0   0.600f  // Volts at 0 ppm CO (clean air)
#define ZE03_DEFAULT_VOUT1   0.900f  // Volts at ZE03_DEFAULT_CAL_PPM CO
#define ZE03_DEFAULT_CAL_PPM 200.0f  // Test gas concentration (ppm)
#define ZE03_MAX_PPM         1000.0f // ZE03-CO detection range max (0-1000 ppm)

// ZE03-CO analog live-zero fault thresholds (Normal VO range: 0.6 V - 3.0 V)
//   - Below ZE03_FAULT_LOW_V  : ZE03 unpowered, shorted to GND, or open wire
//                               (add a 100k-1M ohm pull-down resistor on A0->GND
//                                so an unplugged VO wire drops cleanly to 0 V)
//   - Above ZE03_FAULT_HIGH_V : VO shorted to VCC / ADC over-range
#define ZE03_FAULT_LOW_V     0.250f
#define ZE03_FAULT_HIGH_V    3.250f

// =============================================================================
// 3. Modbus RTU Dual-Virtual-Slave Address Configuration (SLIX v4 PnP Bands)
// =============================================================================

// Virtual Slave 1: CO Gas Sensor (Band: 144 - 156 / 0x90 - 0x9C)
#define CO_DEFAULT_ADDR      144     // 0x90
#define CO_MIN_ADDR          144     // 0x90
#define CO_MAX_ADDR          156     // 0x9C

// Virtual Slave 2: PM Sensor - SPS30 (Band: 157 - 169 / 0x9D - 0xA9)
#define PM_DEFAULT_ADDR      157     // 0x9D
#define PM_MIN_ADDR          157     // 0x9D
#define PM_MAX_ADDR          169     // 0xA9

// Address matching mode:
//   0 (Recommended / SLIX v4 PnP standard):
//       Respond only to the assigned CO_DEVICE_ID (within 144-156) and
//       PM_DEVICE_ID (within 157-169), plus broadcast/wildcard management.
//       Prevents duplicate discovery when the main board scans the full band.
//   1 (Range-wildcard mode):
//       Respond to ANY address in 144-156 with CO data, and ANY address in
//       157-169 with PM data (echoing the queried slave address).
//       Use ONLY if this Pico is the sole CO/PM board on the bus and the
//       master polls arbitrary addresses in those bands without enrollment.
#define ACCEPT_ANY_ADDR_IN_RANGE 0

#define BROADCAST_ADDR       0x00
#define WILDCARD_ADDR        0xFF

// Modbus Function Codes
#define FUNC_READ_HOLDING    0x03
#define FUNC_READ_INPUT      0x04
#define FUNC_WRITE_SINGLE    0x06

// Modbus Exception Codes (returned as [addr, func | 0x80, exCode, crcLo, crcHi])
#define MODBUS_EX_ILLEGAL_ADDR   0x02  // Illegal Data Address
#define MODBUS_EX_SLAVE_FAILURE  0x04  // Slave Device Failure (sensor offline / fault)

// Modbus Register Map - Common Management Registers (both virtual slaves)
#define REG_DEVICE_ADDR      0x0100  // FC03: read current ID | FC06: set new ID
#define REG_RESET_ADDR       0x0200  // FC06: reset ID back to band default

// Modbus Register Map - CO Virtual Slave (Addresses 144 - 156)
//   0x0000 : CO concentration (ppm, uint16, 0-1000)         <- SLIX v4 main board reads reg 0x0000, qty=1
//   0x0001 : CO concentration x 10 (0.1 ppm, uint16)        <- Optional high-res reading
//   0x0002 : ZE03 VO voltage (mV, uint16, e.g. 600 = 0.6V)  <- Optional diagnostic
#define CO_REG_COUNT         3

// Modbus Register Map - PM Virtual Slave (Addresses 157 - 169)
//   0x0000 : Mass Conc. PM2.5  (ug/m3, uint16)              <- SLIX v4 main board reads reg 0x0000, qty=2
//   0x0001 : Mass Conc. PM10   (ug/m3, uint16)              <-   [0]=PM2.5, [1]=PM10
//   0x0002 : Mass Conc. PM1.0  (ug/m3, uint16)              <- Extra SPS30 mass channels
//   0x0003 : Mass Conc. PM4.0  (ug/m3, uint16)
//   0x0004 : Number Conc. PM0.5 (#/cm3, uint16)             <- Extra SPS30 number channels
//   0x0005 : Number Conc. PM1.0 (#/cm3, uint16)
//   0x0006 : Number Conc. PM2.5 (#/cm3, uint16)
//   0x0007 : Number Conc. PM4.0 (#/cm3, uint16)
//   0x0008 : Number Conc. PM10  (#/cm3, uint16)
//   0x0009 : Typical Particle Size x 100 (0.01 um, uint16)
#define PM_REG_COUNT         10

// =============================================================================
// 4. Timing Constants
// =============================================================================
#define MODBUS_REQ_LEN       8
#define INTER_FRAME_GAP_MS   20      // Frame boundary timeout for 9600 bps
#define SPS30_POLL_MS         1000   // SPS30 updates every 1 s
#define SPS30_RETRY_INIT_MS   5000   // Retry init if SPS30 was absent/faulted
#define SPS30_STALE_TIMEOUT_MS 15000 // >15 s without valid update -> fault (allows 10 s fan clean)
#define ADS_POLL_MS           250    // Trigger ADS1115 conversion every 250 ms
#define ADS_CONV_WAIT_MS      15     // Wait >= 8 ms for 128 SPS conversion
#define CO_STALE_TIMEOUT_MS   5000   // >5 s without fresh ADS1115 sample -> fault
#define STATUS_LOG_MS         5000   // Periodic USB Serial status print
