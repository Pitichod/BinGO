#pragma once

// Uploads telemetry and sorted items to the SmartBin server (owner dashboard + LINE alerts).
// Runs in its own low-priority task. HTTPS requests share cloudTlsMutex with YOLO and Blynk,
// and the task yields to YOLO so item sorting is never delayed by an upload.
// Configure in CloudSecrets.h; uploads stay off while cloudBaseUrl is empty.

#include <Arduino.h>
#include <WiFi.h>
#include <atomic>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include "BlynkCloud.h"
#include "EnvironmentSensors.h"
#include "Yolo.h"

#if __has_include("CloudSecrets.h")
#include "CloudSecrets.h"
#else
#include "CloudSecrets.example.h"
#endif

// Defined in BinGoGateway.ino.
extern std::atomic<bool> yoloBusy;
extern std::atomic<bool> otaInProgress;
extern QueueHandle_t yoloJobs;

constexpr unsigned long cloudTelemetryIntervalMs = 30000;
constexpr int cloudTimeoutMs = 4000;
constexpr uint8_t cloudItemQueueSize = 8;
constexpr size_t cloudTlsMinFreeBlock = 50000;  // Pause Blynk below this to fit a second TLS session.

struct CloudItem {
  char label[24];
  float confidence;
  uint8_t sortBin;
  int32_t weightGrams;
  const char *result;  // sorted, unmapped, rejected, not_sent, no_class
  unsigned long at;
};

// Latest Sensor node reply, written by espNowTask and read by the upload task.
struct CloudSnapshot {
  uint16_t distanceMm[4] = {UINT16_MAX, UINT16_MAX, UINT16_MAX, UINT16_MAX};
  int32_t weightGrams = INT32_MIN;
  uint8_t dumpStatus = 0;
  bool nodeOnline = false;
  unsigned long replyAt = 0;
};

// Item waiting for the Sensor node to accept or reject its sort command.
struct CloudHeldItem {
  CloudItem item = {};
  uint8_t seq = 0;  // Sort sequence once the command was sent; 0 = not sent yet.
  bool active = false;
};

inline portMUX_TYPE cloudMux = portMUX_INITIALIZER_UNLOCKED;
inline CloudSnapshot cloudSnapshot;
inline CloudHeldItem cloudHeld;
inline QueueHandle_t cloudItems = nullptr;
inline SemaphoreHandle_t cameraUartMutex = nullptr;
inline bool cloudCameraOk = true;

inline bool cloudConfigured() {
  return cloudBaseUrl[0] && cloudDeviceKey[0];
}

// Keeps YOLO labels JSON-safe.
inline void copyCloudLabel(char *out, size_t size, const char *label) {
  size_t n = 0;
  for (const char *p = label ? label : ""; *p && n + 1 < size; ++p) {
    if (isalnum(static_cast<unsigned char>(*p)) || *p == '_' || *p == '-') out[n++] = tolower(*p);
  }
  out[n] = '\0';
}

inline void sendCloudItem(const CloudItem &item) {
  if (!cloudItems) return;
  if (xQueueSend(cloudItems, &item, 0) != pdTRUE) {  // Drop the oldest while the server is unreachable.
    CloudItem dropped;
    xQueueReceive(cloudItems, &dropped, 0);
    xQueueSend(cloudItems, &item, 0);
  }
}

inline int32_t cloudFreshWeight() {
  portENTER_CRITICAL(&cloudMux);
  const bool fresh = cloudSnapshot.replyAt && millis() - cloudSnapshot.replyAt < 3000;
  const int32_t weight = fresh ? cloudSnapshot.weightGrams : INT32_MIN;
  portEXIT_CRITICAL(&cloudMux);
  return weight;
}

inline CloudItem makeCloudItem(const char *label, float confidence, uint8_t sortBin, const char *result) {
  CloudItem item = {};
  copyCloudLabel(item.label, sizeof(item.label), label);
  item.confidence = confidence;
  item.sortBin = sortBin;
  item.weightGrams = cloudFreshWeight();
  item.result = result;
  item.at = millis();
  return item;
}

// ---- Hooks called from BinGoGateway.ino ----

// YOLO finished without a sort command (no class, or a class with no bin).
inline void cloudQueueItem(const char *label, float confidence, uint8_t sortBin, const char *result) {
  if (!cloudConfigured()) return;
  sendCloudItem(makeCloudItem(label, confidence, sortBin, result));
}

// YOLO picked a bin; the result is reported once the Sensor node answers the sort command.
inline void cloudHoldItem(const char *label, float confidence, uint8_t sortBin) {
  if (!cloudConfigured()) return;
  CloudItem previous = {};
  bool flushPrevious = false;
  const CloudItem item = makeCloudItem(label, confidence, sortBin, "sorted");
  portENTER_CRITICAL(&cloudMux);
  if (cloudHeld.active) {
    previous = cloudHeld.item;
    previous.result = "not_sent";
    flushPrevious = true;
  }
  cloudHeld.item = item;
  cloudHeld.seq = 0;
  cloudHeld.active = true;
  portEXIT_CRITICAL(&cloudMux);
  if (flushPrevious) sendCloudItem(previous);
}

// The sort command for `bin` went out with sequence `seq`.
inline void cloudClaimItem(uint8_t seq, uint8_t bin) {
  portENTER_CRITICAL(&cloudMux);
  if (cloudHeld.active && !cloudHeld.seq && cloudHeld.item.sortBin == bin) cloudHeld.seq = seq;
  portEXIT_CRITICAL(&cloudMux);
}

// The Sensor node answered (or never answered) sort command `seq`. seq 0 = the command was never sent.
inline void cloudFinishItem(uint8_t seq, const char *result) {
  CloudItem item = {};
  bool done = false;
  portENTER_CRITICAL(&cloudMux);
  if (cloudHeld.active && cloudHeld.seq == seq) {
    item = cloudHeld.item;
    item.result = result;
    cloudHeld.active = false;
    done = true;
  }
  portEXIT_CRITICAL(&cloudMux);
  if (done) sendCloudItem(item);
}

// Sensor node reply. dumpStatus follows DumpStatus: Normal, Retrying, ItemStuck, CheckScale, ServoError.
inline void cloudNoteReply(const uint16_t distanceMm[4], int32_t weightGrams, uint8_t dumpStatus) {
  portENTER_CRITICAL(&cloudMux);
  for (unsigned i = 0; i < 4; ++i) cloudSnapshot.distanceMm[i] = distanceMm[i];
  cloudSnapshot.weightGrams = weightGrams;
  cloudSnapshot.dumpStatus = dumpStatus;
  cloudSnapshot.nodeOnline = true;
  cloudSnapshot.replyAt = millis();
  portEXIT_CRITICAL(&cloudMux);
}

inline void cloudNoteNodeOffline() {
  portENTER_CRITICAL(&cloudMux);
  cloudSnapshot.nodeOnline = false;
  portEXIT_CRITICAL(&cloudMux);
}

// yoloTask holds this while it talks to the camera, so the upload task's probe never interleaves.
inline void lockCameraUart() {
  if (cameraUartMutex) xSemaphoreTake(cameraUartMutex, portMAX_DELAY);
}
inline void unlockCameraUart() {
  if (cameraUartMutex) xSemaphoreGive(cameraUartMutex);
}

// ---- Upload task ----

inline bool cloudYoloWaiting() {
  return yoloBusy.load() || (yoloJobs && uxQueueMessagesWaiting(yoloJobs));
}

// Returns the HTTP status, or -1 when the request did not complete. Caller holds cloudTlsMutex.
inline int cloudPost(const char *path, const char *body) {
  if (WiFi.status() != WL_CONNECTED) return -1;
  char url[160];
  snprintf(url, sizeof(url), "%s%s", cloudBaseUrl, path);
  esp_http_client_config_t config = {};
  config.url = url;
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = cloudTimeoutMs;
  config.disable_auto_redirect = true;
  if (strncmp(url, "https://", 8) == 0) config.crt_bundle_attach = esp_crt_bundle_attach;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) return -1;
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_header(client, "Connection", "close");
  esp_http_client_set_header(client, "x-device-key", cloudDeviceKey);
  esp_http_client_set_post_field(client, body, strlen(body));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = result == ESP_OK ? esp_http_client_get_status_code(client) : -1;
  esp_http_client_cleanup(client);
  if (status != 200) Serial.printf("Cloud %s: %d (%s)\n", path, status, esp_err_to_name(result));
  return status;
}

// One HTTPS request per mutex hold so YOLO waits at most one request.
inline int cloudPostExclusive(const char *path, const char *body) {
  if (!cloudTlsMutex || xSemaphoreTake(cloudTlsMutex, pdMS_TO_TICKS(100)) != pdTRUE) return -1;
  if (blynkConfigured() && ESP.getMaxAllocHeap() < cloudTlsMinFreeBlock) pauseBlynkForTls();
  const int status = cloudPost(path, body);
  xSemaphoreGive(cloudTlsMutex);
  if (blynkTaskHandle) xTaskNotifyGive(blynkTaskHandle);
  return status;
}

// Asks the ESP32-CAM for its link byte. Skipped (keeps the last answer) while YOLO uses the camera.
inline bool cloudProbeCamera() {
  if (!cameraUartMutex || xSemaphoreTake(cameraUartMutex, 0) != pdTRUE) return cloudCameraOk;
  while (Serial1.read() >= 0) {
  }
  Serial1.write('?');
  bool ok = false;
  const unsigned long started = millis();
  while (millis() - started < 300) {
    if (Serial1.read() == 'C') {
      ok = true;
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(1));
  }
  xSemaphoreGive(cameraUartMutex);
  cloudCameraOk = ok;
  return ok;
}

inline void appendJsonNumber(char *buf, size_t size, float value, int decimals) {
  const size_t used = strlen(buf);
  if (isfinite(value)) snprintf(buf + used, size - used, "%.*f", decimals, value);
  else snprintf(buf + used, size - used, "null");
}

inline void buildTelemetry(char *buf, size_t size) {
  static const char *const dumpNames[] = {"normal", "retrying", "item_stuck", "check_scale", "servo_error"};
  portENTER_CRITICAL(&cloudMux);
  const CloudSnapshot s = cloudSnapshot;
  portEXIT_CRITICAL(&cloudMux);
  const bool fresh = s.nodeOnline && s.replyAt && millis() - s.replyAt < 5000;
  char yoloError[32];
  bool camFault = false;
  copyYoloError(yoloError, sizeof(yoloError), camFault);
  const bool cameraOk = cloudProbeCamera() && !camFault;

  snprintf(buf, size, "{\"bin_id\":\"%s\",\"distance_mm\":[", cloudBinId);
  for (unsigned i = 0; i < 4; ++i) {
    const size_t used = strlen(buf);
    const uint16_t mm = s.distanceMm[i];
    if (!fresh || mm == UINT16_MAX) snprintf(buf + used, size - used, "%snull", i ? "," : "");
    else snprintf(buf + used, size - used, "%s%u", i ? "," : "", static_cast<unsigned>(mm));
  }
  size_t used = strlen(buf);
  if (fresh && s.weightGrams != INT32_MIN) snprintf(buf + used, size - used, "],\"tray_g\":%ld", static_cast<long>(s.weightGrams));
  else snprintf(buf + used, size - used, "],\"tray_g\":null");
  used = strlen(buf);
  snprintf(buf + used, size - used, ",\"dump_status\":\"%s\",\"node_online\":%s,\"camera_ok\":%s",
           dumpNames[s.dumpStatus < 5 ? s.dumpStatus : 0], s.nodeOnline ? "true" : "false", cameraOk ? "true" : "false");
  used = strlen(buf);
  if (!cameraOk) {
    snprintf(buf + used, size - used, ",\"camera_error\":\"%s\"",
             camFault && yoloError[0] ? yoloError : "no reply over UART");
  } else if (yoloError[0]) {
    snprintf(buf + used, size - used, ",\"yolo_error\":\"%s\"", yoloError);
  }
  used = strlen(buf);
  snprintf(buf + used, size - used, ",\"env\":{\"temp_c\":");
  appendJsonNumber(buf, size, temperatureC.load(), 1);
  used = strlen(buf);
  snprintf(buf + used, size - used, ",\"humidity\":");
  appendJsonNumber(buf, size, humidityPercent.load(), 0);
  used = strlen(buf);
  snprintf(buf + used, size - used, ",\"lux\":");
  appendJsonNumber(buf, size, lightLux.load(), 0);
  used = strlen(buf);
  snprintf(buf + used, size - used, "},\"rssi\":%d,\"uptime_s\":%lu}", WiFi.RSSI(), millis() / 1000);
}

inline void cloudTask(void *) {
  unsigned long lastTelemetryAt = 0;
  bool telemetrySent = false;
  CloudItem item;
  bool haveItem = false;
  static char body[512];
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(500));
    if (WiFi.status() != WL_CONNECTED || !tlsClockReady() ||
        cloudYoloWaiting() || otaInProgress.load()) continue;

    if (!haveItem) haveItem = xQueueReceive(cloudItems, &item, 0) == pdTRUE;
    if (haveItem) {
      snprintf(body, sizeof(body),
               "{\"bin_id\":\"%s\",\"class\":\"%s\",\"confidence\":%.3f,\"sort_bin\":%u,"
               "\"weight_g\":%ld,\"result\":\"%s\",\"age_ms\":%lu}",
               cloudBinId, item.label, item.confidence, static_cast<unsigned>(item.sortBin),
               static_cast<long>(item.weightGrams), item.result, millis() - item.at);
      const int status = cloudPostExclusive("/api/items", body);
      if (status >= 0 && status < 500) haveItem = false;  // 4xx will never succeed; drop it.
      else vTaskDelay(pdMS_TO_TICKS(5000));               // Server unreachable; retry later.
      continue;
    }

    if (telemetrySent && millis() - lastTelemetryAt < cloudTelemetryIntervalMs) continue;
    buildTelemetry(body, sizeof(body));
    cloudPostExclusive("/api/telemetry", body);  // On failure, try again next interval.
    lastTelemetryAt = millis();
    telemetrySent = true;
  }
}

inline void beginCloudUploads() {
  cameraUartMutex = xSemaphoreCreateMutex();
  if (!cloudConfigured()) {
    Serial.println("Cloud uploads disabled: set cloudBaseUrl and cloudDeviceKey in CloudSecrets.h");
    return;
  }
  cloudItems = xQueueCreate(cloudItemQueueSize, sizeof(CloudItem));
  if (!cloudItems || xTaskCreatePinnedToCore(cloudTask, "cloud", 6144, nullptr, 1, nullptr, 1) != pdPASS) {
    Serial.println("Cloud uploads: task could not start");
    return;
  }
  Serial.printf("Cloud uploads to %s every %lu s\n", cloudBaseUrl, cloudTelemetryIntervalMs / 1000);
}
