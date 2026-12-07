#pragma once

#include <Arduino.h>
#include <DHT.h>
#include <Wire.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "BH1750Driver.h"
#include "I2cBus.h"

extern std::atomic<bool> yoloBusy;
extern std::atomic<bool> otaInProgress;

constexpr uint8_t dhtDataPin = 23;
constexpr uint8_t lightAddress = BH1750Driver::defaultAddress;
constexpr unsigned long environmentReadMs = 2500;

DHT gatewayDht(dhtDataPin, DHT11);
BH1750Driver gatewayLight(lightAddress, Wire);
std::atomic<float> temperatureC{NAN};
std::atomic<float> humidityPercent{NAN};
std::atomic<float> lightLux{NAN};

inline void readEnvironmentOnce() {
  humidityPercent.store(gatewayDht.readHumidity());
  temperatureC.store(gatewayDht.readTemperature());

  float lux = NAN;
  if (gatewayLight.isReady()) {
    I2cLock lock;
    if (lock.acquired() && !gatewayLight.readLux(lux)) {
      lux = NAN;
    }
  }
  lightLux.store(lux);
}

inline void environmentSensorTask(void *) {
  for (;;) {
    // DHT11 uses InterruptLock (disables interrupts while bit-banging); skip during YOLO/OTA.
    if (!yoloBusy.load() && !otaInProgress.load()) {
      readEnvironmentOnce();
    }
    vTaskDelay(pdMS_TO_TICKS(environmentReadMs));
  }
}

inline void beginEnvironmentSensors(bool i2cReady) {
  gatewayDht.begin();
  if (i2cReady) {
    bool lightReady = false;
    {
      I2cLock lock;
      if (lock.acquired()) {
        lightReady = gatewayLight.begin(BH1750Driver::Mode::ContHighRes,
                                        BH1750Driver::defaultMtreg);
      }
    }
    Serial.println(lightReady ? "BH1750 ready at 0x23" : "BH1750: no reply at 0x23");
  }
  if (xTaskCreatePinnedToCore(environmentSensorTask, "env", 3072, nullptr, 1, nullptr, 1) != pdPASS) {
    Serial.println("Environment sensor task could not start");
  }
}
