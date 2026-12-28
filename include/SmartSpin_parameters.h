/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include <Arduino.h>
#include <mutex>

#include "settings.h"
#include "VirtualGearing.h"
#ifndef PLATFORMIO_ENV_NATIVE
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

#define CONFIG_LOG_TAG "Config"

enum class PowerSource : uint8_t { None, Bike, Meter, Table };

class Measurement {
 private:
  bool simulate;
  PowerSource powerSource = PowerSource::None;
  int value;
  int target;
  int min;
  int max;
  unsigned long timestamp;
  uint32_t valueTimestamp = 0;

  // Shared by value writers and snapshot readers across firmware tasks. Keeping
  // the mutex outside each instance also preserves Measurement's copy behavior.
  static std::mutex& valueMutex() {
    static std::mutex mutex;
    return mutex;
  }

  void updateValue(int val) {
    const unsigned long now = millis();
    value = val;
    timestamp = now;
    valueTimestamp = static_cast<uint32_t>(now);
  }

 public:
  struct ValueSample {
    int value;
    uint32_t timestamp;
    bool simulate;
    PowerSource source = PowerSource::None;
  };

  void setSimulate(bool sim) {
    std::lock_guard<std::mutex> lock(valueMutex());
    if (sim) powerSource = PowerSource::None;
    simulate        = sim;
    this->timestamp = millis();
  }
  bool getSimulate() { return simulate; }

  // Keep the source and the watts it describes in the same snapshot.
  void setValue(int val, PowerSource source = PowerSource::None) {
    std::lock_guard<std::mutex> lock(valueMutex());
    powerSource = source;
    updateValue(val);
  }
  void setValue(int val, bool simulated) {
    std::lock_guard<std::mutex> lock(valueMutex());
    powerSource = PowerSource::None;
    simulate = simulated;
    updateValue(val);
  }
  int getValue() { return value; }

  ValueSample getValueSample() const {
    std::lock_guard<std::mutex> lock(valueMutex());
    return {value, valueTimestamp, simulate, powerSource};
  }
  uint32_t getValueTimestamp() const { return getValueSample().timestamp; }

  void setTarget(int tar) {
    target          = tar;
    this->timestamp = millis();
  }

  void setMin(int min) { this->min = min; }
  int getMin() { return min; }

  void setMax(int max) { this->max = max; }
  int getMax() { return max; }

  int getTarget() { return target; }

  long getTimestamp() { return timestamp; }

  Measurement() {
    this->simulate  = false;
    this->value     = 0;
    this->target    = 0;
    this->min       = 0;
    this->max       = 0;
    this->timestamp = millis();
  }
};

class RuntimeParameters {
 private:
  double targetIncline = 0.0;
  float simulatedSpeed = 0.0;
  uint8_t FTMSMode     = 0x00;
  int shifterPosition  = 0;
  bool homed           = false;
  int32_t minStep      = -DEFAULT_STEPPER_TRAVEL;
  int32_t maxStep      = DEFAULT_STEPPER_TRAVEL;
  int minResistance    = -DEFAULT_RESISTANCE_RANGE;
  int maxResistance    = DEFAULT_RESISTANCE_RANGE;
  bool simTargetWatts  = false;
  bool bleLogEnabled   = false;

 public:
  Measurement watts;
  Measurement rawBrakePower;  // Independent heat input, including while the table supplies live watts.
  Measurement hr;
  Measurement cad;
  Measurement batt;
  Measurement resistance;

  void setTargetIncline(float inc) { targetIncline = inc; }
  float getTargetIncline() { return targetIncline; }

  void setSimulatedSpeed(float spd) { simulatedSpeed = spd; }
  float getSimulatedSpeed() { return simulatedSpeed; }

  void setFTMSMode(uint8_t mde) { FTMSMode = mde; }
  uint8_t getFTMSMode() { return FTMSMode; }

  void setShifterPosition(int sp) { shifterPosition = sp; }
  int getShifterPosition() { return shifterPosition; }

  void setHomed(bool hmd) { homed = hmd; }
  int getHomed() { return homed; }

  void setMinStep(int32_t ms) { minStep = ms != INT32_MIN ? ms : -DEFAULT_STEPPER_TRAVEL; }
  int32_t getMinStep() { return minStep; }

  void setMaxStep(int32_t ms) { maxStep = ms != INT32_MIN ? ms : DEFAULT_STEPPER_TRAVEL; }
  int32_t getMaxStep() { return maxStep; }

  void setSimTargetWatts(int tgt) { simTargetWatts = tgt; }
  bool getSimTargetWatts() { return simTargetWatts; }

  void setMinResistance(int min) { minResistance = min; }
  int getMinResistance() { return minResistance; }

  void setMaxResistance(int max) { maxResistance = max; }
  int getMaxResistance() { return maxResistance; }

  void setBleLogEnabled(bool enabled) { bleLogEnabled = enabled; }
  bool getBleLogEnabled() { return bleLogEnabled; }

  String returnJSON();
};

class userParameters {
 private:
  VirtualGearing::Gears gearProfile;
#ifndef PLATFORMIO_ENV_NATIVE
  mutable portMUX_TYPE gearMutex = portMUX_INITIALIZER_UNLOCKED;
#endif
  String deviceName;
  int shiftStep;
  bool stealthChop;
  uint8_t roomTemperatureF = DEFAULT_ROOM_TEMPERATURE_F;
  float inclineMultiplier;
  float powerCorrectionFactor;
  float ERGSensitivity;
  int stepperPower;
  int maxWatts;
  int minWatts;
  int stepperSpeed;
  bool stepperDir;
  bool shifterDir;
  bool pTab4Pwr              = false;
  bool udpLogEnabled         = false;
  int32_t hMin               = INT32_MIN;
  int32_t hMax               = INT32_MIN;
  bool FTMSControlPointWrite = false;
  int homingSensitivity      = DEFAULT_HOMING_SENSITIVITY;
  String ssid;
  String password;
  String connectedPowerMeter   = CONNECTED_POWER_METER;
  String connectedHeartMonitor = CONNECTED_HEART_MONITOR;
  String connectedRemote       = CONNECTED_REMOTE;
  String foundDevices          = "";

 public:
  VirtualGearing::Gears getGearProfile() const {
#ifndef PLATFORMIO_ENV_NATIVE
    portENTER_CRITICAL(&gearMutex);
#endif
    const VirtualGearing::Gears copy = gearProfile;
#ifndef PLATFORMIO_ENV_NATIVE
    portEXIT_CRITICAL(&gearMutex);
#endif
    return copy;
  }
  bool setGearTeeth(const uint16_t* values, size_t count) {
    VirtualGearing::Gears next;
    if (!next.assign(values, count)) return false;
    setGearProfile(next);
    return true;
  }
  void setGearProfile(const VirtualGearing::Gears& next) {
#ifndef PLATFORMIO_ENV_NATIVE
    portENTER_CRITICAL(&gearMutex);
#endif
    gearProfile = next;
#ifndef PLATFORMIO_ENV_NATIVE
    portEXIT_CRITICAL(&gearMutex);
#endif
  }
  bool setGearTeethJSON(const String& json);
  bool setGearPreset(uint16_t id) {
    VirtualGearing::Gears next;
    if (!next.assignPreset(id)) return false;
    setGearProfile(next);
    return true;
  }

  void setDeviceName(String dvn) { deviceName = dvn; }
  const char* getDeviceName() { return deviceName.c_str(); }

  void setShiftStep(int ss) { shiftStep = ss; }
  int getShiftStep() { return shiftStep; }

  void setStealthChop(bool sc) { stealthChop = sc; }
  bool getStealthChop() { return stealthChop; }

  void setFTMSControlPointWrite(bool cpw) { FTMSControlPointWrite = cpw; }
  bool getFTMSControlPointWrite() { return FTMSControlPointWrite; }

  void setInclineMultiplier(float im) { inclineMultiplier = im; }
  float getInclineMultiplier() { return inclineMultiplier; }

  int getRoomTemperatureF() const { return roomTemperatureF; }
  bool setRoomTemperatureF(int value) {
    if (value < MIN_ROOM_TEMPERATURE_F || value > MAX_ROOM_TEMPERATURE_F) return false;
    roomTemperatureF = static_cast<uint8_t>(value);
    return true;
  }

  void setPowerCorrectionFactor(float pcf) { powerCorrectionFactor = pcf; }
  float getPowerCorrectionFactor() { return powerCorrectionFactor; }

  float getERGSensitivity() { return ERGSensitivity; }
  void setERGSensitivity(float ergS) { ERGSensitivity = ergS; }

  void setSsid(String sid) { ssid = sid; }
  const char* getSsid() { return ssid.c_str(); }

  void setPassword(String pwd) { password = pwd; }
  const char* getPassword() { return password.c_str(); }
  bool passwordMatches(const String& value) { return password == value; }
  // True when the stored password differs from the factory default; reveals neither value nor length.
  bool isPasswordSet() const { return strcmp(password.c_str(), DEFAULT_PASSWORD) != 0; }

  void setConnectedPowerMeter(String cpm) { connectedPowerMeter = cpm; }
  const char* getConnectedPowerMeter() { return connectedPowerMeter.c_str(); }

  void setConnectedHeartMonitor(String cHr) { connectedHeartMonitor = cHr; }
  const char* getConnectedHeartMonitor() { return connectedHeartMonitor.c_str(); }

  void setConnectedRemote(String cRemote) { connectedRemote = cRemote; }
  const char* getConnectedRemote() { return connectedRemote.c_str(); }

  void setStepperPower(int sp) { stepperPower = sp; }
  int getStepperPower() { return stepperPower; }

  void setStepperSpeed(int sp) { stepperSpeed = sp; }
  int getStepperSpeed() { return stepperSpeed; }

  void setMaxWatts(int maxW) { maxWatts = maxW; }
  int getMaxWatts() { return maxWatts; }

  void setMinWatts(int minW) { minWatts = minW; }
  int getMinWatts() { return minWatts; }

  void setStepperDir(bool sd) { stepperDir = sd; }
  bool getStepperDir() { return stepperDir; }

  void setShifterDir(bool shd) { shifterDir = shd; }
  bool getShifterDir() { return shifterDir; }

  void setUdpLogEnabled(bool enabled) { udpLogEnabled = enabled; }
  bool getUdpLogEnabled() { return udpLogEnabled; }

  void setPTab4Pwr(bool pTab) { pTab4Pwr = pTab; }
  bool getPTab4Pwr() { return pTab4Pwr; }

  void setFoundDevices(String fdv) { foundDevices = fdv; }
  const char* getFoundDevices() { return foundDevices.c_str(); }

  void setHMin(int32_t min) { hMin = min; }
  int32_t getHMin() { return hMin; }

  void setHMax(int32_t max) { hMax = max; }
  int32_t getHMax() { return hMax; }

  void setHomingSensitivity(int sensitivity) { homingSensitivity = sensitivity; }
  int getHomingSensitivity() { return homingSensitivity; }

  void setDefaults();
  String returnJSON();
  void saveToLittleFS();
  void loadFromLittleFS();
  void printFile();
};
