/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "Main.h"
#include "SS2KLog.h"
#include "SmartSpin_parameters.h"

#include <ArduinoJson.h>
#include <LittleFS.h>
#include <string>

String RuntimeParameters::returnJSON() {
  // Allocate a temporary JsonDocument
  // Don't forget to change the capacity to match your requirements.
  // Use arduinojson.org/assistant to compute the capacity.
JsonDocument doc;
  // Set the values in the document

  doc["watts"]            = this->watts.getValue();
  doc["targetWatts"]      = this->watts.getTarget();
  doc["simWatts"]         = this->watts.getSimulate();
  doc["hr"]               = this->hr.getValue();
  doc["simHr"]            = this->hr.getSimulate();
  doc["cad"]              = this->cad.getValue();
  doc["simCad"]           = this->cad.getSimulate();
  doc["resistance"]       = this->resistance.getValue();
  doc["targetResistance"] = this->resistance.getTarget();
  doc["homed"]            = this->homed;
  doc["targetIncline"]    = this->targetIncline;
  doc["speed"]            = this->simulatedSpeed;
  doc["simTargetWatts"]   = this->simTargetWatts;
  doc["FTMSMode"]         = this->FTMSMode;
  doc["shifterPosition"]  = this->shifterPosition;
  doc["minStep"]          = this->minStep;
  doc["maxStep"]          = this->maxStep;
  doc["minResistance"]    = this->minResistance;
  doc["maxResistance"]    = this->maxResistance;
  doc["bleLogEnabled"]    = this->bleLogEnabled;

  String output;
  serializeJson(doc, output);
  return output;
}

// Default Values
void userParameters::setDefaults() {
  const VirtualGearing::Gears defaults;
  setGearProfile(defaults);
  deviceName            = DEVICE_NAME;
  shiftStep             = DEFAULT_SHIFT_STEP;
  stealthChop           = STEALTHCHOP;
  stepperPower          = DEFAULT_STEPPER_POWER;
  stepperSpeed          = DEFAULT_STEPPER_SPEED;
  inclineMultiplier     = INCLINE_MULTIPLIER;
  roomTemperatureF      = DEFAULT_ROOM_TEMPERATURE_F;
  powerCorrectionFactor = 1.0;
  ERGSensitivity        = ERG_SENSITIVITY;
  ssid                  = DEVICE_NAME;
  password              = DEFAULT_PASSWORD;
  connectedPowerMeter   = CONNECTED_POWER_METER;
  connectedHeartMonitor = CONNECTED_HEART_MONITOR;
  connectedRemote       = CONNECTED_REMOTE;
  foundDevices          = " ";
  maxWatts              = DEFAULT_MAX_WATTS;
  minWatts              = DEFAULT_MIN_WATTS;
  stepperDir            = true;
  shifterDir            = true;
  udpLogEnabled         = false;
  pTab4Pwr              = false;
  hMin                  = INT32_MIN;
  hMax                  = INT32_MIN;
  homingSensitivity     = DEFAULT_HOMING_SENSITIVITY;
}

//---------------------------------------------------------------------------------
//-- return all config as one a single JSON string
// This output goes to clients (HTTP, BLE, DirCon). Never add secrets here.
String userParameters::returnJSON() {
  // Allocate a temporary JsonDocument
  // Don't forget to change the capacity to match your requirements.
  // Use arduinojson.org/assistant to compute the capacity.
 JsonDocument doc;
  // Set the values in the document

  doc["firmwareVersion"]       = FIRMWARE_VERSION;
  doc["deviceName"]            = deviceName;
  doc["shiftStep"]             = shiftStep;
  const VirtualGearing::Gears gears = getGearProfile();
  doc["gearPreset"] = gears.preset;
  JsonArray teeth = doc["gearTeeth"].to<JsonArray>();
  if (gears.preset == VirtualGearing::CUSTOM_TEETH) {
    for (size_t i = 0; i < gears.count; ++i) teeth.add(gears.teeth[i]);
  }
  doc["stepperPower"]          = stepperPower;
  doc["stepperSpeed"]          = stepperSpeed;
  doc["stealthChop"]           = stealthChop;
  doc["inclineMultiplier"]     = inclineMultiplier;
  doc["roomTemperatureF"]      = roomTemperatureF;
  doc["powerCorrectionFactor"] = powerCorrectionFactor;
  doc["ERGSensitivity"]        = ERGSensitivity;
  doc["ssid"]                  = ssid;
  // The key stays present but empty on purpose: older web pages and apps copy it into their password field,
  // and a missing key would leave stale text there that they would then save back.
  doc["password"]              = "";
  doc["passwordSet"]           = isPasswordSet();
  doc["connectedPowerMeter"]   = connectedPowerMeter;
  doc["connectedHeartMonitor"] = connectedHeartMonitor;
  doc["connectedRemote"]       = connectedRemote;
  doc["foundDevices"]          = foundDevices;
  doc["maxWatts"]              = maxWatts;
  doc["minWatts"]              = minWatts;
  doc["shifterDir"]            = shifterDir;
  doc["stepperDir"]            = stepperDir;
  doc["udpLogEnabled"]         = udpLogEnabled;
  doc["pTab4Pwr"]              = pTab4Pwr;
  doc["hMin"]                  = hMin;
  doc["hMax"]                  = hMax;
  doc["homingSensitivity"]     = homingSensitivity;

  String output;
  serializeJson(doc, output);
  return output;
}

//-- Saves all parameters to LittleFS
// This is the storage serialisation: it keeps the real password and is never sent to clients.
void userParameters::saveToLittleFS() {
  // Allocate a temporary JsonDocument
  // Don't forget to change the capacity to match your requirements.
  // Use arduinojson.org/assistant to compute the capacity.
 JsonDocument doc;

  // Set the values in the document
  // commented items are not needed in save file

  doc["deviceName"]            = deviceName;
  doc["shiftStep"]             = shiftStep;
  const VirtualGearing::Gears gears = getGearProfile();
  doc["gearPreset"] = gears.preset;
  JsonArray profile = doc["gearTeeth"].to<JsonArray>();
  if (gears.preset == VirtualGearing::CUSTOM_TEETH) {
    for (size_t i = 0; i < gears.count; ++i) profile.add(gears.teeth[i]);
  }
  doc["stepperPower"]          = stepperPower;
  doc["stepperSpeed"]          = stepperSpeed;
  doc["stealthChop"]           = stealthChop;
  doc["inclineMultiplier"]     = inclineMultiplier;
  doc["roomTemperatureF"]      = roomTemperatureF;
  doc["powerCorrectionFactor"] = powerCorrectionFactor;
  doc["ERGSensitivity"]        = ERGSensitivity;
  doc["ssid"]                  = ssid;
  doc["password"]              = password;
  doc["connectedPowerMeter"]   = connectedPowerMeter;
  doc["connectedHeartMonitor"] = connectedHeartMonitor;
  doc["connectedRemote"]       = connectedRemote;
  // doc["foundDevices"]          = foundDevices;
  doc["maxWatts"]      = maxWatts;
  doc["minWatts"]      = minWatts;
  doc["shifterDir"]    = shifterDir;
  doc["stepperDir"]    = stepperDir;
  doc["udpLogEnabled"] = udpLogEnabled;
  doc["pTab4Pwr"]      = pTab4Pwr;
  doc["hMin"]          = hMin;
  doc["hMax"]          = hMax;
  doc["homingSensitivity"]     = homingSensitivity;

  std::string json;
  serializeJson(doc, json);

  // Boot and the app's save-all often save identical settings. Compare first so they don't wear the flash.
  File saved = LittleFS.open(configFILENAME);
  if (saved) {
    std::string current(json.size() + 1, '\0');  // One extra byte detects a longer file.
    const size_t length = saved.readBytes(&current[0], current.size());
    saved.close();
    if (length == json.size() && current.compare(0, length, json) == 0) {
      SS2K_LOG(CONFIG_LOG_TAG, "Settings unchanged, not writing %s", configFILENAME);
      return;
    }
  }

  // Delete existing file, otherwise the configuration is appended to the file
  LittleFS.remove(configFILENAME);

  // Open file for writing
  SS2K_LOG(CONFIG_LOG_TAG, "Writing File: %s", configFILENAME);
  File file = LittleFS.open(configFILENAME, FILE_WRITE);
  if (!file) {
    SS2K_LOG(CONFIG_LOG_TAG, "Failed to create file");
    return;
  }

  if (file.write(reinterpret_cast<const uint8_t*>(json.data()), json.size()) != json.size()) {
    SS2K_LOG(CONFIG_LOG_TAG, "Failed to write to file");
  }
  // Close the file
  file.close();
}

// Loads the JSON configuration from a file into a userParameters Object
void userParameters::loadFromLittleFS() {
  setDefaults();
  // Open file for reading
  SS2K_LOG(CONFIG_LOG_TAG, "Reading File: %s", configFILENAME);
  File file = LittleFS.open(configFILENAME);

  // load defaults if filename doesn't exist
  if (!file) {
    SS2K_LOG(CONFIG_LOG_TAG, "Couldn't find configuration file.");
    return;
  }
  // Allocate a temporary JsonDocument
  // Don't forget to change the capacity to match your requirements.
  // Use arduinojson.org/v6/assistant to compute the capacity.
JsonDocument doc;

  // Deserialize the JSON document
  DeserializationError error = deserializeJson(doc, file);
  if (error) {
    SS2K_LOG(CONFIG_LOG_TAG, "Failed to deserialize. Using defaults");
    return;
  }

  if (doc["gearPreset"].is<uint16_t>() && doc["gearPreset"].as<uint16_t>() != VirtualGearing::CUSTOM_TEETH) {
    setGearPreset(doc["gearPreset"].as<uint16_t>());
  } else if (doc["gearTeeth"].is<JsonArray>()) {
    String teeth;
    serializeJson(doc["gearTeeth"], teeth);
    setGearTeethJSON(teeth);
  }

  // Copy values from the JsonDocument to the Config
  setDeviceName(doc["deviceName"]);
  setShiftStep(doc["shiftStep"]);
  setStepperPower(doc["stepperPower"]);
  setStealthChop(doc["stealthChop"]);
  setInclineMultiplier(doc["inclineMultiplier"]);
  if (doc["roomTemperatureF"].is<int>()) setRoomTemperatureF(doc["roomTemperatureF"].as<int>());
  setSsid(doc["ssid"]);
  setPassword(doc["password"]);
  setConnectedPowerMeter(doc["connectedPowerMeter"]);
  setConnectedHeartMonitor(doc["connectedHeartMonitor"]);
  // setFoundDevices(doc["foundDevices"]);

  // If statements to upgrade old versions of config.txt that didn't include these
  if (doc["ERGSensitivity"]) {
    setERGSensitivity(doc["ERGSensitivity"]);
  }
  if (!doc["maxWatts"].isNull()) {
    setMaxWatts(doc["maxWatts"]);
  }
  if (doc["stepperSpeed"]) {
    setStepperSpeed(doc["stepperSpeed"]);
  }
  if (!doc["minWatts"].isNull()) {
    setMinWatts(doc["minWatts"]);
  }
  if (!doc["stepperDir"].isNull()) {
    setStepperDir(doc["stepperDir"]);
  }
  if (!doc["shifterDir"].isNull()) {
    setShifterDir(doc["shifterDir"]);
  }
  if (!doc["udpLogEnabled"].isNull()) {
    setUdpLogEnabled(doc["udpLogEnabled"]);
  }
  if (!doc["pTab4Pwr"].isNull()) {
    setPTab4Pwr(doc["pTab4Pwr"]);
  }
  if (doc["powerCorrectionFactor"]) {
    setPowerCorrectionFactor(doc["powerCorrectionFactor"]);
    if ((getPowerCorrectionFactor() < MIN_PCF) || (getPowerCorrectionFactor() > MAX_PCF)) {
      setPowerCorrectionFactor(1);
    }
  }
  if (doc["connectedRemote"]) {
    setConnectedRemote(doc["connectedRemote"]);
  }
  if (!doc["hMin"].isNull()) {
    setHMin(doc["hMin"]);
  }
  if (!doc["hMax"].isNull()) {
    setHMax(doc["hMax"]);
  }
  if (!doc["homingSensitivity"].isNull()) {
    setHomingSensitivity(doc["homingSensitivity"]);
  }

  SS2K_LOG(CONFIG_LOG_TAG, "Config File Loaded: %s", configFILENAME);
  file.close();
}

// Prints the content of a file to the Serial
void userParameters::printFile() {
  // Open file for reading
  SS2K_LOG(CONFIG_LOG_TAG, "Contents of file: %s", configFILENAME);
  File file = LittleFS.open(configFILENAME);
  if (!file) {
    SS2K_LOG(CONFIG_LOG_TAG, "Failed to read file");
    return;
  }

  // Close the file
  file.close();
}

// JSON and binary profiles share the same whole-array validation.
bool userParameters::setGearTeethJSON(const String& json) {
  if (json.length() > 256) return false;
  JsonDocument doc;
  if (deserializeJson(doc, json) || !doc.is<JsonArray>()) return false;
  JsonArray array = doc.as<JsonArray>();
  if (array.size() == 1 || array.size() > VirtualGearing::MAX_GEARS) return false;
  uint16_t values[VirtualGearing::MAX_GEARS];
  size_t i = 0;
  for (JsonVariant value : array) {
    if (!value.is<uint16_t>()) return false;
    values[i++] = value.as<uint16_t>();
  }
  return setGearTeeth(values, i);
}
