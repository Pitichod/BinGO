#include <Arduino.h>
#include <WiFi.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <esp_now.h>
#include <esp_random.h>
#include "I2cBus.h"
#include "Yolo.h"
#include "BinClasses.h"
#include "GatewayDisplay.h"
#include "EnvironmentSensors.h"
#include "BlynkCloud.h"
#include "Cloud.h"

#if __has_include("OtaSecrets.h")
#include <ArduinoOTA.h>
#include "OtaSecrets.h"

constexpr char otaHostname[] = "bingo-gateway";
bool otaReady = false;
#endif

#if __has_include("EspNowPeer.h")
#include "EspNowPeer.h"
#else
constexpr uint8_t peerMac[6] = {};
#endif

constexpr uint8_t maxSortRetries = 3;
constexpr unsigned long sortAckTimeoutMs = 500;
constexpr unsigned long blynkTelemetryIntervalMs = 15000;

std::atomic<bool> espNowReady{false};
enum class DumpStatus : uint32_t { Normal, Retrying, ItemStuck, CheckScale, ServoError };
struct SensorReply {
  uint32_t token;
  uint16_t distanceMm[4];
  int32_t weightGrams;
  uint32_t readyItemId;
  DumpStatus dumpStatus;
};
static_assert(sizeof(SensorReply) == 24, "ESP-NOW reply size");

QueueHandle_t sensorReplies = nullptr;
QueueHandle_t sortCommands = nullptr;
QueueHandle_t yoloJobs = nullptr;

uint32_t pendingPing = 0;
unsigned long pingStarted = 0;
bool showPingResult = false;
bool wifiWasOnline = false;
bool nodeChecked = false;
bool nodeOnline = false;
unsigned long lastNodeProbe = 0;
std::atomic<bool> manualPingRequested{false};

std::atomic<uint16_t> sortReply{0};
uint8_t sortSequence = 0;
uint8_t awaitingSort = 0;
uint8_t pendingSortBin = 0;
uint8_t sortRetryCount = 0;
unsigned long sortSentAt = 0;

std::atomic<bool> yoloPending{false};
unsigned long yoloRequestedAt = 0;
std::atomic<bool> yoloBusy{false};
std::atomic<bool> otaInProgress{false};
uint32_t lastCapturedItem = 0;
DumpStatus nodeDumpStatus = DumpStatus::Normal;

void reportDumpStatus(DumpStatus status);

// ESP-NOW receive callback for sort ACKs and sensor telemetry replies from the sensor node.
void receivePing(const esp_now_recv_info_t *info, const uint8_t *data, int length) {
  if (memcmp(info->src_addr, peerMac, sizeof(peerMac)) != 0) return;
  if (length == 2) sortReply.store((uint16_t(data[0]) << 8) | data[1]);
  else if (length == static_cast<int>(sizeof(SensorReply)) && sensorReplies) {
    xQueueOverwrite(sensorReplies, data);
  }
}

// Initializes ESP-NOW once Wi-Fi connects and registers the sensor node peer.
void startEspNow() {
  static bool attempted = false;
  if (attempted || WiFi.status() != WL_CONNECTED) return;
  attempted = true;
  Serial.printf("ESP-NOW STA MAC %s, channel %d\n", WiFi.macAddress().c_str(), WiFi.channel());
  const uint8_t unsetMac[6] = {};
  if (memcmp(peerMac, unsetMac, sizeof(peerMac)) == 0) {
    Serial.println("Set the other board's MAC in EspNowPeer.h");
    return;
  }

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, peerMac, sizeof(peerMac));
  peer.ifidx = WIFI_IF_STA;
  peer.channel = 0;  // Follow the channel selected by the Wi-Fi network.
  esp_err_t result = esp_now_init();
  if (result == ESP_OK) result = esp_now_add_peer(&peer);
  if (result == ESP_OK) result = esp_now_register_recv_cb(receivePing);
  const bool ready = result == ESP_OK;
  espNowReady.store(ready);
  Serial.printf("ESP-NOW init: %s\n", esp_err_to_name(result));
  if (!ready) showLcd("ESP-NOW", "Startup error");
}

// Sends a ping token over ESP-NOW to poll distances, weight, ready item ID, and dump status.
void pingSensorNode(bool showResult) {
  if (!espNowReady.load() || WiFi.status() != WL_CONNECTED) {
    if (showResult) Serial.println("Sensor node ESP-NOW link is not ready");
    return;
  }
  if (pendingPing) {
    showPingResult |= showResult;
    return;
  }
  lastNodeProbe = millis();
  const uint32_t token = esp_random() | 1;
  const esp_err_t result =
      esp_now_send(peerMac, reinterpret_cast<const uint8_t *>(&token), sizeof(token));
  if (result != ESP_OK) {
    nodeChecked = true;
    nodeOnline = false;
    if (showResult) Serial.printf("ESP-NOW send: %s\n", esp_err_to_name(result));
    return;
  }
  pendingPing = token;
  pingStarted = millis();
  showPingResult = showResult;
}

// Updates the LCD home screen status text based on current system, network, and dump states.
void updateHomeStatus() {
  if (WiFi.status() != WL_CONNECTED) {
    nodeChecked = nodeOnline = false;
    pendingPing = 0;
    setLcdHomeStatus(wifiWasOnline ? "Wi-Fi lost" : "Joining Wi-Fi...");
    return;
  }
  wifiWasOnline = true;
  if (!espNowReady.load()) setLcdHomeStatus("Check node link");
  else if (!nodeChecked) setLcdHomeStatus("Looking for node");
  else if (!nodeOnline) setLcdHomeStatus("Node offline");
  else if (yoloBusy.load()) setLcdHomeStatus("Reading item...");
  else if (nodeDumpStatus == DumpStatus::Retrying) setLcdHomeStatus("Retrying dump...");
  else if (nodeDumpStatus == DumpStatus::ItemStuck) setLcdHomeStatus("Clear the tray");
  else if (nodeDumpStatus == DumpStatus::CheckScale) setLcdHomeStatus("Check the scale");
  else if (nodeDumpStatus == DumpStatus::ServoError) setLcdHomeStatus("Check the servo");
  else if (!tlsClockReady()) setLcdHomeStatus("Syncing time...");
  else setLcdHomeStatus("Ready to sort");
}

// Converts a DumpStatus enum value into a display/telemetry string.
const char *dumpStatusLabel(DumpStatus status) {
  switch (status) {
    case DumpStatus::Retrying: return "Retrying";
    case DumpStatus::ItemStuck: return "Item Stuck";
    case DumpStatus::CheckScale: return "Check Scale";
    case DumpStatus::ServoError: return "Servo Error";
    case DumpStatus::Normal: return "Normal";
  }
  return "Normal";
}

// Handles dump status changes by logging alerts, updating the LCD, and notifying Blynk.
void reportDumpStatus(DumpStatus status) {
  if (status == nodeDumpStatus) return;
  nodeDumpStatus = status;
  switch (status) {
    case DumpStatus::Retrying:
      Serial.println("Dump: retrying the same bin");
      break;
    case DumpStatus::ItemStuck:
      Serial.println("ALERT: item still on tray after dump retries");
      showLcd("Item stuck", "Clear the tray");
      queueBlynkEvent("item_stuck", "Item still on tray after retries");
      break;
    case DumpStatus::CheckScale:
      Serial.println("ALERT: could not verify weight after dump");
      showLcd("Dump unverified", "Check tray/scale");
      break;
    case DumpStatus::ServoError:
      Serial.println("ALERT: servo cycle could not complete");
      showLcd("Dump stopped", "Check the servo");
      break;
    case DumpStatus::Normal:
      break;
  }
  const uint16_t emptyDist[4] = {0, 0, 0, 0};
  queueBlynkTelemetry(emptyDist, NAN, NAN, NAN, INT32_MIN, dumpStatusLabel(status));
}

// Enqueues a bin number (1-4) for espNowTask to send to the sensor node.
void queueSortCommand(uint8_t bin) {
  if (!sortCommands || bin < 1 || bin > 4) return;
  if (xQueueSend(sortCommands, &bin, 0) != pdTRUE) {
    Serial.println("Sort queue full; command skipped");
  }
}

// Transmits a 2-byte [seq, bin] sort packet over ESP-NOW and records the send time.
void transmitSortPacket(uint8_t seq, uint8_t bin) {
  const uint8_t request[] = {seq, bin};
  sortReply.store(0);
  const esp_err_t result = esp_now_send(peerMac, request, sizeof(request));
  if (result != ESP_OK) {
    Serial.printf("Sort send failed: %s\n", esp_err_to_name(result));
  }
  sortSentAt = millis();
}

// Assigns a sequence number, sends a sort command immediately, and tracks it for cloud logging.
void sendSortNow(uint8_t bin) {
  if (!espNowReady.load() || WiFi.status() != WL_CONNECTED) {
    Serial.println("Sort skipped: Sensor node ESP-NOW link is not ready");
    cloudFinishItem(0, "not_sent");
    return;
  }
  if (awaitingSort) {
    Serial.println("Sort: waiting for previous command reply");
    return;
  }
  if (++sortSequence == 0) ++sortSequence;
  awaitingSort = sortSequence;
  pendingSortBin = bin;
  sortRetryCount = 0;
  transmitSortPacket(awaitingSort, pendingSortBin);
  cloudClaimItem(awaitingSort, bin);
  Serial.printf("Sort: Bin %u command queued (seq %u), waiting for Sensor node\n",
                static_cast<unsigned>(bin), static_cast<unsigned>(awaitingSort));
}

// Triggers a YOLO capture-and-classify job if no YOLO request is currently running.
bool queueYoloJob() {
  if (!yoloJobs || yoloBusy.load()) return false;
  const uint8_t trigger = 1;
  return xQueueSend(yoloJobs, &trigger, 0) == pdTRUE;
}

// Maps a YOLO class label to a target bin, updates LCD/cloud/Blynk, and queues the sort command.
void sortYoloResult(const String &label) {
  if (label.isEmpty()) {
    char errCopy[32];
    bool camFault = false;
    copyYoloError(errCopy, sizeof(errCopy), camFault);
    const char *reason = errCopy[0] ? errCopy : "No object";
    showLcd("YOLO", reason);
    queueBlynkClassification(reason);
    Serial.printf("Sort skipped: %s\n", reason);
    cloudQueueItem("", 0, 0, "no_class");
    return;
  }
  showLcd("Detected", label.c_str());
  queueBlynkClassification(label.c_str());
  const uint8_t bin = binForClass(label.c_str());
  if (!bin) {
    Serial.printf("Sort skipped: no unique bin for %s\n", label.c_str());
    cloudQueueItem(label.c_str(), yoloLastScore, 0, "unmapped");
    return;
  }
  Serial.printf("Sort %s -> Bin %u\n", label.c_str(), static_cast<unsigned>(bin));
  cloudHoldItem(label.c_str(), yoloLastScore, bin);
  queueSortCommand(bin);
}

// FreeRTOS task that captures a camera photo over UART, runs YOLO HTTPS inference, and triggers sorting.
void yoloTask(void *) {
  uint8_t trigger = 0;
  for (;;) {
    if (xQueueReceive(yoloJobs, &trigger, portMAX_DELAY) != pdTRUE) continue;
    yoloBusy.store(true);
    setLcdHomeStatus("Reading item...");
    showLcd("YOLO", "Classifying...");
    String label;
    if (!cloudTlsMutex || xSemaphoreTake(cloudTlsMutex, portMAX_DELAY) == pdTRUE) {
      pauseBlynkForTls();
      lockCameraUart();
      label = runYolo(Serial1);
      unlockCameraUart();
      if (cloudTlsMutex) xSemaphoreGive(cloudTlsMutex);
    }
    yoloBusy.store(false);
    sortYoloResult(label);
  }
}

// FreeRTOS task handling ESP-NOW polling, auto-YOLO on settled items, sort retries/ACKs, and Blynk telemetry.
void espNowTask(void *) {
  unsigned long lastBlynkTelemetry = 0;
  uint16_t lastDistanceMm[4] = {0, 0, 0, 0};
  int32_t lastWeightGrams = INT32_MIN;
  for (;;) {
    if (blynkCaptureRequested.exchange(false)) {
      if (WiFi.status() == WL_CONNECTED && tlsClockReady() && !awaitingSort && !yoloBusy.load()) {
        if (queueYoloJob()) Serial.println("YOLO: triggered from Blynk dashboard (V5)");
      }
    }

    if (manualPingRequested.exchange(false)) {
      pingSensorNode(true);
    }

    if (!awaitingSort) {
      uint8_t bin = 0;
      if (sortCommands && xQueueReceive(sortCommands, &bin, 0) == pdTRUE) {
        sendSortNow(bin);
      }
    }

    if (awaitingSort) {
      const uint16_t reply = sortReply.exchange(0);
      if ((reply >> 8) == awaitingSort) {
        switch (reply & 0xff) {
          case 1: Serial.println("Sort: Sensor node started servo cycle"); break;
          case 2: Serial.println("Sort rejected: servo busy"); break;
          case 3: Serial.println("Sort rejected: bin is reserved"); break;
          case 4: Serial.println("Sort rejected: servo PWM failed"); break;
          default: Serial.println("Sort: unexpected reply"); break;
        }
        cloudFinishItem(awaitingSort, (reply & 0xff) == 1 ? "sorted" : "rejected");
        awaitingSort = 0;
      } else if (millis() - sortSentAt >= sortAckTimeoutMs) {
        if (sortRetryCount < maxSortRetries && espNowReady.load() &&
            WiFi.status() == WL_CONNECTED) {
          ++sortRetryCount;
          Serial.printf("Sort retry %u/%u for Bin %u (seq %u)\n",
                        static_cast<unsigned>(sortRetryCount),
                        static_cast<unsigned>(maxSortRetries),
                        static_cast<unsigned>(pendingSortBin),
                        static_cast<unsigned>(awaitingSort));
          transmitSortPacket(awaitingSort, pendingSortBin);
        } else {
          Serial.println("Sort: no command reply from Sensor node after retries; check firmware and node log");
          cloudFinishItem(awaitingSort, "not_sent");
          awaitingSort = 0;
        }
      }
    }

    SensorReply reply;
    if (pendingPing && sensorReplies &&
        xQueueReceive(sensorReplies, &reply, 0) == pdTRUE &&
        reply.token == pendingPing) {
      nodeChecked = nodeOnline = true;
      cloudNoteReply(reply.distanceMm, reply.weightGrams, static_cast<uint8_t>(reply.dumpStatus));
      if (showPingResult) {
        Serial.println("Sensor node OK (ESP-NOW)");
        showMeasurements(reply.weightGrams, reply.distanceMm);
        if (reply.weightGrams == INT32_MIN) Serial.println("Weight: unavailable");
        else Serial.printf("Weight: %ld g\n", static_cast<long>(reply.weightGrams));
        for (unsigned i = 0; i < 4; ++i) {
          const uint16_t mm = reply.distanceMm[i];
          if (mm == UINT16_MAX) continue;
          if (mm == 0) {
            Serial.printf("Bin %u: invalid echo\n", i + 1);
          } else {
            Serial.printf("Bin %u: %.1f cm\n", i + 1, mm / 10.0);
          }
        }
      }
      reportDumpStatus(reply.dumpStatus);
      for (size_t i = 0; i < 4; ++i) lastDistanceMm[i] = reply.distanceMm[i];
      lastWeightGrams = reply.weightGrams;
      pendingPing = 0;
      if (reply.readyItemId && reply.readyItemId != lastCapturedItem &&
          millis() - pingStarted < 1000 && tlsClockReady() &&
          WiFi.status() == WL_CONNECTED && !awaitingSort && !yoloBusy.load()) {
        if (queueYoloJob()) {
          lastCapturedItem = reply.readyItemId;
          yoloPending.store(false);
          Serial.printf("YOLO auto: stable item (%ld g)\n", static_cast<long>(reply.weightGrams));
        }
      }
    } else if (pendingPing && millis() - pingStarted >= 1000) {
      nodeChecked = true;
      nodeOnline = false;
      cloudNoteNodeOffline();
      if (showPingResult) {
        showLcd("Sensor node", "No reply");
        Serial.println("Sensor node ESP-NOW TIMEOUT");
      }
      pendingPing = 0;
    }

    updateHomeStatus();

    const unsigned long now = millis();
    if (now - lastBlynkTelemetry >= blynkTelemetryIntervalMs ||
        (lastBlynkTelemetry == 0 && now >= 5000)) {
      lastBlynkTelemetry = now;
      queueBlynkTelemetry(lastDistanceMm, lightLux.load(), temperatureC.load(),
                          humidityPercent.load(), lastWeightGrams,
                          dumpStatusLabel(nodeDumpStatus));
    }

    if (!pendingPing && !awaitingSort && !yoloBusy.load() && !otaInProgress.load() &&
        now - lastNodeProbe >= 1000) {
      pingSensorNode(false);
    }

    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// Reads cached DHT11 and BH1750 values and outputs them to Serial and the LCD.
void showEnvironmentSensors() {
  const float temp = temperatureC.load();
  const float hum = humidityPercent.load();
  const float lux = lightLux.load();
  char top[17];
  char bottom[17];
  if (isfinite(temp) && isfinite(hum)) {
    snprintf(top, sizeof(top), "T:%.0fC H:%.0f%%", temp, hum);
    Serial.printf("DHT11: %.1f C, %.1f %% RH\n", temp, hum);
  } else {
    snprintf(top, sizeof(top), "DHT11: --");
    Serial.println("DHT11: unavailable");
  }
  if (isfinite(lux)) {
    snprintf(bottom, sizeof(bottom), "Light: %.0f lx", lux);
    Serial.printf("BH1750: %.1f lx\n", lux);
  } else {
    snprintf(bottom, sizeof(bottom), "Light: --");
    Serial.println("BH1750: unavailable");
  }
  showLcd(top, bottom);
}

// Pings a UART link with '?' and waits for the expected reply byte to verify connectivity.
void checkLink(HardwareSerial &link, char expected, const char *name) {
  if (yoloBusy.load()) {
    Serial.println("Camera busy with YOLO capture");
    return;
  }
  while (link.read() >= 0) {
    // Discard bytes left over from a previous attempt.
  }
  link.write('?');

  const unsigned long started = millis();
  while (millis() - started < 1000) {
    if (link.read() == expected) {
      Serial.print(name);
      Serial.println(" OK");
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(1));
  }

  Serial.print(name);
  Serial.println(" TIMEOUT");
}

// Initializes Serial, I2C, FreeRTOS queues/tasks, sensors, LCD, cloud clients, camera UART, and Wi-Fi.
void setup() {
  Serial.begin(115200);
  if (!initI2cMutex()) Serial.println("I2C mutex allocation failed");
  const bool i2cReady = Wire.begin(21, 22, 100000);
  if (!i2cReady) Serial.println("I2C startup failed");

  sensorReplies = xQueueCreate(1, sizeof(SensorReply));
  sortCommands = xQueueCreate(4, sizeof(uint8_t));
  yoloJobs = xQueueCreate(1, sizeof(uint8_t));

  beginEnvironmentSensors(i2cReady);
  if (i2cReady) beginLcd();
  beginBlynkCloud();
  beginCloudUploads();

  Serial1.setRxBufferSize(4096);
  Serial1.begin(115200, SERIAL_8N1, 27, 26);
  Serial1.setTimeout(6000);

  if (xTaskCreatePinnedToCore(espNowTask, "espnow", 4096, nullptr, 3, nullptr, 1) != pdPASS) {
    Serial.println("ESP-NOW task could not start");
  }
  if (xTaskCreatePinnedToCore(yoloTask, "yolo", 8192, nullptr, 2, nullptr, 1) != pdPASS) {
    Serial.println("YOLO task could not start");
  }

  Serial.println("n: Read bin distances, c: Camera UART, y: Capture and run YOLO");
  Serial.println("s: Test Bin 1 servo cycle over ESP-NOW");
  Serial.println("e: Temperature, humidity and light");
#if __has_include("OtaSecrets.h")
  if (wifiSsid[0] && otaPassword[0]) {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifiSsid, wifiPassword);
    Serial.println("Connecting to Wi-Fi for OTA");
  } else {
    Serial.println("Set Wi-Fi SSID and OTA password in OtaSecrets.h");
  }
#else
  Serial.println("Wi-Fi disabled: OtaSecrets.h missing");
#endif
}

// Runs NTP clock sync, ArduinoOTA handling, ESP-NOW startup, deferred YOLO starts, and Serial commands.
void loop() {
  startTlsClockSync();
#if __has_include("OtaSecrets.h")
  if (wifiSsid[0] && otaPassword[0] && WiFi.status() == WL_CONNECTED) {
    if (!otaReady) {
      ArduinoOTA.setHostname(otaHostname);
      ArduinoOTA.setPassword(otaPassword);
      ArduinoOTA.onStart([]() {
        otaInProgress.store(true);
        if (cloudTlsMutex && xSemaphoreTake(cloudTlsMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
          pauseBlynkForTls();
          xSemaphoreGive(cloudTlsMutex);
        }
      });
      ArduinoOTA.onError([](ota_error_t) { otaInProgress.store(false); });
      ArduinoOTA.onEnd([]() { otaInProgress.store(false); });
      ArduinoOTA.begin();
      otaReady = true;
      Serial.printf("OTA READY %s at ", otaHostname);
      Serial.println(WiFi.localIP());
    }
    ArduinoOTA.handle();
  }
#endif
  startEspNow();

  if (yoloPending.load()) {
    if (WiFi.status() != WL_CONNECTED || millis() - yoloRequestedAt >= 12000) {
      yoloPending.store(false);
      Serial.println("YOLO canceled: clock sync timed out or Wi-Fi disconnected");
    } else if (tlsClockReady() && !yoloBusy.load()) {
      yoloPending.store(false);
      queueYoloJob();
    }
  }

  switch (Serial.read()) {
    case 'e':
      showEnvironmentSensors();
      break;
    case 's':
      queueSortCommand(1);
      break;
    case 'y':
      if (yoloPending.load() || yoloBusy.load()) break;
      if (WiFi.status() != WL_CONNECTED) {
        Serial.println("YOLO: Wi-Fi is disconnected");
      } else if (tlsClockReady()) {
        queueYoloJob();
      } else {
        yoloPending.store(true);
        yoloRequestedAt = millis();
        showLcd("YOLO", "Syncing clock...");
        Serial.println("YOLO queued: starting automatically when the clock is ready");
      }
      break;
    case 'n':
      manualPingRequested.store(true);
      break;
    case 'c':
      checkLink(Serial1, 'C', "Camera");
      break;
  }

  vTaskDelay(pdMS_TO_TICKS(10));
}
