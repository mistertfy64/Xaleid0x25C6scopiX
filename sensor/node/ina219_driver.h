#pragma once
/*
  Low-level I2C register driver for Texas Instruments INA219 (E8).

  Programs Configuration (0x00) and Calibration (0x05) registers directly over
  I2C and reads 16-bit big-endian registers (no Adafruit library):
    - 0x00 Configuration : 0x399F (32V bus, +/-320mV shunt PGA, 12-bit ADC, continuous)
    - 0x01 Shunt Voltage : 10 uV / LSB (signed 16-bit)
    - 0x02 Bus Voltage   : bits [15:3], 4 mV / LSB
    - 0x03 Power         : 20 * Current_LSB = 2.0 mW / LSB
    - 0x04 Current       : Current_LSB = 0.1 mA / LSB (for 0.1 ohm shunt, cal = 4096)
    - 0x05 Calibration   : 4096 = trunc(0.04096 / (0.0001 A * 0.1 ohm))
*/
#include <Arduino.h>
#include <Wire.h>
#include <math.h>
#include <stdint.h>

class Ina219Driver {
public:
  static constexpr uint8_t  DEFAULT_ADDR     = 0x40;
  static constexpr uint8_t  REG_CONFIG       = 0x00;
  static constexpr uint8_t  REG_SHUNT_V      = 0x01;
  static constexpr uint8_t  REG_BUS_V        = 0x02;
  static constexpr uint8_t  REG_POWER        = 0x03;
  static constexpr uint8_t  REG_CURRENT      = 0x04;
  static constexpr uint8_t  REG_CALIBRATION  = 0x05;

  // 32V range (0x2000) | gain /8 +/-320mV (0x1800) | 12-bit bus (0x0180)
  // | 12-bit shunt (0x0018) | continuous shunt+bus (0x0007) = 0x399F
  static constexpr uint16_t CONFIG_32V_2A    = 0x399F;
  static constexpr uint16_t CAL_32V_2A       = 4096;

  bool begin(uint8_t addr = DEFAULT_ADDR, TwoWire *wire = &Wire) {
    _addr = addr;
    _wire = wire;
    if (!writeReg16(REG_CALIBRATION, CAL_32V_2A)) return false;
    if (!writeReg16(REG_CONFIG, CONFIG_32V_2A)) return false;
    return true;
  }

  float getBusVoltage_V() {
    uint16_t raw = 0;
    if (!readReg16(REG_BUS_V, raw)) return NAN;
    return (float)(raw >> 3) * 0.004f;
  }

  float getShuntVoltage_mV() {
    uint16_t raw = 0;
    if (!readReg16(REG_SHUNT_V, raw)) return NAN;
    return (float)((int16_t)raw) * 0.01f;
  }

  float getCurrent_mA() {
    // Re-write calibration register in case INA219 reset under brownout
    if (!writeReg16(REG_CALIBRATION, CAL_32V_2A)) return NAN;
    uint16_t raw = 0;
    if (!readReg16(REG_CURRENT, raw)) return NAN;
    return (float)((int16_t)raw) * 0.1f;
  }

  float getPower_mW() {
    if (!writeReg16(REG_CALIBRATION, CAL_32V_2A)) return NAN;
    uint16_t raw = 0;
    if (!readReg16(REG_POWER, raw)) return NAN;
    return (float)((int16_t)raw) * 2.0f;
  }

private:
  uint8_t _addr = DEFAULT_ADDR;
  TwoWire *_wire = &Wire;

  bool writeReg16(uint8_t reg, uint16_t value) {
    if (!_wire) return false;
    _wire->beginTransmission(_addr);
    _wire->write(reg);
    _wire->write((uint8_t)(value >> 8));
    _wire->write((uint8_t)(value & 0xFF));
    return _wire->endTransmission() == 0;
  }

  bool readReg16(uint8_t reg, uint16_t &outValue) {
    if (!_wire) return false;
    _wire->beginTransmission(_addr);
    _wire->write(reg);
    if (_wire->endTransmission(true) != 0) return false;
    if (_wire->requestFrom(_addr, (uint8_t)2) != 2) return false;
    uint8_t msb = _wire->read();
    uint8_t lsb = _wire->read();
    outValue = ((uint16_t)msb << 8) | (uint16_t)lsb;
    return true;
  }
};
