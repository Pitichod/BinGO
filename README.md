# BinGO

BinGO is an ESP32 smart waste sorter. It waits for an item to settle on the weighing tray, photographs it, and uses a YOLO classification model over HTTPS to choose a bin. The tray rotates into position, tips toward the selected bin, and returns home. The load cell verifies whether the tray emptied; if the item remains, the node retries the same bin and reports a stuck item on the gateway LCD, Serial Monitor, Blynk Cloud, and the SmartBin owner dashboard.

| Board | Hardware and role |
| --- | --- |
| [Sensor node](arduino/BinGoSensorNode/BinGoSensorNode.ino) | ESP32 Dev Module, HX711 with a 5 kg load cell, two HC-SR04 distance sensors (interrupt-driven ECHO, pins reserved for two more), and two MG996R servos. |
| [Gateway](arduino/BinGoGateway/BinGoGateway.ino) | ESP32 Dev Module, 16×2 I²C LCD, DHT11, and BH1750FVI (custom low-level I²C driver). Runs 6 FreeRTOS tasks pinned to Core 1 for ESP-NOW telemetry/retries, LCD UI, environment sensing, YOLO HTTPS inference, Blynk TLS telemetry with store-and-forward buffering, and SmartBin HTTPS dashboard uploads. |
| [Camera](arduino/BinGoCamera/BinGoCamera.ino) | AI Thinker ESP32-CAM with OV3660 (`FRAMESIZE_QVGA`, flash disabled by default to avoid brownout on shared 5 V power). Sends CRC32-verified JPEGs (≤ 24 KB) to the gateway over UART. |

## Embedded Engineering Highlights (6 Items Implemented)

- **RTOS multitasking (E1)**: Gateway runs 6 FreeRTOS tasks pinned to Core 1 (leaving Core 0 dedicated to Wi-Fi/ESP-NOW) with reasoned priorities (`espNowTask` P3, `yoloTask` P2, `lcdTask` P2, `environmentSensorTask` P1, `blynkTask` P1, `cloudTask` P1), communicating via Queues (`sensorReplies`, `sortCommands`, `yoloJobs`, `lcdPages`, `cloudItems`) and Mutexes (`i2cMutex`, `cloudTlsMutex`, `cloudRingMutex`, `cameraUartMutex`). Background cloud and DHT11 tasks yield immediately during YOLO inference and OTA updates.
- **Interrupt-driven I/O (E2)**: Sensor node measures HC-SR04 ECHO pulses via `IRAM_ATTR echoIsr()` (`CHANGE` interrupt + `esp_timer_get_time()`) and deferred processing through `echoDurationQueue` instead of busy-polling `pulseIn()`. Ultrasonic reads are cached while the servos are moving.
- **Reliable communication (E4)**: ESP-NOW sort commands use sequence numbers with automatic retry (up to 3 retries) on the gateway and deduplication (`lastSortSeq`) on the sensor node. Camera UART transfers verify frame length, JPEG markers, and CRC32. YOLO HTTPS retries once on transient transport timeouts, and cloud telemetry uses a 16-entry store-and-forward ring buffer in [BlynkCloud.h](arduino/BinGoGateway/BlynkCloud.h) plus queued retries in [Cloud.h](arduino/BinGoGateway/Cloud.h).
- **Security (E5)**: YOLO API and SmartBin dashboard uploads use HTTPS with root CA verification (`esp_crt_bundle_attach`) and token/key auth; Blynk uses TLS (`BlynkSimpleEsp32_SSL.h`, port 443). All secrets (`OtaSecrets.h`, `YoloSecrets.h`, `BlynkSecrets.h`, `CloudSecrets.h`, `EspNowPeer.h`) are excluded via `.gitignore`.
- **OTA updates (E6)**: Password-protected `ArduinoOTA` is enabled on all three boards (`bingo-gateway`, `bingo-sensor-node`, `bingo-camera`), with safety hooks (`cancelDump` stopping servo PWM on the sensor node, `otaInProgress` pausing cloud/DHT11/ESP-NOW probes on the gateway, and flash off on the camera).
- **Low-level peripheral driver (E8)**: [BH1750Driver.h](arduino/BinGoGateway/BH1750Driver.h) implements a datasheet-level I²C opcode and `MTreg` driver for the BH1750FVI without an external library.

## Verified Performance (10-Round End-to-End Stress Test)

Measured over 10 consecutive remote capture cycles (`Blynk V5 → Gateway → ESP32-CAM UART → YOLO HTTPS → Blynk V6`, all 3 boards on 2.4 GHz Wi-Fi):

| Metric | Measured Result |
| --- | --- |
| End-to-end success rate | **10 / 10 (100%)**, 0 errors / 0 brownouts |
| End-to-end latency (n = 10) | **Median 4.51 s** · Mean 8.24 s · Min 3.85 s · Max 26.41 s (with auto-retry) |
| Post-test board health | Gateway 12.1 ms · Sensor node 75.5 ms · Camera 50.9 ms (all online) |

## Setup

1. Follow the [wiring and calibration guide](RESTART.md). Use a separate supply for the servos, a voltage divider on each HC-SR04 ECHO, and an I²C level shifter for a 5 V LCD backpack.
2. In Arduino IDE, install the **esp32 by Espressif Systems** board package (3.x). In Library Manager, install **HX711 Arduino Library** by Bogdan Necula, **LiquidCrystal_I2C** by Martin Kubovčík and Frank de Brabander, **DHT sensor library** by Adafruit, **Adafruit Unified Sensor**, and **Blynk**.
3. Copy [OtaSecrets.example.h](arduino/OtaSecrets.example.h) into each sketch folder as `OtaSecrets.h` and fill in the Wi-Fi and OTA settings. Copy [EspNowPeer.example.h](arduino/EspNowPeer.example.h) into each main board's sketch folder as `EspNowPeer.h` and enter the other board's station MAC address. Both boards must use the same 2.4 GHz Wi-Fi channel.
4. Copy [YoloSecrets.example.h](arduino/BinGoGateway/YoloSecrets.example.h) to `YoloSecrets.h` and [BlynkSecrets.example.h](arduino/BinGoGateway/BlynkSecrets.example.h) to `BlynkSecrets.h` in `arduino/BinGoGateway/`. Fill in the YOLO HTTPS URL/API key and Blynk Template ID, Template Name, Auth Token, and server (`sgp1.blynk.cloud`).
   To send live data to the owner dashboard, also copy [CloudSecrets.example.h](arduino/BinGoGateway/CloudSecrets.example.h) to `CloudSecrets.h` and set the server URL and the same `DEVICE_KEY` as the server. Leave the URL empty to turn uploads off. The gateway posts telemetry every 30 s and one record per sorted item. Git ignores all local secret files.
5. Flash each board once over USB with an OTA-compatible partition scheme. Subsequent uploads can use `bingo-gateway`, `bingo-sensor-node`, or `bingo-camera` under **Tools → Port**. Upload the gateway and sensor node together when their ESP-NOW packet format changes.

## Blynk Dashboard Mapping

| Virtual Pin | Datastream | Direction | Description |
| --- | --- | --- | --- |
| `V0`–`V3` | Distance 1–4 (`cm`) | Gateway → Cloud | Bin ultrasonic clearance (1-minute AVG history enabled) |
| `V4` | Ambient Light (`lx`) | Gateway → Cloud | BH1750FVI illuminance (1-minute AVG history enabled) |
| `V5` | CapturePhoto | Cloud → Gateway | Remote button to trigger YOLO capture and sort |
| `V6` | Class | Gateway → Cloud | Top YOLO detected waste class (or exact error reason on failure) |
| `V8` | Temperature (`°C`) | Gateway → Cloud | DHT11 temperature (1-minute AVG history enabled) |
| `V9` | Humidity (`%`) | Gateway → Cloud | DHT11 relative humidity (1-minute AVG history enabled) |
| `V10` | Weight (`g`) | Gateway → Cloud | HX711 tray weight (1-minute AVG history enabled) |
| `V11` | Status | Gateway → Cloud | Sorter status (`Normal`, `Retrying`, `Item Stuck`, `Check Scale`, `Servo Error`) |
| Event `item_stuck` | Item Stuck | Gateway → Cloud | Push & email alert when an item remains on the tray after dump retries |

## Test the sorter

Start with the tray empty for automatic tare. Open Serial Monitor at **115200**.

| Board | Command | Result |
| --- | --- | --- |
| Gateway | `n` | Read weight and bin distances |
| Gateway | `e` | Read temperature, humidity, and light |
| Gateway | `c` | Check the camera UART link |
| Gateway | `y` | Capture, classify, and sort if the class maps to a bin |
| Gateway | `s` | Test the bin 1 servo cycle over ESP-NOW |
| Sensor node | `w` / `z` / `k` | Read weight, tare, or calibrate with a 1000 g reference |
| Sensor node | `1`–`4` / `x` | Test a bin cycle or stop the PWM |

For an automatic run, place one item on the tray and let it settle. The gateway logs `YOLO auto: stable item` when it requests the capture. Test a mapped class and confirm that the item lands in the intended bin and the tray returns home.

## Configuration

- [BinClasses.h](arduino/BinGoGateway/BinClasses.h) maps YOLO labels for the 2-compartment layout on the Home rotation axis: **Bin 1 (Recycle)** = `plastic`, `glass`, `metal`, `paper`; **Bin 3 (General, opposite tilt)** = `general`, `organic`.
- [ItemTrigger.h](arduino/BinGoSensorNode/ItemTrigger.h) controls minimum item weight, settling time, and re-arm conditions.
- [BinGoSensorNode.ino](arduino/BinGoSensorNode/BinGoSensorNode.ino) holds the servo angles, `maxDumpRetries`, and the number of fitted distance sensors.
- [BinGoCamera.ino](arduino/BinGoCamera/BinGoCamera.ino) holds `useFlash` (default `false` for shared 5 V power; set `true` only with a dedicated 5 V ≥ 1 A supply).
