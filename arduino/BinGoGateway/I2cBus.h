#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

inline SemaphoreHandle_t i2cMutex = nullptr;

inline bool initI2cMutex() {
  if (!i2cMutex) i2cMutex = xSemaphoreCreateMutex();
  return i2cMutex != nullptr;
}

class I2cLock {
 public:
  explicit I2cLock(TickType_t timeoutTicks = pdMS_TO_TICKS(100))
      : locked_(i2cMutex && xSemaphoreTake(i2cMutex, timeoutTicks) == pdTRUE) {}

  ~I2cLock() {
    if (locked_) xSemaphoreGive(i2cMutex);
  }

  I2cLock(const I2cLock &) = delete;
  I2cLock &operator=(const I2cLock &) = delete;

  bool acquired() const { return locked_; }

 private:
  bool locked_;
};
