/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include "settings.h"
#include "SmartSpin_parameters.h"
#include "PowerTable_Helpers.h"
#include "FtmsCalibration.h"
#include "FlywheelTemperature.h"
#define POWERTABLE_LOG_TAG "PTable"

extern userParameters* userConfig;

class PowerTable {
 public:
  bool saveFlag                  = false;
  // RAM table is initialized for this coordinate session, even if no saved table could be loaded.
  bool _hasBeenLoadedThisSession = false;

  PTData ptData;
  PTHelpers ptHelpers;
  FtmsCalibration::Map ftmsCalibration;
  FlywheelTemperature flywheel;
  uint32_t positionEpoch     = 0;
  // Metadata can be read before homing; watts remain gated on a known origin.
  bool loadFtmsCalibration();

  // Pick up new power value and put them into the power table
  void processPowerValue(PowerBuffer& powerBuffer, int cadence, const Measurement& power, bool learningAllowed = true);

  // Sets stepper min/max value from power table
  void setStepperMinMax();

  // Catalogs a new entry into the power table.
  void newEntry(PowerBuffer& powerBuffer);

  // Only a meter or table output converts between live watts and the 110 F reference.
  int referenceWatts(int liveWatts) const {
    if (liveWatts <= 0 || !flywheel.active()) return liveWatts;
    const double reference = static_cast<double>(liveWatts) / livePowerFactor();
    return reference >= INT32_MAX ? INT32_MAX : std::lround(reference);
  }
  // Returns target position for live watts. Returns RETURN_ERROR if not found.
  int32_t lookup(int watts, int cad) { return ptHelpers.lookup(referenceWatts(watts), cad, ptData); }
  bool hasErgSeekSupport() { return this->ptHelpers.hasErgSeekSupport(this->ptData); }

  // Returns a local steps-per-watt slope only when two nearby cadence rows
  // provide consistent measured segments around the requested watts.
  bool lookupSlope(int watts, int cad, double& stepsPerWatt, PowerTableSlopeStatus::Value* status = nullptr) {
    if (!ptHelpers.lookupSlope(referenceWatts(watts), cad, stepsPerWatt, ptData, status)) return false;
    stepsPerWatt /= livePowerFactor();
    return true;
  }
  bool lookupErgSlope(int watts, int cad, double& stepsPerWatt, PowerTableSlopeStatus::Value* status = nullptr) {
    if (!ptHelpers.lookupErgSlope(referenceWatts(watts), cad, stepsPerWatt, ptData, status)) return false;
    stepsPerWatt /= livePowerFactor();
    return true;
  }

  // Returns live watts, or zero on an empty table or stopped cadence.
  int32_t lookupWatts(int cad, int32_t targetPosition, int* reference = nullptr) {
    const int watts = ptHelpers.lookupWatts(cad, targetPosition, ptData);
    if (reference) *reference = watts;
    return std::min<long>(MAX_ESTIMATED_POWER_WATTS, std::lround(watts * livePowerFactor()));
  }

  // Automatically load/save; allowSave=false reads without repairing or replacing the file.
  bool _manageSaveState(bool canSkipReliabilityChecks = false, bool allowSave = true);

  // save powertable from littlefs
  bool _save();

  // Reset the active power table and delete the saved power table.
  bool reset();

  // Discard coordinates in RAM without touching the saved table or homing settings.
  void clearRuntime(bool allowSavedTableLoad = false);

  // Display power table in log
  void toLog();

 private:
  float livePowerFactor() const { return flywheel.powerFactor(userConfig->getRoomTemperatureF()); }
  struct LearningAnchor {
    float watts = 0, position = 0;
    bool valid = false, published = false;
  };
  LearningAnchor learningAnchors[POWERTABLE_CAD_SIZE];
  uint32_t learningEpoch     = 0;
  unsigned long lastSaveTime = millis();
};

extern PowerTable* powerTable;
