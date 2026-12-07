#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#if __has_include("BlynkSecrets.h")
#include "BlynkSecrets.h"
#else
#include "BlynkSecrets.example.h"
#endif

#if defined(BLYNK_TEMPLATE_ID) && defined(BLYNK_TEMPLATE_NAME)
#define BINGO_USE_BLYNK_SSL
#include <BlynkSimpleEsp32_SSL.h>
#endif

// Shared mutex so YOLO HTTPS and Blynk TLS do not run concurrent mbedTLS sessions.
extern std::atomic<bool> yoloBusy;
extern std::atomic<bool> otaInProgress;
inline SemaphoreHandle_t cloudTlsMutex = nullptr;
inline bool blynkNeedReconnect = false;
inline std::atomic<bool> blynkCaptureRequested{false};

#ifdef BINGO_USE_BLYNK_SSL
BLYNK_CONNECTED() {
  Blynk.syncVirtual(V5);
}

BLYNK_WRITE(V5) {
  if (param.asInt() != 0) {
    blynkCaptureRequested.store(true);
    Blynk.virtualWrite(V5, 0);
  }
}
#endif

inline bool initCloudTlsMutex() {
  if (!cloudTlsMutex) cloudTlsMutex = xSemaphoreCreateMutex();
  return cloudTlsMutex != nullptr;
}

inline bool blynkConfigured() {
#ifdef BINGO_USE_BLYNK_SSL
  return BLYNK_AUTH_TOKEN[0] != '\0' && BLYNK_SERVER[0] != '\0';
#else
  return false;
#endif
}

enum class CloudRecordKind : uint8_t { Telemetry, Classification, Event };

struct CloudRecord {
  CloudRecordKind kind = CloudRecordKind::Telemetry;
  uint16_t distanceMm[4] = {0, 0, 0, 0};
  float lightLux = NAN;
  float temperatureC = NAN;
  float humidityPercent = NAN;
  int32_t weightGrams = INT32_MIN;
  char text[32] = {};
  char detail[48] = {};
};

constexpr size_t kCloudBufferCapacity = 16;
inline CloudRecord cloudRing[kCloudBufferCapacity];
inline size_t cloudRingHead = 0;
inline size_t cloudRingCount = 0;
inline SemaphoreHandle_t cloudRingMutex = nullptr;
inline TaskHandle_t blynkTaskHandle = nullptr;

inline void enqueueCloudRecord(const CloudRecord &record) {
  if (!blynkConfigured() || !cloudRingMutex) return;
  if (xSemaphoreTake(cloudRingMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    if (cloudRingCount == kCloudBufferCapacity) {
      cloudRingHead = (cloudRingHead + 1) % kCloudBufferCapacity;
      --cloudRingCount;
    }
    const size_t tail = (cloudRingHead + cloudRingCount) % kCloudBufferCapacity;
    cloudRing[tail] = record;
    ++cloudRingCount;
    const size_t queued = cloudRingCount;
    xSemaphoreGive(cloudRingMutex);
#ifdef BINGO_USE_BLYNK_SSL
    if (WiFi.status() != WL_CONNECTED || !Blynk.connected()) {
      Serial.printf("BLYNK BUFFERED (offline, queued=%u/%u)\n",
                    static_cast<unsigned>(queued),
                    static_cast<unsigned>(kCloudBufferCapacity));
    }
#endif
    if (blynkTaskHandle) xTaskNotifyGive(blynkTaskHandle);
  }
}

inline void queueBlynkTelemetry(const uint16_t distanceMm[4], float lux, float tempC,
                                float humPercent, int32_t weightGrams, const char *statusText) {
  CloudRecord rec;
  rec.kind = CloudRecordKind::Telemetry;
  for (size_t i = 0; i < 4; ++i) rec.distanceMm[i] = distanceMm[i];
  rec.lightLux = lux;
  rec.temperatureC = tempC;
  rec.humidityPercent = humPercent;
  rec.weightGrams = weightGrams;
  if (statusText && statusText[0]) {
    snprintf(rec.text, sizeof(rec.text), "%.31s", statusText);
  }
  enqueueCloudRecord(rec);
}

inline void queueBlynkClassification(const char *label) {
  if (!label || !label[0]) return;
  CloudRecord rec;
  rec.kind = CloudRecordKind::Classification;
  snprintf(rec.text, sizeof(rec.text), "%.31s", label);
  enqueueCloudRecord(rec);
}

inline void queueBlynkEvent(const char *code, const char *description) {
  if (!code || !code[0]) return;
  CloudRecord rec;
  rec.kind = CloudRecordKind::Event;
  snprintf(rec.text, sizeof(rec.text), "%.31s", code);
  if (description) snprintf(rec.detail, sizeof(rec.detail), "%.47s", description);
  enqueueCloudRecord(rec);
}

inline void pauseBlynkForTls() {
#ifdef BINGO_USE_BLYNK_SSL
  if (blynkConfigured()) {
    // Always disconnect even if state == CONNECTING so _blynkWifiClient releases its TLS heap.
    Blynk.disconnect();
    blynkNeedReconnect = true;
  }
#endif
}

#ifdef BINGO_USE_BLYNK_SSL
inline bool flushOneCloudRecord(const CloudRecord &rec) {
  if (!Blynk.connected()) return false;
  if (rec.kind == CloudRecordKind::Telemetry) {
    constexpr int vPins[4] = {V0, V1, V2, V3};
    for (size_t i = 0; i < 4; ++i) {
      const uint16_t mm = rec.distanceMm[i];
      if (mm >= 20 && mm <= 4000) {
        Blynk.virtualWrite(vPins[i], mm / 10.0f);
      }
    }
    if (isfinite(rec.lightLux)) {
      Blynk.virtualWrite(V4, rec.lightLux);
    }
    if (isfinite(rec.temperatureC)) {
      Blynk.virtualWrite(V8, rec.temperatureC);
    }
    if (isfinite(rec.humidityPercent)) {
      Blynk.virtualWrite(V9, rec.humidityPercent);
    }
    if (rec.weightGrams != INT32_MIN) {
      const int32_t clamped = rec.weightGrams < 0 ? 0 : (rec.weightGrams > 5000 ? 5000 : rec.weightGrams);
      Blynk.virtualWrite(V10, static_cast<double>(clamped));
    }
    if (rec.text[0]) {
      Blynk.virtualWrite(V11, rec.text);
    }
    return Blynk.connected();
  }
  if (rec.kind == CloudRecordKind::Classification) {
    Blynk.virtualWrite(V6, rec.text);
    return Blynk.connected();
  }
  Blynk.logEvent(rec.text, rec.detail);
  return Blynk.connected();
}

inline void blynkTask(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
    if (WiFi.status() != WL_CONNECTED || time(nullptr) < 1704067200 ||
        yoloBusy.load() || otaInProgress.load()) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    if (xSemaphoreTake(cloudTlsMutex, pdMS_TO_TICKS(20)) != pdTRUE) {
      continue;
    }

    bool connectFailed = false;
    if (blynkNeedReconnect || !Blynk.connected()) {
      blynkNeedReconnect = false;
      _blynkWifiClient.setTimeout(3);
      if (!Blynk.connect(3000)) {
        // Ensure any partially-open TLS session is torn down immediately.
        Blynk.disconnect();
        connectFailed = true;
        Serial.printf("BLYNK reconnect failed (freeHeap=%u, maxBlock=%u)\n",
                      static_cast<unsigned>(ESP.getFreeHeap()),
                      static_cast<unsigned>(ESP.getMaxAllocHeap()));
      }
    } else {
      Blynk.run();
    }

    while (Blynk.connected()) {
      CloudRecord rec;
      bool hasItem = false;
      if (xSemaphoreTake(cloudRingMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (cloudRingCount > 0) {
          rec = cloudRing[cloudRingHead];
          hasItem = true;
        }
        xSemaphoreGive(cloudRingMutex);
      }
      if (!hasItem) break;

      if (flushOneCloudRecord(rec)) {
        if (xSemaphoreTake(cloudRingMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
          if (cloudRingCount > 0) {
            cloudRingHead = (cloudRingHead + 1) % kCloudBufferCapacity;
            --cloudRingCount;
          }
          xSemaphoreGive(cloudRingMutex);
        }
      } else {
        break;
      }
    }

    xSemaphoreGive(cloudTlsMutex);
    if (connectFailed) vTaskDelay(pdMS_TO_TICKS(5000));
  }
}
#endif

inline void beginBlynkCloud() {
  initCloudTlsMutex();
#ifdef BINGO_USE_BLYNK_SSL
  if (!blynkConfigured()) {
    Serial.println("BLYNK disabled: set BLYNK_AUTH_TOKEN in BlynkSecrets.h");
    return;
  }
  cloudRingMutex = xSemaphoreCreateMutex();
  Blynk.config(BLYNK_AUTH_TOKEN, BLYNK_SERVER);
  if (!cloudRingMutex ||
      xTaskCreatePinnedToCore(blynkTask, "blynk", 6144, nullptr, 1, &blynkTaskHandle, 1) != pdPASS) {
    Serial.println("BLYNK: publisher task could not start");
    return;
  }
  Serial.println("BLYNK TLS client ready (with store-and-forward buffer)");
#else
  Serial.println("BLYNK disabled: define BLYNK_TEMPLATE_ID and BLYNK_TEMPLATE_NAME in BlynkSecrets.h");
#endif
}
