#pragma once

#include <Arduino.h>
#include <initializer_list>

// Use the exact class names returned by YOLO. A class belongs in one bin only.
// 2-compartment layout on the Home rotation axis: Bin 1 = Recycle, Bin 3 = General (opposite tilt).
constexpr std::initializer_list<const char *> binClasses[] = {
    {"plastic", "glass", "metal", "paper"},  // Bin 1 (Recycle)
    {},                                      // Bin 2 (unused)
    {"general", "organic"},                  // Bin 3 (General)
    {},                                      // Bin 4 (unused)
};
 
inline uint8_t binForClass(const char *name) {
  uint8_t match = 0;
  for (uint8_t i = 0; i < 4; ++i) {
    for (const char *label : binClasses[i]) {
      if (strcmp(name, label) != 0) continue;
      if (match && match != i + 1) {
        Serial.printf("Sort: class %s is listed in multiple bins\n", name);
        return 0;
      }
      match = i + 1;
    }
  }
  return match;
}
