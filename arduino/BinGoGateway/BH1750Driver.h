#pragma once

#include <Arduino.h>
#include <Wire.h>
#include <stdint.h>

// Low-level I2C register/opcode driver for the ROHM BH1750FVI ambient light sensor.
// Reference: BH1750FVI datasheet command set and MTreg sensitivity scaling.
class BH1750Driver {
 public:
  // BH1750 operating modes define resolution and measurement behavior.
  enum class Mode : uint8_t {
    ContHighRes = 0x10,     // 1 lx resolution, ~120 ms
    ContHighRes2 = 0x11,    // 0.5 lx resolution, ~120 ms
    ContLowRes = 0x13,      // 4 lx resolution, ~16 ms
    OneTimeHighRes = 0x20,  // 1 lx resolution, power-down after read
    OneTimeHighRes2 = 0x21, // 0.5 lx resolution, power-down after read
    OneTimeLowRes = 0x23,   // 4 lx resolution, power-down after read
  };

  // Default I2C address, sensitivity, and valid MTreg range.
  static constexpr uint8_t defaultAddress = 0x23;
  static constexpr uint8_t defaultMtreg = 69;
  static constexpr uint8_t minMtreg = 31;
  static constexpr uint8_t maxMtreg = 254;

  // Bind the driver to an I2C address and TwoWire bus.
  explicit BH1750Driver(uint8_t address = defaultAddress, TwoWire &bus = Wire)
      : address_(address), bus_(bus) {}

  // Initialize the sensor, measurement time register, and selected operating mode.
  bool begin(Mode mode = Mode::ContHighRes, uint8_t mtreg = defaultMtreg) {
    ready_ = false;
    if (!powerOn()) return false;
    if (!resetDataRegister()) return false;
    if (!setMeasurementTime(mtreg)) return false;
    if (!setMode(mode)) return false;
    ready_ = true;
    return true;
  }

  // Enter power-down mode to reduce sensor power consumption.
  bool powerDown() { return writeOpcode(opPowerDown); }
  // Wake the sensor into a state ready to receive commands.
  bool powerOn() { return writeOpcode(opPowerOn); }
  // Clear the sensor's data register before starting measurements.
  bool resetDataRegister() { return writeOpcode(opReset); }

  // Set the measurement-time register while enforcing its datasheet limits.
  bool setMeasurementTime(uint8_t mtreg) {
    if (mtreg < minMtreg || mtreg > maxMtreg) return false;
    // Datasheet MTreg command split: high 3 bits (01000_MT[7:5]), low 5 bits (011_MT[4:0]).
    const uint8_t highCmd = opMtregHighMask | (mtreg >> 5);
    const uint8_t lowCmd = opMtregLowMask | (mtreg & 0x1F);
    if (!writeOpcode(highCmd) || !writeOpcode(lowCmd)) return false;
    mtreg_ = mtreg;
    return true;
  }

  // Write and remember the selected continuous or one-time measurement mode.
  bool setMode(Mode mode) {
    if (!writeOpcode(static_cast<uint8_t>(mode))) return false;
    mode_ = mode;
    return true;
  }

  // Read the 16-bit raw light value from the sensor over I2C.
  bool readRaw(uint16_t &raw) {
    if (!ready_) return false;
    if (bus_.requestFrom(address_, size_t{2}) != 2) return false;
    const uint16_t high = bus_.read();
    const uint16_t low = bus_.read();
    raw = static_cast<uint16_t>((high << 8) | low);
    return true;
  }

  // Convert the raw sensor value to lux using MTreg and resolution scaling.
  bool readLux(float &lux) {
    uint16_t raw = 0;
    if (!readRaw(raw)) return false;
    // Datasheet formula: lux = raw / 1.2 * (69 / MTreg); HighRes2 adds an extra /2 factor.
    float divisor = 1.2f * (static_cast<float>(mtreg_) / static_cast<float>(defaultMtreg));
    if (mode_ == Mode::ContHighRes2 || mode_ == Mode::OneTimeHighRes2) {
      divisor *= 2.0f;
    }
    lux = static_cast<float>(raw) / divisor;
    return true;
  }

  // Expose initialization status and the current sensor configuration.
  bool isReady() const { return ready_; }
  uint8_t address() const { return address_; }
  uint8_t measurementTime() const { return mtreg_; }

 private:
  // BH1750 I2C opcodes and MTreg command masks.
  static constexpr uint8_t opPowerDown = 0x00;
  static constexpr uint8_t opPowerOn = 0x01;
  static constexpr uint8_t opReset = 0x07;
  static constexpr uint8_t opMtregHighMask = 0x40;
  static constexpr uint8_t opMtregLowMask = 0x60;

  // Send a single BH1750 command opcode on the I2C bus.
  bool writeOpcode(uint8_t opcode) {
    bus_.beginTransmission(address_);
    bus_.write(opcode);
    return bus_.endTransmission() == 0;
  }

  uint8_t address_;
  TwoWire &bus_;
  Mode mode_ = Mode::ContHighRes;
  uint8_t mtreg_ = defaultMtreg;
  bool ready_ = false;
};
