#pragma once
/*
  Low-level I2C / SMBus register driver for Melexis MLX90614 (E8).

  Implements direct SMBus Read Word protocol over Wire (no Adafruit library):
    1. Start + Slave Write (addr << 1) + RAM command byte (0x06 / 0x07)
    2. Repeated Start (endTransmission(false)) + Slave Read ((addr << 1) | 1)
    3. Read 3 bytes: Data LSB, Data MSB, PEC (SMBus CRC-8, polynomial 0x07)
    4. Verify CRC-8 PEC and bit 15 error flag, then convert 0.02 K/LSB to deg C
*/
#include <Arduino.h>
#include <Wire.h>
#include <math.h>
#include <stdint.h>

class Mlx90614Driver {
public:
  static constexpr uint8_t DEFAULT_ADDR = 0x5A;
  static constexpr uint8_t REG_TA       = 0x06;  // Ambient temperature RAM
  static constexpr uint8_t REG_TOBJ1    = 0x07;  // Object 1 temperature RAM

  bool begin(uint8_t addr = DEFAULT_ADDR, TwoWire *wire = &Wire) {
    _addr = addr;
    _wire = wire;
    _wire->beginTransmission(_addr);
    if (_wire->endTransmission() != 0) return false;
    // Verify a valid SMBus read with CRC-8 succeeds
    uint16_t raw = 0;
    return readWordWithPec(REG_TA, raw);
  }

  float readAmbientTempC() {
    return readTempC(REG_TA);
  }

  float readObjectTempC() {
    return readTempC(REG_TOBJ1);
  }

private:
  uint8_t _addr = DEFAULT_ADDR;
  TwoWire *_wire = &Wire;

  static uint8_t crc8Step(uint8_t crc, uint8_t data) {
    crc ^= data;
    for (uint8_t i = 0; i < 8; i++) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
    }
    return crc;
  }

  bool readWordWithPec(uint8_t reg, uint16_t &outWord) {
    if (!_wire) return false;
    _wire->beginTransmission(_addr);
    _wire->write(reg);
    // Repeated start (false) is required by SMBus for MLX90614
    if (_wire->endTransmission(false) != 0) return false;

    uint8_t received = _wire->requestFrom(_addr, (uint8_t)3);
    if (received != 3) return false;

    uint8_t lsb = _wire->read();
    uint8_t msb = _wire->read();
    uint8_t pec = _wire->read();

    uint8_t crc = 0;
    crc = crc8Step(crc, (uint8_t)(_addr << 1));
    crc = crc8Step(crc, reg);
    crc = crc8Step(crc, (uint8_t)((_addr << 1) | 0x01));
    crc = crc8Step(crc, lsb);
    crc = crc8Step(crc, msb);
    if (crc != pec) return false;

    outWord = (uint16_t)lsb | ((uint16_t)msb << 8);
    return true;
  }

  float readTempC(uint8_t reg) {
    uint16_t raw = 0;
    if (!readWordWithPec(reg, raw)) return NAN;
    if (raw & 0x8000) return NAN;  // MLX90614 error flag bit
    return (raw * 0.02f) - 273.15f;
  }
};
