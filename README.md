# Smart Laundry Monitor: Vibration-Based Washing Machine Completion Detection

Team 23: Elena, Bryan, Eleni · Internet of Things, Fall 2026

A small ESP32 device that attaches to a washing machine, measures its
vibration, and publishes the data over Wi-Fi (MQTT over TLS) to a cloud
broker. A Node-RED dashboard shows live and historical values and detects when
the cycle has finished, so users don't have to keep checking the laundry room.

## How it works

MPU-6050 --I2C--> ESP32 --Wi-Fi + TLS (MQTT)--> Cloud broker --> Node-RED dashboard --> notification

- The ESP32 samples the MPU-6050 at 50 Hz and computes a 3-axis AC RMS
  vibration value (gravity removed) over each publish window.
- Every 5 seconds it publishes one JSON telemetry message.
- Each message is signed with the ATECC608A secure element (ECDSA P-256 / ES256).
  The signature is published on a separate topic.
- The device verifies the broker's TLS certificate, authenticates with a
  username and password, and reconnects automatically (exponential backoff)
  after Wi-Fi or broker outages.
- A retained `online` / `offline` status (with an MQTT last-will) shows device
  availability.
- Cycle classification and notifications are done on the Node-RED side.

## Hardware

| Component | Qty | Purpose |
|---|---|---|
| ESP32 DevKit V1 | 1 | Microcontroller + Wi-Fi |
| MPU-6050 accelerometer/gyro | 1 | Vibration sensing |
| ATECC608A secure element | 1 | Signs telemetry |
| Potentiometer | 1 | Adjustable vibration threshold (reported as %) |
| SPI SSD1306 OLED | 1 | Local status (Wi-Fi, TLS, signing) |
| Breadboard, jumper wires, USB cable | - | Wiring |
| USB power bank / wall adapter | 1 | Power |

### Wiring

| Part | Part pin | ESP32 pin |
|---|---|---|
| MPU-6050 | VCC | 3V3 |
| MPU-6050 | GND | GND |
| MPU-6050 | SDA | GPIO 21 |
| MPU-6050 | SCL | GPIO 22 |
| MPU-6050 | AD0 | GND (I2C address 0x68) |
| ATECC608A (Qwiic) | SDA / SCL | GPIO 21 / GPIO 22 (shared I2C bus, address 0x60) |
| Potentiometer | Outer pins | 3V3 and GND |
| Potentiometer | Wiper | GPIO 34 (ADC1, input-only) |
| SPI OLED (SSD1306) | SCK | GPIO 18 |
| SPI OLED | MOSI | GPIO 23 |
| SPI OLED | CS | GPIO 5 |
| SPI OLED | DC | GPIO 16 |
| SPI OLED | RST | GPIO 17 |
| SPI OLED | VCC / GND | 3V3 / GND |

All pin numbers are defined in `include/iot_common.h` (`IoTPins`).

## Software requirements

- PlatformIO or Arduino IDE with the ESP32 board package
- Libraries: PubSubClient, Adafruit MPU6050, Adafruit Unified Sensor,
  SparkFun ATECCX08a Arduino Library
- Project headers: `iot_common.h`, `iot_display.h`, `iot_provision.h`, `iot_ca_certs.h`
- Node-RED with the dashboard and MQTT nodes

## Setup

1. **Clone** the repo and open it in PlatformIO / Arduino IDE.
2. **Set the team ID** in `main.cpp` (`#define TEAM_ID "T23"`).
3. **Build and flash** to the ESP32 DevKit V1.
4. **Provision credentials.** No secrets are stored in this repository. Open the
   Serial Monitor (115200 baud). At boot, type `PROVISION` within 3 seconds
   (this happens automatically if the board has no saved credentials) and enter:
   - Wi-Fi SSID and password
   - MQTT host (cluster hostname, no `mqtts://` prefix)
   - MQTT username and password

   These are saved in the board's NVS flash. Type `FORGET` to erase them.
5. **Create the broker credentials** in your MQTT cloud console (TLS on port 8883).
6. **Import the Node-RED flow** from `node-red/flow.json` [adjust path], set the
   broker host and credentials in the MQTT node, and deploy.
7. **Mount the sensor** firmly on the washer. Placement affects the readings, so
   tune the potentiometer threshold after mounting.

### Secure element

The ATECC608A must be provisioned and locked beforehand. The firmware
never locks it. If the chip is missing or unlocked, the device keeps running
unsigned and reports `not signing` on the display.

## MQTT topics and message format

| Topic | Content | Retained |
|---|---|---|
| `iot/T23/telemetry` | Sensor JSON (every 5 s) | No |
| `iot/T23/telemetry/sig` | ES256 signature of the exact telemetry payload | No |
| `iot/T23/pubkey` | Device public key (hex, X‖Y), for verification | Yes |
| `iot/T23/status` | `online` / `offline` (last-will) | Yes |

Sample telemetry:

    {"seq":142,"ax":0.180,"ay":-0.040,"az":9.830,"gx":0.010,"gy":-0.020,"gz":0.000,
     "temp_c":23.45,"rms":0.0312,"pot_pct":65,"rssi":-58,"uptime_s":710}

| Field | Meaning | Unit |
|---|---|---|
| `seq` | Monotonic message counter (detects loss) | - |
| `ax, ay, az` | Acceleration | m/s² |
| `gx, gy, gz` | Angular velocity | rad/s |
| `temp_c` | MPU-6050 die temperature | °C |
| `rms` | 3-axis AC RMS vibration over the last window (gravity removed) | m/s² |
| `pot_pct` | Potentiometer setting | 0-100 % |
| `rssi` | Wi-Fi signal strength | dBm |
| `uptime_s` | Seconds since boot | s |

Fields are `null` if the MPU-6050 is not detected.

Signature message:

    {"seq":142,"alg":"ES256","sig":"<128 hex chars>"}

To verify, hash the exact telemetry payload string with SHA-256 and check the
signature against the public key on `iot/T23/pubkey`.

## Serial console

Type `HELP` for the list:

`STATUS` · `PUB` (publish now) · `PUBKEY` · `CA GOOD` · `CA WRONG` (demo that a
wrong CA makes the TLS handshake fail) · `PROVISION` · `FORGET`

