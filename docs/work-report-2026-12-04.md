# รายงานสรุปการพัฒนาระบบ Vital Sign Monitor (Xaleid0x25C6scopiX)

**วันที่สรุป:** 4 ธันวาคม 2026  
**Branch หลักที่พัฒนา:** `development` (ล่าสุด `11653ff`)  
**ผลการทดสอบอัตโนมัติรวม:** `pytest gateway/tests cloud/tests` — **ผ่านครบ 46/46 tests** (`30` gateway + `16` cloud)

---

## 1. ภาพรวมสถาปัตยกรรมระบบ (System Architecture)

```mermaid
flowchart TD
  subgraph Node["Sensor Node (ESP32 - FreeRTOS)"]
    S1["MAX30102 (HR/SpO2)"]
    S2["MLX90614 (Custom SMBus+CRC8)"]
    S3["INA219 (Custom I2C Reg Driver)"]
    LCD["LCD 20x4 I2C"]
    ALERT["RGB LED + Active Buzzer (Local Alert)"]
    OTA["ArduinoOTA (E6)"]
    Q["Pending Retry Queue (32 slots)"]
  end

  subgraph GW["Gateway (Raspberry Pi)"]
    MQTT["MQTT Broker + Collector"]
    DEDUP["Dedup Window (256/node) + ACK"]
    DHT["DHT11 (Temp & Humidity)"]
    PROX["HC-SR04 + Servo (Local Proximity Actuator)"]
    SQLITE["SQLite Spool (PRAGMA FULL)"]
    DISC["Discord Webhook Alerts"]
  end

  subgraph Cloud["Cloud & Dashboard (FastAPI + Docker)"]
    API["FastAPI (/login, /measurements, /analyze, /analyze/chat, /config)"]
    DB["SQLite (Idempotent session_id)"]
    AI["Google Gemini AI (Non-clinical + Closed-loop)"]
    UI["Web Dashboard (index.html / styles.css / app.js)"]
  end

  Node -- "MQTT vsm/sensor/{node_id}" --> MQTT
  DEDUP -- "MQTT vsm/ack/{node_id}" --> Q
  MQTT --> DEDUP --> DHT --> SQLITE
  SQLITE -- "HTTPS + Bearer Token + Backoff" --> API
  API --> DB
  API --> AI
  AI -- "ai_decision (alert/monitor/normal)" --> SQLITE
  SQLITE --> DISC
  UI <-- "HTTPS (or HTTP in VSM_ENV=testing)" --> API
```

---

## 2. สรุปงานที่ทำแยกตามส่วนของระบบ

### 2.1 ฝั่ง Sensor Node (`sensor/node/`)
- **E1 — FreeRTOS Multitasking** ([node.ino](../sensor/node/node.ino))
  - แยกการทำงานออกเป็น **3 FreeRTOS tasks** พร้อมกำหนด priority และ core อย่างมีเหตุผล:
    1. `taskPulseOximeter` (Priority 3, Core 1): อ่าน FIFO ของ MAX30102 ที่ 100 Hz เพื่อจับชีพจรและคำนวณ SpO₂ ไม่ให้พลาด sample
    2. `taskAuxSensorsLcd` (Priority 2, Core 1): อ่านอุณหภูมิ MLX90614, ค่าไฟฟ้า INA219, อัปเดตจอ LCD 20×4, และสร้าง snapshot ส่งเข้าคิวทุก 2 วินาที
    3. `taskNetworkOta` (Priority 1, Core 0): จัดการ Wi-Fi, MQTT, `ArduinoOTA`, และส่งข้อมูลพร้อม ACK/retry
  - สื่อสารข้าม task ผ่าน `xReadingQueue` และป้องกัน race condition ด้วย `xI2cMutex` และ `xStateMutex`
- **E8 — Low-level I2C Register Drivers (ไม่ใช้ไลบรารี Adafruit)**
  - [mlx90614_driver.h](../sensor/node/mlx90614_driver.h): เขียน SMBus Repeated-Start (`Wire.endTransmission(false)`) อ่านรีจิสเตอร์ RAM `0x06` (Ambient) และ `0x07` (Object), ตรวจสอบ **CRC-8 PEC** (polynomial `0x07`) และ error bit `0x8000` เอง
  - [ina219_driver.h](../sensor/node/ina219_driver.h): เขียนรีจิสเตอร์ Configuration (`0x00 = 0x399F`) และ Calibration (`0x05 = 4096`) เองผ่าน I2C และอ่านค่า Bus Voltage (`0x02`), Shunt Voltage (`0x01`), Current (`0x04`), Power (`0x03`) โดยตรง
- **E4 — Node-side ACK & Retry Queue** ([node.ino](../sensor/node/node.ino))
  - เพิ่ม `pendingQueue` ขนาด 32 ช่อง เก็บข้อมูลที่ยังไม่ได้รับ ACK จาก Gateway
  - Subscribe `vsm/ack/<NODE_ID>` และ retry ส่งข้อมูลเรียงตาม `seq` ทุก 3 วินาที (สูงสุด 20 ครั้ง) จนกว่าจะได้รับ ACK
- **E6 — OTA Update** ([node.ino](../sensor/node/node.ino))
  - เปิดใช้งาน `ArduinoOTA` อัตโนมัติหลังเชื่อมต่อ Wi-Fi (`vsm-<NODE_ID>.local`) สำหรับอัปเดตเฟิร์มแวร์ไร้สาย

---

### 2.2 ฝั่ง Gateway (`gateway/`)
- **ปรับ Schema MQTT ให้ตรงกับ Sensor Node ครบ 11 ฟิลด์** ([gateway.py](../gateway/gateway.py))
  - เพิ่ม `parse_sensor_reading()` ตรวจสอบชนิดข้อมูลและความครบถ้วนของ `node_id`, `seq`, `hr`, `spo2`, `body_temp`, `amb_temp`, `bus_v`, `current_ma`, `power_mw`, `finger`, `uptime_ms` (รองรับ `null` เมื่อเซ็นเซอร์อ่านไม่ได้)
  - ปรับ `fake_reading()` และ `read_serial()` ให้ใช้รูปแบบเดียวกันทั้งหมด
- **E4 — Gateway ACK, Deduplication & Store-and-Forward** ([gateway.py](../gateway/gateway.py))
  - Subscribe `vsm/sensor/+` ด้วย `qos=1` และตอบ ACK กลับไปที่ `vsm/ack/<node_id>` ด้วย `{"node_id": ..., "seq": ...}`
  - เพิ่มหน้าต่าง deduplication (`MQTT_DEDUP_WINDOW = 256` ต่อโหนด) กันข้อมูลซ้ำเมื่อโหนด retry แต่ยังคงส่ง ACK ซ้ำกลับไป
  - เก็บข้อมูลลง SQLite (`spool/gateway_queue.sqlite3`, `PRAGMA synchronous=FULL`) พร้อม exponential backoff และ `session_id` idempotency key
- **M6 & M4 — ระบบแจ้งเตือน Discord Webhook + Closed-loop AI Alert** ([gateway.py](../gateway/gateway.py), [.env.example](../gateway/.env.example))
  - เพิ่ม `maybe_alert_discord()` แจ้งเตือนเข้า Discord ผ่าน `DISCORD_WEBHOOK_URL` (บังคับ HTTPS) พร้อม cooldown (`DISCORD_ALERT_COOLDOWN_SECONDS=60`) และ escalation จาก warning → critical
  - เพิ่ม `maybe_alert_discord_ai()` รับ `ai_decision` ที่ส่งกลับมาจาก Cloud หลังอัปโหลดแล้วแจ้งเตือนเข้า Discord อัตโนมัติแบบ closed-loop
- **Scalability & Measurement Tool** ([simulate_nodes.py](../gateway/simulate_nodes.py))
  - สร้างสคริปต์จำลองโหนด MQTT หลายโหนดพร้อมกัน (รองรับโหนดจำลองค่าผิดปกติสำหรับเดโม AI/Alert) พร้อมสรุปค่า **Packet Delivery Rate (PDR %)** และ **ACK RTT (mean / min / max)**

---

### 2.3 ฝั่ง Cloud Backend (`cloud/`)
- **M4 — Non-Clinical AI Health Insights & Follow-up Chat** ([main.py](../cloud/main.py), [.env.example](../cloud/.env.example))
  - รองรับคีย์จาก `GOOGLE_API_KEY` (และ fallback ไป `GEMINI_API_KEY`)
  - เพิ่ม `POST /analyze/chat` สำหรับถาม-ตอบสุขภาพต่อเนื่องหลายรอบ (`history`) อิงข้อมูลเซ็นเซอร์จริงของผู้ใช้ พร้อม `systemInstruction` ที่กำชับชัดเจนว่าเป็นคำแนะนำเบื้องต้น **non-clinical** ไม่วินิจฉัยโรค และมี fallback ออฟไลน์เมื่อไม่ได้ใส่คีย์
  - เพิ่มการประเมิน `ai_decision` แบบ closed-loop ใน `POST /measurements` ส่งกลับให้ Gateway ดำเนินการแจ้งเตือน
  - เพิ่ม `enforce_ai_rate_limit()` (`20` ครั้ง/นาที ต่อ IP) ป้องกันการยิง AI API ถี่เกินไป
- **Environment Mode (`VSM_ENV`)** ([main.py](../cloud/main.py))
  - เพิ่มตัวแปร `VSM_ENV` (`production` ค่าเริ่มต้น / `testing`) และ endpoint `GET /config`
  - ในโหมด `VSM_ENV=testing` จะผ่อนปรน CORS (`*`) และอนุญาตให้ Dashboard เชื่อมต่อแบบ HTTP ได้ ส่วน `production` บังคับ HTTPS และ CORS เข้มงวด
- **Docker Compose** ([docker-compose.yml](../cloud/docker-compose.yml), [README.md](../cloud/README.md))
  - เพิ่ม `docker-compose.yml` สำหรับรันทั้ง `api` (FastAPI + volume `vsm-data`) และ `dashboard` (`nginx:alpine`) พร้อมกัน

---

### 2.4 ฝั่ง Web Dashboard (`cloud/dashboard/`)
- **แยกโครงสร้างไฟล์ & รีดีไซน์ UI ตามแบบใน `UX-UI design/`**
  - แยก [index.html](../cloud/dashboard/index.html) ออกเป็น 3 ไฟล์ชัดเจน (`index.html`, [styles.css](../cloud/dashboard/styles.css), [app.js](../cloud/dashboard/app.js))
  - ปรับ UI โทนสีเขียว sage / ครีมตาม mockup: Hero Header + Date Pill, Health Profile Banner (แก้ไขได้และบันทึกลง `localStorage`), การ์ดสัญญาณชีพพร้อมคลื่น ECG/Wave SVG, กราฟแนวโน้มพร้อมปุ่ม Segmented ช่วงเวลา (`1 ชม.` / `6 ชม.` / `24 ชม.`) และการ์ด AI สไตล์ Gentle Reminder
- **AI Chat ในหน้า Dashboard & ความเสถียรของ UI**
  - เพิ่มกล่องแชตถาม-ตอบสุขภาพต่อเนื่องพร้อมปุ่มคำถามแนะนำและปุ่มล้างแชต (ใช้งานได้ทั้งโหมดจริงและ `?demo=1`)
  - เพิ่ม `fetchWithTimeout()` (`AbortController`) + `isRefreshing` lock ป้องกันหน้าเว็บค้าง/ยิงซ้อนเมื่อเน็ตช้า (Test Plan ข้อ 3)
  - อัปเดตวันที่อัตโนมัติทุกรอบรีเฟรชเผื่อเปิดข้ามเที่ยงคืน (Test Plan ข้อ 9)
  - รองรับ HTTP อัตโนมัติเมื่อ backend อยู่ในโหมด `VSM_ENV=testing` (เช็กผ่าน `GET /config`)
  - แสดงค่าเซ็นเซอร์ใหม่ (`dht_temp`/`amb_temp`, `dht_humidity`, `bus_v`, `power_mw`) และส่งออกครบทุกคอลัมน์ใน CSV
- **แก้ชื่อโฟลเดอร์เพื่อความเข้ากันได้บน Windows**: เปลี่ยนชื่อ `UX:UI design/` → `UX-UI design/` (commit `4f758ac`)

---

## 3. ตารางสรุปความสอดคล้องกับเกณฑ์ให้คะแนน

| หมวด | รายการ | สถานะ | หลักฐานอ้างอิง |
| :--- | :--- | :---: | :--- |
| **M1** | ≥5 sensor types (≥2 node, ≥2 gateway) | ผ่าน | Node: MAX30102, MLX90614, INA219 (3) / Gateway: LM35, DHT11, HC-SR04 (3) |
| **M2** | ≥1 physical actuator | ผ่าน | Proximity Servo ใน [pi_hardware.py](../gateway/pi_hardware.py) |
| **M3** | Node → Gateway transmission | ผ่าน | MQTT `vsm/sensor/<NODE_ID>` ใน [node.ino](../sensor/node/node.ino) & [gateway.py](../gateway/gateway.py) |
| **M4** | AI closed-loop decision | ผ่าน | `POST /measurements` → `ai_decision` → `maybe_alert_discord_ai()` |
| **M5** | Cloud storage + Dashboard | ผ่าน | [main.py](../cloud/main.py) (SQLite) + `cloud/dashboard/` |
| **M6** | Notification system | ผ่าน | Discord Webhook (`DISCORD_WEBHOOK_URL`) ใน [gateway.py](../gateway/gateway.py) |
| **E1** | RTOS multitasking | ผ่าน | 3 FreeRTOS tasks + Queue + Mutex ใน [node.ino](../sensor/node/node.ino) |
| **E4** | Reliable communication | ผ่าน | MQTT ACK/retry + Dedup + SQLite store-and-forward + `session_id` |
| **E5** | Security | ผ่าน | HTTPS + TLS verify, scrypt, rate limit, `VSM_ENV=production`, no secrets |
| **E6** | OTA update | ผ่าน | `ArduinoOTA` ใน [node.ino](../sensor/node/node.ino) |
| **E8** | Low-level I2C driver | ผ่าน | [mlx90614_driver.h](../sensor/node/mlx90614_driver.h) & [ina219_driver.h](../sensor/node/ina219_driver.h) |

---

## 4. รายการ Commit หลักที่ทำไป (บน `development`)

| Commit | วันที่ | รายละเอียด |
| :--- | :--- | :--- |
| `9893f66` | 2026-11-30 | ปรับ MQTT payload ใน Gateway ให้ตรงกับ Sensor Node ครบ 11 ฟิลด์ |
| `a432e8d` / `0f936b3` | 2026-11-30 | แยก `styles.css` และ `app.js` ออกจาก `index.html` และ merge ขึ้น `development` |
| `4f758ac` | 2026-12-04 | แก้ชื่อโฟลเดอร์ `UX:UI design/` → `UX-UI design/` ให้ pull บน Windows ได้ |
| `1fed367` | 2026-12-04 | รีดีไซน์ Dashboard ตาม mockup + เพิ่ม Non-clinical AI follow-up chat (`GOOGLE_API_KEY`), rate limit, fetch timeout, CSV ครบทุกฟิลด์ |
| `7559a84` | 2026-12-04 | เพิ่มระบบแจ้งเตือน Discord Webhook + cooldown ใน Gateway |
| `33e9b31` | 2026-12-04 | เพิ่ม `VSM_ENV=testing` ผ่อนปรน CORS และ HTTPS สำหรับการทดสอบ |
| `da2c85b` | 2026-12-04 | เพิ่ม `cloud/docker-compose.yml` สำหรับรัน API + Dashboard |
| `f869eed` | 2026-12-04 | เพิ่ม MQTT ACK, Retry Queue (32 ช่อง), และ Deduplication ระหว่าง Node ↔ Gateway (E4) |
| `11653ff` | 2026-12-04 | เพิ่ม M4 closed-loop AI, E1 FreeRTOS 3 tasks, E6 ArduinoOTA, E8 Custom I2C Drivers (MLX90614 & INA219), และ `simulate_nodes.py` |
