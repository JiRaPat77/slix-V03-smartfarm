# Raspberry Pi Pico W — RS-485 Dual Sensor Slave (SPS30 PM + ZE03-CO)

โปรเจกต์ PlatformIO สำหรับ **Raspberry Pi Pico W (RP2040)** ทำหน้าที่เป็น **RS-485 Modbus RTU Dual Virtual-Slave** อ่านค่าเซนเซอร์ 2 ตัวผ่านบัส I2C เดียวกัน แล้วตอบข้อมูลกลับไปยังบอร์ดหลักตามช่วง Address ที่กำหนด

---

## การต่อวงจร (Hardware Pinout)

| อุปกรณ์ / ฟังก์ชัน | ขา Pico W | คำอธิบาย |
| :--- | :--- | :--- |
| **I2C1 SDA** | **GP6** (Pin 9) | ต่อร่วมกันระหว่าง SPS30 (Pin 2 SDA) และ ADS1115 (SDA) + Pull-up 4.7k–10kΩ ไป 3.3V |
| **I2C1 SCL** | **GP7** (Pin 10) | ต่อร่วมกันระหว่าง SPS30 (Pin 3 SCL) และ ADS1115 (SCL) + Pull-up 4.7k–10kΩ ไป 3.3V |
| **SPS30 SEL (Pin 4)** | **GND** | **จำเป็นต้องต่อลง GND ก่อนจ่ายไฟ** เพื่อเลือกโหมด I2C (`0x69`) |
| **ADS1115 ADDR** | **GND** | ตั้ง I2C Address = `0x48` |
| **ADS1115 A0** | **ZE03 VO** | รับสัญญาณแรงดันอนาล็อก (`0.6 – 3.0 V`) จากขา `VO` ของโมดูล ZE03-CO (แนะนำต่อ R Pull-down `100 kΩ` จาก `A0` ลง `GND` เพื่อให้ตรวจจับสายหลุดได้แม่นยำ) |
| **RS-485 TX (DI)** | **GP8** (Pin 11) | UART1 TX ต่อเข้าขา DI / RXD ของโมดูล RS-485 |
| **RS-485 RX (RO)** | **GP9** (Pin 12) | UART1 RX ต่อเข้าขา RO / TXD ของโมดูล RS-485 |
| **RS-485 DE/RE** | `-1` (Auto) | ค่าเริ่มต้นสำหรับโมดูล Auto-direction (แก้ `RS485_DE_RE_PIN` ใน `include/config.h` หากใช้ MAX485 แบบควบคุมขาเอง) |
| **ไฟเลี้ยง** | **5V (VBUS) / 3.3V** | SPS30 และ ZE03 ใช้ไฟเลี้ยง **5V**, ADS1115 แนะนำใช้ **3.3V** ให้ตรงระดับลอจิก I2C ของ Pico |

---

## สมการคำนวณค่า CO (Winsen ZE03-CO)

อ้างอิงจาก `ze03-electrochemical-module-manualv2_8(5).pdf` หน้า 4–5:

$$N = \frac{C_{\text{cal}}}{V_{\text{out}1} - V_{\text{out}0}} \times (V_{\text{out}x} - V_{\text{out}0})$$

- ค่าเริ่มต้นในโค้ดใช้ตามตัวอย่างหน้า 5 ของคู่มือ: `Vout0 = 0.6 V`, `Vout1 = 0.9 V`, `C_cal = 200 ppm` (ช่วงวัด `0–1000 ppm`, ความละเอียด `1 ppm`)
- **ข้อควรทราบ**: คู่มือระบุว่าค่า $V_{\text{out}0}$ และ $V_{\text{out}1}$ จริงของแต่ละตัวจะอยู่ใน **Inspection Report** ที่แถมมากับโมดูล สามารถแก้ได้ใน `include/config.h` หรือพิมพ์คำสั่ง `cal <vout0> <vout1> <cal_ppm>` ผ่าน Serial Monitor (บันทึกลง Flash ถาวร)
- ควรอุ่นเครื่อง ZE03 อย่างน้อย **5 นาที** เมื่อจ่ายไฟครั้งแรกตามคู่มือ

---

## ค่าที่ Sensirion SPS30 อ่านได้ (10 ค่า)

อ้างอิงจาก `Sensirion_SPS30_Particulate_Matter_Sensor_v0.9_D1__1_.pdf` หน้า 2, 14–15:
1. **Mass Concentration (4 ค่า, µg/m³, ช่วง 0–1000)**: `PM1.0`, `PM2.5`, `PM4.0`, `PM10`
2. **Number Concentration (5 ค่า, #/cm³, ช่วง 0–3000)**: `NC0.5`, `NC1.0`, `NC2.5`, `NC4.0`, `NC10`
3. **Typical Particle Size (1 ค่า, µm)**: ขนาดอนุภาคเฉลี่ย

---

## Modbus RTU Dual-Slave Register Map (9600 bps, 8N1)

### 1. CO Gas Slave — ช่วง Address `144 – 156` (`0x90 – 0x9C`), ค่าเริ่มต้น `144` (`0x90`)

| Register | FC | คำอธิบาย |
| :--- | :--- | :--- |
| `0x0000` | `0x03` / `0x04` | **CO Concentration** (`ppm`, uint16, 0–1000) — ตรงกับบอร์ดหลัก SLIX v4 (`qty=1`) |
| `0x0001` | `0x03` / `0x04` | CO Concentration × 10 (`0.1 ppm`, uint16) |
| `0x0002` | `0x03` / `0x04` | แรงดันขา VO ของ ZE03 (`mV`, uint16 เช่น `600` = `0.600 V`) |
| `0x0100` | `0x03` | อ่าน Address ปัจจุบันของฝั่ง CO |
| `0x0100` | `0x06` | เปลี่ยน Address ของฝั่ง CO (รับค่า `144 – 156`) |
| `0x0200` | `0x06` | รีเซ็ต Address ของฝั่ง CO กลับเป็น `144` |

### 2. PM Slave (SPS30) — ช่วง Address `157 – 169` (`0x9D – 0xA9`), ค่าเริ่มต้น `157` (`0x9D`)

| Register | FC | คำอธิบาย |
| :--- | :--- | :--- |
| `0x0000` | `0x03` / `0x04` | **Mass PM2.5** (`µg/m³`, uint16) — ตรงกับบอร์ดหลัก SLIX v4 (`qty=2` จะได้ `[PM2.5, PM10]`) |
| `0x0001` | `0x03` / `0x04` | **Mass PM10** (`µg/m³`, uint16) |
| `0x0002` | `0x03` / `0x04` | Mass PM1.0 (`µg/m³`, uint16) |
| `0x0003` | `0x03` / `0x04` | Mass PM4.0 (`µg/m³`, uint16) |
| `0x0004` | `0x03` / `0x04` | Number Conc. PM0.5 (`#/cm³`, uint16) |
| `0x0005` | `0x03` / `0x04` | Number Conc. PM1.0 (`#/cm³`, uint16) |
| `0x0006` | `0x03` / `0x04` | Number Conc. PM2.5 (`#/cm³`, uint16) |
| `0x0007` | `0x03` / `0x04` | Number Conc. PM4.0 (`#/cm³`, uint16) |
| `0x0008` | `0x03` / `0x04` | Number Conc. PM10 (`#/cm³`, uint16) |
| `0x0009` | `0x03` / `0x04` | Typical Particle Size × 100 (`0.01 µm`, uint16) |
| `0x0100` | `0x03` | อ่าน Address ปัจจุบันของฝั่ง PM |
| `0x0100` | `0x06` | เปลี่ยน Address ของฝั่ง PM (รับค่า `157 – 169`) |
| `0x0200` | `0x06` | รีเซ็ต Address ของฝั่ง PM กลับเป็น `157` |

> หมายเหตุ: หากต้องการให้ Pico ตอบ **ทุก Address** ในช่วง `144–156` (CO) และ `157–169` (PM) โดยไม่จำกัดเฉพาะ Address ที่ตั้งไว้ สามารถเปลี่ยน `#define ACCEPT_ANY_ADDR_IN_RANGE 1` ใน `include/config.h` (ค่าเริ่มต้นคือ `0` เพื่อไม่ให้บอร์ดหลัก SLIX v4 สแกนเจอเซนเซอร์ซ้ำ 13 ตัวต่อประเภท)

### การตอบกลับเมื่อเซนเซอร์เสีย / หลุด (Modbus Exception `0x04`)

เมื่อบอร์ดหลักอ่านค่า (`FC 0x03` / `0x04`) แต่เซนเซอร์ฝั่งนั้นมีปัญหา Pico จะตอบกลับเป็น **Modbus Exception Frame 5 ไบต์** (`[Addr, Func|0x80, 0x04, CRC_Lo, CRC_Hi]`, Code `0x04` = Slave Device Failure) ทันทีโดยไม่กระทบอีกเซนเซอร์หนึ่ง:
- **ฝั่ง PM (SPS30)**: ตอบ Exception `0x04` เมื่อ I2C ไม่ตอบ / ยังไม่มีข้อมูลที่ผ่าน CRC / ข้อมูลไม่อัปเดตเกิน `15 วินาที`
- **ฝั่ง CO (ADS1115 + ZE03-CO)**: ตอบ Exception `0x04` เมื่อ ADS1115 I2C ไม่ตอบ / ข้อมูลไม่อัปเดตเกิน `5 วินาที` / แรงดัน `VO < 0.25 V` (ZE03 ไฟดับ, ช็อต GND, หรือสายขาดเมื่อมี R Pull-down `100 kΩ`) / แรงดัน `VO > 3.25 V` (ช็อตไฟเลี้ยงหรือเกินช่วง ADC)
- คำสั่งอ่าน/เปลี่ยน Address (`0x0100`) และ Reset (`0x0200`) ยังคงตอบกลับได้ตามปกติแม้เซนเซอร์จะหลุด

---

## การทดสอบผ่าน USB Serial Monitor (`115200 bps`)

- `read` — อ่านและแสดงค่า CO + ค่า SPS30 ทั้ง 10 ค่าทันที
- `i2c` — สแกนอุปกรณ์บน I2C1 (GP6/GP7) เพื่อตรวจ `0x48` และ `0x69`
- `scan` — แสดง Address ปัจจุบันของ CO/PM และค่าคาลิเบรต ZE03
- `setco 145` / `setpm 158` — เปลี่ยน Address และบันทึกลง Flash
- `cal 0.60 0.90 200` — ตั้งค่าคาลิเบรต ZE03 ตาม Inspection Report
- `calzero` — จับแรงดันอากาศบริสุทธิ์ปัจจุบันเป็นค่า `Vout0`
- `clean` — สั่ง SPS30 เป่าพัดลมทำความสะอาด (10 วินาที)
- `reset` — รีเซ็ต Address กลับเป็น CO=144, PM=157
- วาง Hex Frame 8 ไบต์เพื่อจำลอง Modbus Master ได้โดยตรง:
  - อ่าน CO (Addr `144` / `0x90`, Reg `0x0000`, Qty `1`): `90 03 00 00 00 01 98 8B`
  - อ่าน PM2.5 + PM10 (Addr `157` / `0x9D`, Reg `0x0000`, Qty `2`): `9D 03 00 00 00 02 D9 97`
  - อ่าน Mass PM ทั้ง 4 ค่า (Addr `157` / `0x9D`, Reg `0x0000`, Qty `4`): `9D 03 00 00 00 04 59 95`
  - อ่าน SPS30 ทั้ง 10 ค่า (Addr `157` / `0x9D`, Reg `0x0000`, Qty `10`): `9D 03 00 00 00 0A D8 51`
  - เปลี่ยน Address ฝั่ง CO จาก `144` เป็น `145`: `90 06 01 00 00 91 55 1B`
  - เปลี่ยน Address ฝั่ง PM จาก `157` เป็น `158`: `9D 06 01 00 00 9E 14 02`
