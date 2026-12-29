/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "ERG_Mode.h"
#include <new>
#include "SS2KLog.h"
#include "Main.h"
#include "Power_Table.h"
#include <LittleFS.h>
#include <algorithm>
#include <cmath>

static unsigned long ergTimer = millis() + ERG_MODE_DELAY;

namespace {
bool usingTablePower() { return powerTable->flywheel.source == PowerSource::Table; }

bool ftmsBikeConnected() {
  for (const auto& device : spinBLEClient.myBLEDevices)
    if (device.isFTMS) return true;
  return false;
}

double scheduledErgGain(double sensitivity, int operatingWatts, int cadence, bool& usedPowerTable, PowerTableSlopeStatus::Value& slopeStatus) {
  usedPowerTable = false;

  sensitivity           = ErgControl::sanitizeSensitivity(sensitivity);
  const double fallback = ErgControl::fallbackGain(sensitivity, operatingWatts);
  double localStepsPerWatt;
  if (powerTable->lookupErgSlope(operatingWatts, cadence, localStepsPerWatt, &slopeStatus)) {
    const double gain = localStepsPerWatt * sensitivity / ErgControl::SLOPE_CONTROL_DIVISOR;
    usedPowerTable    = true;
    return ErgControl::blendedTableGain(gain, fallback);
  }
  return fallback;
}

}  // namespace

void ErgMode::prepareMode() {
  const bool active = rtConfig->getFTMSMode() == FitnessMachineControlPointProcedure::SetTargetPower;
  if (active == wasErgMode) return;
  wasErgMode                 = active;
  tableSeekState             = TableSeekState::INACTIVE;
  tableSeekFirstArrivalValid = false;
  tableSeekHadHighTarget     = false;
  pausedTargetWatts          = 0;
  feedbackWaiting = tableSeekPidSeedValid = false;
  tableCorrectionNeedsProgress            = false;
  mode                                    = Mode::MAINTAIN;
  cadenceReference                        = 0;
  responseTimestamp                       = 0;
  responsePreviousFresh                   = false;
  responseTrend                           = 0;
  responsePreviousTrend                   = 0;
  transitionTarget                        = INT32_MIN;
  highPowerTransition                     = false;
  boundedSeekTransition                   = false;
  hasHighPowerRequest                     = false;
  rapidSeekResponse                       = false;
  offsetSettledAt = offsetPosition = offsetCadence = 0;
  feedbackEarlyRetreatTarget              = INT32_MIN;
  feedbackUpdateValid                     = false;
  _resetSpinUp();
  tableSeekDropCadence = false;
  historySettledAt     = 0;
  prevWatts.setTarget(0);
  ergTimer = millis();
  if (active) {
    // SIM uses hundredths of a grade in this shared field; ERG uses steps.
    rtConfig->setTargetIncline(ss2k->getCurrentPosition());
    SS2K_LOG(ERG_MODE_LOG_TAG, "Entering ERG at current position %d", ss2k->getCurrentPosition());
  }
}

void ErgMode::_trackControlMove(int32_t position) {
  controlMinimum = std::min(controlMinimum, std::min(position, ss2k->getCurrentPosition()));
  controlMaximum = std::max(controlMaximum, std::max(position, ss2k->getCurrentPosition()));
}

void ErgMode::runERG() {
  static PowerBuffer powerBuffer;
  static int loopCounter = 0;
  static uint32_t lastHeatUpdate = 0;
  const auto powerSample = rtConfig->watts.getValueSample();
  const uint32_t now = millis();
  const bool tablePowerMode = ss2k->usePowerTableForPower() && !powerSample.simulate;
  auto& flywheel = powerTable->flywheel;
  // Pairing alone says nothing about which device supplied these watts.
  PowerSource source = powerSample.simulate ? PowerSource::None : powerSample.source;
  if (tablePowerMode) {
    source = PowerSource::Table;
  } else if (source == PowerSource::Table || (source == PowerSource::Meter &&
             (!spinBLEClient.connectedPM || now - powerSample.timestamp >= FlywheelTemperature::HOLD_MS))) {
    source = PowerSource::None;
  }
  const bool sourceChanged = source != flywheel.source;
  if (sourceChanged) {
    // Discard partial sample windows, interpolation anchors and seek confidence.
    // Keep committed rows and the homing calibration intact.
    ++powerTable->positionEpoch;
    resetTableConfidence();
    flywheel.source = source;
    if (tablePowerMode) prevWatts.setTarget(0);
  }
  if (source == PowerSource::Meter && (sourceChanged || now - lastHeatUpdate >= 500)) {
    const auto raw = rtConfig->rawBrakePower.getValueSample();
    lastHeatUpdate = millis();
    flywheel.update(lastHeatUpdate, raw.timestamp, raw.source == PowerSource::Meter ? raw.value : 0);
  }

  const bool originChanged = pedalEpoch != powerTable->positionEpoch;
  if (originChanged) {
    pedalEpoch = powerTable->positionEpoch;
    pedals.reset();
  }
  // A Peloton cable can provide resistance alone alongside a standalone meter.
  // Only accepted serial power excludes that path. FTMS excludes every slot.
  const bool meterErg = source == PowerSource::Meter && rtConfig->getFTMSMode() == FitnessMachineControlPointProcedure::SetTargetPower && powerSample.value > 0 &&
                        now - powerSample.timestamp <= ERG_FEEDBACK_MAX_AGE_MS;
  const auto cadence = tablePowerMode || meterErg ? rtConfig->cad.getValueSample() : Measurement::ValueSample{};
  const uint32_t cadenceTime = millis();
  bool serialPower = false;
  if (tablePowerMode && ss2k->pelotonIsConnected) {
    const auto raw = rtConfig->rawBrakePower.getValueSample();
    serialPower = raw.source == PowerSource::Bike && static_cast<uint32_t>(millis()) - raw.timestamp < FlywheelTemperature::HOLD_MS;
  }
  if ((tablePowerMode || meterErg) && !cadence.simulate && !serialPower && !ftmsBikeConnected())
    pedals.observeCadence(cadenceTime, cadence.timestamp, cadence.value);
  else
    pedals.reset();

  _observeOffsetSettlement();
  _observePowerResponse();

  // Record requested high-power history before active seek amendments or
  // cadence pauses can bypass ordinary compute. Keep this independent of
  // seek bookkeeping: high requests also affect subsequent low targets.
  if (rtConfig->getFTMSMode() == FitnessMachineControlPointProcedure::SetTargetPower && rtConfig->watts.getTarget() > ErgControl::HIGH_GAIN_WATTS)
    hasHighPowerRequest = true;

  if (rtConfig->getFTMSMode() == FitnessMachineControlPointProcedure::SetTargetPower && rtConfig->cad.getValue() <= MIN_ERG_CADENCE) {
    if (rtConfig->watts.getTarget() != userConfig->getMinWatts()) {
      SS2K_LOG(ERG_MODE_LOG_TAG, "Cadence below ERG minimum; lowering target to %dw", userConfig->getMinWatts());
      pausedTargetWatts = rtConfig->watts.getTarget();
      rtConfig->watts.setTarget(userConfig->getMinWatts());
      mode     = Mode::MAINTAIN;
      ergTimer = millis();
    }
  } else if (pausedTargetWatts != 0 && rtConfig->getFTMSMode() == FitnessMachineControlPointProcedure::SetTargetPower && rtConfig->cad.getValue() > MIN_ERG_CADENCE) {
    SS2K_LOG(ERG_MODE_LOG_TAG, "Cadence above ERG minimum; restoring target to %dw", pausedTargetWatts);
    rtConfig->watts.setTarget(pausedTargetWatts);
    pausedTargetWatts = 0;
  }

  if (tableSeekPidSeedValid && (rtConfig->getFTMSMode() != FitnessMachineControlPointProcedure::SetTargetPower || rtConfig->watts.getTarget() != tableSeekTargetWatts)) {
    tableSeekPidSeedValid = false;
  }

  // Wait for the new source's first sample when switching in either direction.
  // The table republishes watts even when cadence packets stop.
  bool feedbackReady = tablePowerMode == (powerSample.source == PowerSource::Table);
  if (tablePowerMode) {
    feedbackReady = feedbackReady && powerTable->_hasBeenLoadedThisSession && cadenceTime - cadence.timestamp <= ERG_FEEDBACK_MAX_AGE_MS;
  }

  _updateTableConfidence();

  // Seek safety gets the first look at fresh power, followed by cadence
  // compensation and acquisition before ordinary feedback may run.
  if (!feedbackReady && isTableSeeking()) _stopTrustedTableSeek("table feedback unavailable", false, true);
  _handleTrustedTableSeek();
  _handleFeedbackWait();

  if (static_cast<int32_t>(static_cast<uint32_t>(millis()) - static_cast<uint32_t>(ergTimer)) >= 0) {
    if (mode != Mode::MAINTAIN && !isTableSeeking() && !feedbackWaiting) {
      SS2K_LOG(ERG_MODE_LOG_TAG, "ERG setpoint seek complete; resuming PID control");
      mode = Mode::MAINTAIN;
    }

    // reset the timer.
    ergTimer = millis() + ERG_MODE_DELAY;

    static unsigned long int saveFlagCooldown = 0;
    // Homing is already queued by the first uploaded row. Allow ten seconds
    // for the remaining rows before saving; runERG is paused during homing.
    if (powerTable->saveFlag) {
      if (saveFlagCooldown == 0) saveFlagCooldown = millis();
      if ((millis() - saveFlagCooldown) > 10000) {
        saveFlagCooldown = 0;
        if (powerTable->_save()) {
          powerTable->saveFlag = false;
        }
      }
    } else {
      saveFlagCooldown = 0;
    }
    // Load power table if not yet loaded this session
    if (!powerTable->_hasBeenLoadedThisSession) {
      powerTable->_manageSaveState();
    }

    // Always visit collection, including stops and pauses, so no partial window
    // survives substantial movement/acquisition or a switch to table-derived watts.
    powerTable->processPowerValue(powerBuffer, rtConfig->cad.getValue(), rtConfig->watts, collectionAllowed() && !ss2k->usePowerTableForPower());

    if (rtConfig->cad.getValue() > MIN_ERG_CADENCE / 2) {
      // Set Min and Max Stepper positions
      if (loopCounter > 50) {
        loopCounter = 0;
        powerTable->setStepperMinMax();
      }
    }

    if (ss2k->resetPowerTableFlag) {
      LittleFS.remove(POWER_TABLE_FILENAME);
      powerTable->reset();
      resetTableConfidence();
      userConfig->setHMin(INT32_MIN);
      userConfig->setHMax(INT32_MIN);
      spinBLEServer.spinDownFlag = 0;
      rtConfig->setHomed(false);
      userConfig->saveToLittleFS();
    }
    loopCounter++;
  }

  // Handle new power reports and changed targets as soon as they are visible.
  // computeErg() deduplicates sensor samples and target values, so this event
  // gate consumes each observation at most once. computeErg() also limits
  // correction frequency, independently of table housekeeping.
  const bool newPowerSample = prevWatts.getValueSample().timestamp != powerSample.timestamp;
  // Spin-up after a real stop: do not add resistance while the rider's cadence is still rising. Easing off is
  // still allowed. Riding without a stop of ERG_SPINUP_STOP_MS never arms this.
  const bool spinUpHold     = _spinUpHold(static_cast<uint32_t>(millis())) && powerSample.value < rtConfig->watts.getTarget();
  // After the hold, seek once at the settled cadence. Applied here, once no seek or feedback wait is active, so a
  // wait that ends (and records prevWatts) cannot erase it.
  if (spinUpSeekPending && !spinUpHold && !isTableSeeking() && !feedbackWaiting) {
    spinUpSeekPending = false;
    prevWatts.setTarget(0);
  }
  _recordCadenceHistory(spinUpHold);
  const bool targetChanged  = prevWatts.getTarget() != rtConfig->watts.getTarget();
  if (feedbackReady && !spinUpHold && rtConfig->cad.getValue() > MIN_ERG_CADENCE / 2 && (newPowerSample || targetChanged) &&
      rtConfig->getFTMSMode() == FitnessMachineControlPointProcedure::SetTargetPower &&
      (spinBLEClient.connectedPM || rtConfig->watts.getTarget() || rtConfig->watts.getSimulate()) && !isTableSeeking() && !feedbackWaiting) {
    computeErg();
  }

  if (tablePowerMode) {
    // A new homing origin or uploaded table invalidates both filters.
    static float previousPower = 0;
    if (originChanged) previousPower = 0;
    static uint32_t pTab4pwrTimer = now;
    const uint32_t elapsed = now - pTab4pwrTimer;
    if (elapsed > ERG_MODE_DELAY / 2) {
      pTab4pwrTimer = now;
      int referencePower = 0;
      int tablePower = 0;
      // Lookup watts using the Power Table.
      if (powerTable->_hasBeenLoadedThisSession) {
        tablePower = powerTable->lookupWatts(cadence.value, ss2k->getCurrentPosition(), &referencePower);
      } else {
        // only run _manageSaveState every 5 seconds
        static unsigned long int saveStateTimer = millis();
        if ((millis() - saveStateTimer) > 5000) {
          // load the power table, true to skip checks.
          powerTable->_manageSaveState(true);
          saveStateTimer = millis();
        }
      }
      // Without a fresh standalone meter, use uncorrected table watts as a heat proxy.
      // A held cadence cannot keep heating after its last real packet expires.
      const auto raw = rtConfig->rawBrakePower.getValueSample();
      const uint32_t heatTime = millis();
      if (raw.source == PowerSource::Meter && heatTime - raw.timestamp < FlywheelTemperature::HOLD_MS)
        flywheel.update(heatTime, raw.timestamp, raw.value);
      else
        flywheel.update(heatTime, cadence.timestamp, cadence.simulate ? 0 : referencePower);
      // Publish the same watts to ERG and apps. Heat uses brake work only, never crank acceleration.
      int watts;
      if (!pedals.active() || heatTime - cadence.timestamp > ERG_FEEDBACK_MAX_AGE_MS) {
        pedals.reset();
        watts = tablePower > 0 ? static_cast<int>((previousPower + tablePower) / 2) : 0;
        previousPower = tablePower > 0 ? (watts + previousPower) / 2 : 0;
      } else {
        watts = std::max(0, pedals.update(heatTime, cadence.timestamp, cadence.value, tablePower, elapsed));
        previousPower = tablePower;
      }
      rtConfig->watts.setValue(watts, PowerSource::Table);
    }
  }
}

// as a note, Trainer Road sends 50w target whenever the app is connected.
void ErgMode::computeErg() {
  int32_t result = RETURN_ERROR;

  // Without known travel limits, keep ERG above the configured minimum bike watts.
  // Once homed, moveStepper() clamps the commanded position to the known min/max step range instead.
  if (!rtConfig->getHomed() && rtConfig->watts.getTarget() < userConfig->getMinWatts()) {
    SS2K_LOG(ERG_MODE_LOG_TAG, "ERG target below minimum value while unhomed.");
    rtConfig->watts.setTarget(userConfig->getMinWatts());
  }

  // Target writes also update Measurement's general timestamp. Only a new
  // value sample or an actually different target permits another correction.
  const auto powerSample = rtConfig->watts.getValueSample();
  if ((this->prevWatts.getValueSample().timestamp == powerSample.timestamp && this->prevWatts.getTarget() == rtConfig->watts.getTarget()) || powerSample.value < 0 ||
      static_cast<uint32_t>(millis()) - powerSample.timestamp > ERG_FEEDBACK_MAX_AGE_MS) {
    SS2K_LOG(ERG_MODE_LOG_TAG, "Watts previously processed.");
    return;
  }

  const uint32_t now = millis();
  if (feedbackUpdateValid && prevWatts.getTarget() == rtConfig->watts.getTarget() && now - feedbackUpdatedAt < ERG_FEEDBACK_INTERVAL_MS) return;
  feedbackUpdatedAt   = now;
  feedbackUpdateValid = true;

#ifdef ERG_MODE_USE_POWER_TABLE
  const int target         = rtConfig->watts.getTarget();
  const int cadence        = rtConfig->cad.getValue();
  const bool targetChanged = this->prevWatts.getTarget() != target;
  const int targetDelta    = target - this->prevWatts.getTarget();
  // A high-power interval and its immediate recovery share the stricter
  // delayed-response guard. A target already amended by an active trusted
  // seek belongs to that seek when it hands off to feedback. Other requests
  // clear the prior transition context.
  const bool amendedTrustedSeek = boundedSeekTransition && target == tableSeekTargetWatts;
  if (targetChanged && !amendedTrustedSeek) {
    // Active seeks can accept high ramp amendments before prevWatts is
    // updated. Their following recovery still needs the high-source guards.
    highPowerTransition = target > ErgControl::HIGH_GAIN_WATTS || prevWatts.getTarget() > ErgControl::HIGH_GAIN_WATTS ||
                          (boundedSeekTransition && tableSeekHadHighTarget);
    boundedSeekTransition = false;
  }
  // Small ramp updates amend feed-forward without repeatedly correcting the
  // same held power report or restarting table acquisition.
  if (targetChanged && this->prevWatts.getTarget() > 0 && abs(targetDelta) < ERG_MODE_PID_WINDOW / 2 && cadence > MIN_ERG_CADENCE) {
    int32_t adjustment = 0;
    // A seek has already followed its accepted amendment. Do not replay that
    // feed-forward delta on handoff; feedback also covers sub-padding changes.
    if (!amendedTrustedSeek && rtConfig->getHomed() && _canSeekTableTarget(target, cadence)) {
      const int32_t before = _lookupSeekPosition(_brakeTarget(this->prevWatts.getTarget()), cadence);
      const int32_t after  = _lookupSeekPosition(_brakeTarget(target), cadence);
      if (before != RETURN_ERROR && after != RETURN_ERROR && (static_cast<int64_t>(after) - before) * targetDelta > 0) adjustment = after - before;
    }
    const int32_t base     = this->prevWatts.getValueSample().timestamp == powerSample.timestamp ? static_cast<int32_t>(rtConfig->getTargetIncline()) : _inSetpointState();
    const int64_t position = static_cast<int64_t>(base) + adjustment;
    _updateValues(static_cast<int32_t>(std::max(static_cast<int64_t>(rtConfig->getMinStep()), std::min(static_cast<int64_t>(rtConfig->getMaxStep()), position))));
    return;
  }
  if (targetChanged && abs(this->prevWatts.getTarget() - target) > ERG_MODE_PID_WINDOW) transitionTarget = target;
  if (targetChanged) tableCorrectionNeedsProgress = false;
  if (rtConfig->getHomed() && targetChanged && (abs(this->prevWatts.getTarget() - target) > ERG_MODE_PID_WINDOW || _canSeekTableTarget(target, cadence))) {
    result = _setPointChangeState();
  } else if (!tableCorrectionNeedsProgress && rtConfig->getHomed() && cadenceReference > MIN_ERG_CADENCE && abs(cadence - cadenceReference) >= ERG_TABLE_CADENCE_SEEK_RPM &&
             _canSeekTableTarget(target, cadence)) {
    // Preserve the correction already learned by feedback. A cadence change
    // needs the difference between two table positions, not a new absolute
    // position that discards the bike's current offset from the surface.
    const int32_t before = powerTable->lookup(target, cadenceReference);
    const int32_t after  = powerTable->lookup(_brakeTarget(target), cadence);
    if (before != RETURN_ERROR && after != RETURN_ERROR) {
      const int64_t position = static_cast<int64_t>(ss2k->getTargetPosition()) + after - before;
      const int error        = target - powerSample.value;
      if (position > rtConfig->getMinStep() && position < rtConfig->getMaxStep() &&
          (std::abs(error) <= ERG_MODE_PID_WINDOW || (position - ss2k->getCurrentPosition()) * error >= 0)) {
        mode   = position > ss2k->getCurrentPosition() ? Mode::INCREASING : Mode::DECREASING;
        result = static_cast<int32_t>(position);
        _startTrustedTableSeek(result);
      }
    }
  }
  if (targetChanged || result != RETURN_ERROR || cadenceReference == 0) cadenceReference = cadence;
#endif
#ifdef ERG_MODE_USE_PID
  // Setpoint unchanged
  if (result == INT32_MIN) {
    result = _inSetpointState();
  }
#endif

  // Avoid ERG Black hole
  if (rtConfig->cad.getValue() < MIN_ERG_CADENCE && rtConfig->getHomed()) {
    SS2K_LOG(ERG_MODE_LOG_TAG, "Cadence below ERG minimum");
    result = userConfig->getShiftStep() * SHIFTER_MIDDLE_POSITION;
  }
  _updateValues(result);
}

int32_t ErgMode::_setPointChangeState() {
  mode = (rtConfig->watts.getTarget() > rtConfig->watts.getValue()) ? Mode::INCREASING : Mode::DECREASING;

  const int currentCadence = rtConfig->cad.getValue();
  const int currentTarget  = rtConfig->watts.getTarget();

  if (_canSeekTableTarget(currentTarget, currentCadence)) {
    // In table mode seek the same surface that produces the reported watts.
    // Only independent power feedback warrants offsets or a partial approach.
    const bool tablePower = usingTablePower();
    // A constrained sparse curve still has uncertainty outside its measured
    // coverage. Approach the near side of the power window there and let
    // measured feedback finish the transition. Retain ordinary table seeks
    // when the cadence-curve estimate is unavailable.
    // A stepped-feedback recovery drop is sized at the cadence the rider will settle back to.
    const char* cadenceSource    = "current";
    const int seekCadence        = tablePower ? currentCadence : _dropSeekCadence(currentTarget, currentCadence, cadenceSource);
    const bool extrapolatedCurve = !tablePower && !_tableTargetIsWithinMeasuredBounds(currentTarget, seekCadence) &&
                                   ErgControl::constrainedTablePosition(powerTable->ptData, powerTable->referenceWatts(currentTarget), seekCadence) != RETURN_ERROR;
    const int seekWatts          = currentTarget + (extrapolatedCurve ? (mode == Mode::INCREASING ? -ERG_MODE_PID_WINDOW : ERG_MODE_PID_WINDOW) : 0);
    const int brakeTarget        = _brakeTarget(seekWatts, currentTarget - rtConfig->watts.getValue());
    int32_t tableResult          = brakeTarget == seekWatts || _tableTargetIsUsable(brakeTarget, seekCadence) ? _lookupSeekPosition(brakeTarget, seekCadence) : RETURN_ERROR;
    // Preserve the local feedback offset for a large step only when the
    // present power/cadence observation is quiet and the motor has stopped.
    if (!tablePower && tableResult != RETURN_ERROR && abs(currentTarget - prevWatts.getTarget()) > ERG_TABLE_CORRECTION_WATTS && !ss2k->stepperIsRunning &&
        currentCadence == prevCadence.getValue() && std::abs(responseTrend) < ErgControl::ERG_TRANSIENT_MIN_TREND_WPS &&
        std::abs(responsePreviousTrend) < ErgControl::ERG_TRANSIENT_MIN_TREND_WPS) {
      const int32_t measuredPosition = _lookupSeekPosition(rtConfig->watts.getValue(), currentCadence);
      if (measuredPosition != RETURN_ERROR) {
        const int64_t anchored = static_cast<int64_t>(tableResult) + ss2k->getCurrentPosition() - measuredPosition;
        // A high transition must not turn lagged power or an extrapolated
        // source estimate into an aggressive calibration offset. In recovery,
        // a measured low destination does not validate an unmeasured high
        // source. Either sign of an unsupported source offset can leave the
        // brake at the wrong recovery power, even when it shortens the move.
        const bool sampleSettled = static_cast<int32_t>(rtConfig->watts.getValueSample().timestamp - offsetSettledAt) >= static_cast<int32_t>(ERG_FEEDBACK_SETTLE_MS);
        const bool conservativeOffset = (anchored - tableResult) * (mode == Mode::INCREASING ? 1 : -1) <= 0;
        const bool sourceMeasured = _tableTargetIsWithinMeasuredBounds(rtConfig->watts.getValue(), currentCadence) &&
                                    ErgControl::hasLocalMeasuredPowerSupport(powerTable->ptData, powerTable->referenceWatts(rtConfig->watts.getValue()), currentCadence);
        const bool highTransition = highPowerTransition || currentTarget > ErgControl::HIGH_GAIN_WATTS;
        const bool offsetAllowed = !highTransition || (sourceMeasured && (!extrapolatedCurve || conservativeOffset || sampleSettled));
        if (offsetAllowed && anchored > rtConfig->getMinStep() && anchored < rtConfig->getMaxStep()) {
          tableResult = static_cast<int32_t>(anchored);
        }
      }
    }
    const bool insideTravel      = tableResult > rtConfig->getMinStep() && tableResult < rtConfig->getMaxStep();
    const bool movesTowardTarget = (mode == Mode::INCREASING && tableResult > ss2k->getCurrentPosition()) || (mode == Mode::DECREASING && tableResult < ss2k->getCurrentPosition());
    if (tableResult != RETURN_ERROR && tableResult >= 0 && insideTravel && movesTowardTarget) {
      if (seekCadence != currentCadence) {
        SS2K_LOG(ERG_MODE_LOG_TAG, "Recovery drop sized at %s cadence %drpm (rider now %drpm)", cadenceSource, seekCadence, currentCadence);
      }
      _startTrustedTableSeek(tableResult, seekCadence);
      return tableResult;
    }
    SS2K_LOG(ERG_MODE_LOG_TAG, "Trusted table result was unusable at %dw/%drpm; using conservative seek", currentTarget, currentCadence);
  }

  const int32_t relativeCorrection = _tableCorrection(rtConfig->watts.getValue(), currentTarget, currentCadence);
  if (relativeCorrection != RETURN_ERROR) {
    const int32_t moveLimit = static_cast<int32_t>(userConfig->getStepperSpeed() * ERG_MODE_DELAY / 1000.0);
    if (currentTarget > ErgControl::HIGH_GAIN_WATTS && std::abs(relativeCorrection - ss2k->getCurrentPosition()) >= moveLimit - 1) {
      // A speed-clipped estimate covers only part of this large request. Do
      // not wait for a fraction of the entire target jump after that partial
      // move; keep normal fresh-sample pacing and let feedback own the climb.
      SS2K_LOG(ERG_MODE_LOG_TAG, "Clipped high-power table estimate; using proportional transition");
      tableCorrectionNeedsProgress = true;
      return _inSetpointState();
    }
    _startFeedbackWait();
    return relativeCorrection;
  }

  // An absolute table seek needs a measured surface rather than a lone
  // learned cadence row that can produce an unverified distant position.
  if (!_tableHasSeekSupport()) return _inSetpointState();

  // It's better to undershoot increasing watts and overshoot decreasing watts, so lets set the lookup target to the nearest side of POWERTABLE_WATT_INCREMENT
  int adjustedWattTarget = (mode == Mode::INCREASING) ? currentTarget - ERG_MODE_PID_WINDOW : currentTarget + ERG_MODE_PID_WINDOW;
  int32_t tableResult = powerTable->lookup(_brakeTarget(adjustedWattTarget), (mode == Mode::INCREASING) ? currentCadence + POWERTABLE_CAD_INCREMENT : currentCadence - POWERTABLE_CAD_INCREMENT);

  // Sanity check - with homing enabled, we should never have a negative result. If we do, something went wrong.
  if (rtConfig->getHomed() && tableResult < 0) {
    SS2K_LOG(ERG_MODE_LOG_TAG, "PowerTable returned negative result with homing enabled. Using PID");
    tableResult = RETURN_ERROR;
  }

  // Test current watts against the table result. If We're already lower or higher than target, flag the result as a return error.
  if (tableResult != RETURN_ERROR) {
    if (mode == Mode::INCREASING && tableResult <= ss2k->getCurrentPosition()) {
      SS2K_LOG(ERG_MODE_LOG_TAG, "Table Result Failed increasing Test: %d", tableResult);
      tableResult = RETURN_ERROR;
    }
    if (mode == Mode::DECREASING && tableResult >= ss2k->getCurrentPosition()) {
      SS2K_LOG(ERG_MODE_LOG_TAG, "Table Result Failed decreasing Test: %d", tableResult);
      tableResult = RETURN_ERROR;
    }
  }

  // Handle return errors
  if (tableResult == RETURN_ERROR) {
    SS2K_LOG(ERG_MODE_LOG_TAG, "Lookup Error. Using PID");
    tableResult = _inSetpointState();
  } else if (tableResult != ss2k->getCurrentPosition()) {
    SS2K_LOG(ERG_MODE_LOG_TAG, "Adjusted setpoint returned: %dw %drpm PowerTable Result: %d", adjustedWattTarget, currentCadence, tableResult);
    _startFeedbackWait();
  }
  return tableResult;
}

void ErgMode::_startFeedbackWait() {
  tableCorrectionNeedsProgress = true;
  if (!isTableSeeking() && !feedbackWaiting) controlMinimum = controlMaximum = ss2k->getCurrentPosition();
  feedbackWaiting      = true;
  feedbackMotorSettled = false;
  feedbackTargetWatts  = rtConfig->watts.getTarget();
  feedbackStartWatts   = rtConfig->watts.getValue();
  feedbackIncreasing   = feedbackTargetWatts > rtConfig->watts.getValue();
  feedbackStartedAt    = millis();
  SS2K_LOG(ERG_MODE_LOG_TAG, "ERG feedback wait: %dw -> %dw; waiting for movement and power response", rtConfig->watts.getValue(), feedbackTargetWatts);
}

void ErgMode::_handleFeedbackWait() {
  if (!feedbackWaiting) return;

  const int target = rtConfig->watts.getTarget();
  if (abs(target - feedbackTargetWatts) <= ERG_MODE_PID_WINDOW) feedbackTargetWatts = target;

  // A different request must not inherit the old move's delay. Cadence-stop
  // handling above also gets priority over waiting for power to catch up.
  if (rtConfig->getFTMSMode() != FitnessMachineControlPointProcedure::SetTargetPower || rtConfig->watts.getTarget() != feedbackTargetWatts ||
      rtConfig->cad.getValue() <= MIN_ERG_CADENCE) {
    feedbackWaiting = false;
    mode            = Mode::MAINTAIN;
    ergTimer        = millis();
    return;
  }

  const auto sample  = rtConfig->watts.getValueSample();
  const uint32_t now = millis();  // Read after the snapshot to avoid unsigned age underflow.
  const bool fresh   = sample.value >= 0 && now - sample.timestamp <= ERG_FEEDBACK_MAX_AGE_MS;
  const char* reason = nullptr;
  bool timedOut      = false;
  if (fresh && ErgControl::tableSeekExceededPowerLimit(feedbackTargetWatts, sample.value, feedbackIncreasing)) {
    reason = "power crossed safety limit";
  } else if (now - feedbackStartedAt >= ERG_TABLE_MOVE_TIMEOUT_MS + ERG_FEEDBACK_TIMEOUT_MS) {
    reason   = "overall timeout";
    timedOut = true;
  } else if (ss2k->stepperIsRunning || ss2k->getCurrentPosition() != ss2k->getTargetPosition()) {
    feedbackMotorSettled = false;
    if (now - feedbackStartedAt < ERG_TABLE_MOVE_TIMEOUT_MS) return;
    reason   = "movement timeout";
    timedOut = true;
  } else {
    if (!feedbackMotorSettled) {
      feedbackMotorSettled = true;
      feedbackSettledAt    = now;
      SS2K_LOG(ERG_MODE_LOG_TAG, "ERG motor settled; waiting %ums for power feedback", static_cast<unsigned>(ERG_FEEDBACK_SETTLE_MS));
    }
    // During a power reduction, a fresh post-move report that rises well
    // beyond both the starting watts and target is already evidence that the
    // first retreat was insufficient. Do not hold that severe overshoot for
    // the full acquisition window before permitting another bounded move.
    if (!feedbackIncreasing && feedbackEarlyRetreatTarget != feedbackTargetWatts && fresh && static_cast<int32_t>(sample.timestamp - feedbackSettledAt) > 0 &&
        sample.value > feedbackStartWatts + ERG_FEEDBACK_WORSENING_WATTS && sample.value > feedbackTargetWatts + ERG_FEEDBACK_HIGH_OVERSHOOT_WATTS) {
      reason                     = "power rose after reduction";
      feedbackEarlyRetreatTarget = feedbackTargetWatts;
    } else {
      // Newly delivered reports can still describe the brake before the move.
      // Require a value sample taken after the complete acquisition interval;
      // target/config writes must not count as new power feedback.
      if (fresh && static_cast<int32_t>(sample.timestamp - feedbackSettledAt) >= static_cast<int32_t>(ERG_FEEDBACK_SETTLE_MS)) {
        const int response        = feedbackIncreasing ? sample.value - feedbackStartWatts : feedbackStartWatts - sample.value;
        const int minimumResponse = std::max(ERG_FEEDBACK_MIN_RESPONSE_WATTS, std::abs(feedbackTargetWatts - feedbackStartWatts) / ERG_FEEDBACK_RESPONSE_DIVISOR);
        if (response < minimumResponse && std::abs(sample.value - feedbackTargetWatts) > ERG_MODE_PID_WINDOW && now - feedbackSettledAt < ERG_FEEDBACK_TIMEOUT_MS) return;
        // A report that is still moving strongly toward the request is not a
        // settled residual. Let that response finish before adding another
        // table-sized correction, bounded by the normal feedback deadline.
        if ((feedbackTargetWatts - sample.value) * responseTrend > 0 && std::abs(responseTrend) >= 2.0 && now - feedbackSettledAt < ERG_FEEDBACK_TIMEOUT_MS) return;
        tableCorrectionNeedsProgress = response < minimumResponse;
        // A completed acquisition starts a new feedback trend history.
        responsePreviousTrend = 0;
        reason                = tableCorrectionNeedsProgress ? "insufficient power response; using proportional recovery" : "power acquisition complete";
      } else if (now - feedbackSettledAt >= ERG_FEEDBACK_TIMEOUT_MS) {
        reason   = "power feedback timeout";
        timedOut = true;
      } else {
        return;
      }
    }
  }

  feedbackWaiting = false;
  // The acquired watts already include this cadence; do not compensate twice.
  cadenceReference = rtConfig->cad.getValue();
  mode             = Mode::MAINTAIN;
  // A timeout must not turn stale power into another corrective move. Wait
  // for the next sample (or a new target) through normal ERG deduplication.
  if (timedOut) prevWatts = rtConfig->watts;
  ergTimer = now;
  SS2K_LOG(ERG_MODE_LOG_TAG, "ERG feedback wait ended (%s): %dw, target %dw", reason, sample.value, feedbackTargetWatts);
}

bool ErgMode::_positionPredictionIsAccurate(int watts, int cadence, int32_t actualPosition) {
  if (watts <= 0 || cadence <= 0) return false;
  const int32_t lowPosition  = powerTable->lookup(std::max(0, watts - ERG_MODE_PID_WINDOW), cadence);
  const int32_t highPosition = powerTable->lookup(watts + ERG_MODE_PID_WINDOW, cadence);
  if (lowPosition == RETURN_ERROR || highPosition == RETURN_ERROR) return false;
  return ErgControl::positionMatchesPowerWindow(actualPosition, lowPosition, highPosition, ERG_TABLE_POSITION_PADDING_STEPS);
}

bool ErgMode::_tableTargetIsWithinMeasuredBounds(int watts, int cadence) const {
  return ErgControl::recordedTableBounds(powerTable->ptData).contains(powerTable->referenceWatts(watts), cadence);
}

bool ErgMode::_tableTargetIsUsable(int watts, int cadence) const {
  // Forward lookup already interpolates sparse rows at equal torque and
  // extrapolates from their measured end segments. Its useful domain is not
  // the rectangle of recorded watt/cadence bins. Require an increasing local
  // surface and physical travel instead of a measured-bin boundary.
  if (watts <= 0 || cadence <= MIN_ERG_CADENCE) return false;
  const int32_t low      = powerTable->lookup(std::max(0, watts - ERG_MODE_PID_WINDOW), cadence);
  const int32_t position = powerTable->lookup(watts, cadence);
  const int32_t high     = powerTable->lookup(watts + ERG_MODE_PID_WINDOW, cadence);
  return low != RETURN_ERROR && high != RETURN_ERROR && position != RETURN_ERROR && low < position && position < high && position > rtConfig->getMinStep() &&
         position < rtConfig->getMaxStep();
}

bool ErgMode::_tableHasSeekSupport() const {
  if (powerTable->hasErgSeekSupport()) return true;
  // Overlapping measured row pairs can constrain a sparse surface before it
  // has two complete rows.
  return ErgControl::constrainedTablePosition(powerTable->ptData, powerTable->referenceWatts(rtConfig->watts.getTarget()), rtConfig->cad.getValue()) != RETURN_ERROR;
}

// Keep the setpoint and all crossing limits in pedal watts. A rising rider
// can accelerate appreciably before a 1 Hz sensor reports the next revolution.
// During the first two seconds of a large upward seek, leave up to a quarter
// of the requested increase for the next reports. Never stack the two cuts.
int ErgMode::_brakeTarget(int watts, int rise) const {
  const int predicted = pedals.brakeTarget(watts, POWERTABLE_WATT_INCREMENT);
  if (rise <= 2 * ERG_TABLE_CORRECTION_WATTS || !pedals.accelerating() || watts <= 0 || watts > MAX_ESTIMATED_POWER_WATTS) return predicted;
  // A lone RPM tick before the interval can be rounding. Once the move is
  // under way, also accept a rise from its starting cadence.
  if (predicted == watts && (!isTableSeeking() || rtConfig->cad.getValue() <= tableSeekStartCadence)) return watts;
  const int reserve = std::min(ERG_TABLE_CORRECTION_WATTS, std::min(rise / 4, watts / 8));
  return std::min(predicted, watts - reserve);
}

int32_t ErgMode::_lookupSeekPosition(int watts, int cadence) const {
  if (usingTablePower()) return powerTable->lookup(watts, cadence);
  const int32_t constrained = ErgControl::constrainedTablePosition(powerTable->ptData, powerTable->referenceWatts(watts), cadence);
  const int32_t original    = powerTable->lookup(watts, cadence);
  if (constrained == RETURN_ERROR) return original;
  if (original == RETURN_ERROR) return constrained;
  return static_cast<int32_t>(std::round(original + ERG_TABLE_CURVE_BLEND * (static_cast<double>(constrained) - original)));
}

bool ErgMode::_canSeekTableTarget(int watts, int cadence) const {
  return (usingTablePower() || tableConfidence.trusted()) && _tableHasSeekSupport() && _tableTargetIsUsable(watts, cadence);
}

void ErgMode::_scoreTable(int watts, int cadence, bool accurate) {
  // A settled table-derived seek cannot validate the table that produced it.
  if (usingTablePower()) return;
  const bool changed = tableConfidence.update(accurate);
  if (changed) {
    SS2K_LOG(ERG_MODE_LOG_TAG, "Power table is now %s after evidence at %dw/%drpm (confidence %u)", tableConfidence.trusted() ? "trusted" : "untrusted", watts, cadence,
             tableConfidence.score());
  }
}

// Observe movement independently of confidence scoring: a target change can
// cancel a seek/acquisition wait and use an offset in this same runERG call.
// Reusing confidenceSettledAt would miss movement while that scoring is paused.
void ErgMode::_observeOffsetSettlement() {
  const int32_t position = ss2k->getCurrentPosition();
  const int cadence = rtConfig->cad.getValue();
  if (ss2k->stepperIsRunning || abs(position - ss2k->getTargetPosition()) > ERG_TABLE_SETTLED_POSITION_STEPS ||
      abs(position - offsetPosition) > ERG_TABLE_SETTLED_POSITION_STEPS || abs(cadence - offsetCadence) > ERG_TABLE_STABLE_CADENCE_DELTA) {
    offsetSettledAt = millis();
  }
  offsetPosition = position;
  offsetCadence = cadence;
}

void ErgMode::_updateTableConfidence() {
  if (!rtConfig->getHomed()) {
    if (confidenceWasHomed) resetTableConfidence();
    confidenceWasHomed = false;
    return;
  }
  confidenceWasHomed = true;

  // A table seek has its own settling gate. Scoring its in-flight readings
  // here would mistake motor travel and power-meter latency for table error.
  if (isTableSeeking() || rtConfig->getFTMSMode() != FitnessMachineControlPointProcedure::SetTargetPower || !spinBLEClient.connectedPM || rtConfig->watts.getSimulate() ||
      ss2k->usePowerTableForPower() || feedbackWaiting) {
    return;
  }

  const auto sample = rtConfig->watts.getValueSample();
  if (sample.source == PowerSource::Table) return;
  const uint32_t now     = millis();
  const int cadence      = rtConfig->cad.getValue();
  const int32_t position = ss2k->getCurrentPosition();
  if (ss2k->stepperIsRunning || abs(position - confidencePosition) > ERG_TABLE_SETTLED_POSITION_STEPS || abs(cadence - confidenceCadence) > ERG_TABLE_STABLE_CADENCE_DELTA)
    confidenceSettledAt = now;
  confidencePosition                 = position;
  const unsigned long wattsTimestamp = sample.timestamp;
  if (wattsTimestamp == confidenceWattsTimestamp) return;
  confidenceWattsTimestamp = wattsTimestamp;

  const bool cadenceStable = confidenceCadence > 0 && abs(cadence - confidenceCadence) <= ERG_TABLE_STABLE_CADENCE_DELTA;
  confidenceCadence        = cadence;
  if (!cadenceStable || ss2k->stepperIsRunning || abs(ss2k->getCurrentPosition() - ss2k->getTargetPosition()) > ERG_TABLE_SETTLED_POSITION_STEPS) return;

  const int watts = sample.value;
  if (now - sample.timestamp > ERG_FEEDBACK_MAX_AGE_MS || !_tableHasSeekSupport() || !_tableTargetIsUsable(watts, cadence)) return;

  // This runs before processPowerValue(), so the sample cannot certify a
  // table value that was just adjusted using that same observation.
  const bool accurate = _positionPredictionIsAccurate(watts, cadence, position);
  // Positive evidence can accumulate during small maintenance moves. A miss
  // must describe a stationary brake after the meter's acquisition window;
  // delayed power after a move is not evidence that calibration is wrong.
  if (accurate || static_cast<int32_t>(sample.timestamp - confidenceSettledAt) >= static_cast<int32_t>(ERG_FEEDBACK_SETTLE_MS)) {
    _scoreTable(watts, cadence, accurate);
  }
}

unsigned long ErgMode::_trustedTableMoveDeadline(int32_t position) const {
  const unsigned long speed         = std::max(1, userConfig->getStepperSpeed());
  const unsigned long distance      = static_cast<unsigned long>(abs(position - ss2k->getCurrentPosition()));
  const unsigned long estimatedMove = std::min(static_cast<unsigned long>(ERG_TABLE_MOVE_TIMEOUT_MS), distance * 2000UL / speed);
  return millis() + estimatedMove + ERG_TABLE_SETTLE_TIMEOUT_MS;
}

void ErgMode::_startTrustedTableSeek(int32_t position, int seekCadence) {
  boundedSeekTransition        = true;
  rapidSeekResponse            = false;
  tableCorrectionNeedsProgress = true;
  if (!isTableSeeking() && !feedbackWaiting) controlMinimum = controlMaximum = ss2k->getCurrentPosition();
  _trackControlMove(position);
  tableSeekState             = TableSeekState::MOVING;
  tableSeekTargetWatts       = rtConfig->watts.getTarget();
  tableSeekHadHighTarget     = tableSeekTargetWatts > ErgControl::HIGH_GAIN_WATTS;
  tableSeekCadence           = seekCadence > 0 ? seekCadence : rtConfig->cad.getValue();
  tableSeekDropCadence       = tableSeekCadence != rtConfig->cad.getValue();
  tableSeekDropDirection     = tableSeekCadence < rtConfig->cad.getValue() ? -1 : 1;
  tableSeekPosition          = position;
  tableSeekLastWatts         = INT32_MIN;
  tableSeekStableMatches     = 0;
  tableSeekStableMisses      = 0;
  tableSeekWattsTimestamp    = rtConfig->watts.getValueSample().timestamp;
  tableSeekDeadline          = _trustedTableMoveDeadline(position);
  tableSeekPidSeedValid      = false;
  tableSeekStartedAt         = millis();
  tableSeekFirstArrivalValid = false;
  tableSeekStartWatts        = rtConfig->watts.getValue();
  tableSeekStartCadence      = rtConfig->cad.getValue();
  const int brakeTarget      = _brakeTarget(tableSeekTargetWatts, tableSeekTargetWatts - tableSeekStartWatts);
  const int32_t base         = _lookupSeekPosition(brakeTarget, tableSeekCadence);
  tableSeekReduction         = tableSeekTargetWatts - brakeTarget;
  tableSeekOffset            = base == RETURN_ERROR ? 0 : position - base;
  feedbackWaiting            = false;
  SS2K_LOG(ERG_MODE_LOG_TAG, "Trusted table seek%s: %dw/%drpm directly to %d", _tableTargetIsWithinMeasuredBounds(tableSeekTargetWatts, tableSeekCadence) ? "" : " (extrapolated)",
           tableSeekTargetWatts, tableSeekCadence, position);
}

void ErgMode::_stopTrustedTableSeek(const char* reason, bool seedPidFromTable, bool acquireFeedback) {
  if (!isTableSeeking()) return;
  const auto sample = rtConfig->watts.getValueSample();
  // A stationary, near-target seek can return directly to bounded feedback.
  // Preserve acquisition for stale reports and larger unresolved errors.
  if (acquireFeedback && tableSeekState == TableSeekState::SETTLING && static_cast<uint32_t>(millis()) - sample.timestamp <= ERG_FEEDBACK_MAX_AGE_MS &&
      abs(sample.value - tableSeekTargetWatts) <= 2 * ERG_MODE_PID_WINDOW) {
    acquireFeedback = false;
  }
  SS2K_LOG(ERG_MODE_LOG_TAG, "Trusted table seek ended (%s); %s", reason, acquireFeedback ? "acquiring pending movement feedback" : "resuming PID");
  // Leaving a seek during movement or power acquisition is not an observation
  // of the completed move. Preserve the pending acquisition before permitting
  // another correction from lagged watts.
  if (acquireFeedback) {
    const uint32_t arrivedAt = tableSeekArrivedAt;
    _startFeedbackWait();
    feedbackMotorSettled = tableSeekState == TableSeekState::SETTLING;
    feedbackSettledAt    = arrivedAt;
  }
  tableSeekPidSeedValid    = seedPidFromTable;
  tableSeekPidSeedPosition = tableSeekPosition;
  tableSeekState           = TableSeekState::INACTIVE;
  tableSeekDropCadence     = false;
  tableSeekStableMatches   = 0;
  tableSeekStableMisses    = 0;
  tableSeekLastWatts       = INT32_MIN;
  mode                     = Mode::MAINTAIN;
  feedbackWaiting          = acquireFeedback;
  cadenceReference         = tableSeekCadence;
  confidenceSettledAt      = millis();
  ergTimer                 = millis();
}

void ErgMode::_handleTrustedTableSeek() {
  if (!isTableSeeking()) return;
  if (!rtConfig->getHomed() || rtConfig->getFTMSMode() != FitnessMachineControlPointProcedure::SetTargetPower) {
    _stopTrustedTableSeek("ERG or homing state changed");
    return;
  }
  const int target         = rtConfig->watts.getTarget();
  const bool targetAmended = target != tableSeekTargetWatts;
  if (abs(target - tableSeekTargetWatts) > ERG_MODE_PID_WINDOW) {
    _stopTrustedTableSeek("setpoint changed");
    return;
  }
  tableSeekTargetWatts = target;
  tableSeekHadHighTarget = tableSeekHadHighTarget || target > ErgControl::HIGH_GAIN_WATTS;

  const int cadence = rtConfig->cad.getValue();
  if (cadence <= MIN_ERG_CADENCE) {
    _stopTrustedTableSeek("cadence below ERG minimum");
    return;
  }
  const auto powerSample = rtConfig->watts.getValueSample();
  if (static_cast<uint32_t>(millis()) - powerSample.timestamp > ERG_FEEDBACK_MAX_AGE_MS) {
    _stopTrustedTableSeek("power feedback became stale", false, true);
    return;
  }
  // Cadence jitter must never keep restarting a seek's entire deadline.
  if (static_cast<uint32_t>(millis()) - tableSeekStartedAt >= ERG_TABLE_MOVE_TIMEOUT_MS) {
    _stopTrustedTableSeek("overall seek timeout", false, true);
    return;
  }

  // A confirmed safety crossing takes priority over another cadence command.
  // It must be able to hand off immediately for a corrective move.
  const int watts = powerSample.value;
  if (ErgControl::tableSeekExceededPowerLimit(tableSeekTargetWatts, watts, mode == Mode::INCREASING)) {
    _stopTrustedTableSeek(mode == Mode::INCREASING ? "power exceeded high-side safety limit" : "power exceeded low-side safety limit", true);
    return;
  }

  // Smoothed table watts keep rising or falling after the motor stops.
  // Projecting that lag as meter acceleration cancels a correct seek.
  const bool tablePower       = usingTablePower();
  const double sustainedTrend = !tablePower && responseTrend * responsePreviousTrend > 0 ? responseTrend : 0;
  if ((mode == Mode::INCREASING && watts >= tableSeekTargetWatts - ErgControl::ERG_TRANSIENT_APPROACH_WATTS && sustainedTrend >= ErgControl::ERG_TRANSIENT_MIN_TREND_WPS &&
       watts + sustainedTrend * ErgControl::ERG_TRANSIENT_BRAKING_SECONDS > tableSeekTargetWatts + ERG_MODE_PID_WINDOW) ||
      (mode == Mode::DECREASING && watts <= tableSeekTargetWatts + ErgControl::ERG_TRANSIENT_APPROACH_WATTS && sustainedTrend <= -ErgControl::ERG_TRANSIENT_MIN_TREND_WPS &&
       watts + sustainedTrend * ErgControl::ERG_TRANSIENT_BRAKING_SECONDS < tableSeekTargetWatts - ERG_MODE_PID_WINDOW)) {
    _stopTrustedTableSeek("power trend crossed target", false);
    return;
  }

  // Recalculate the feed-forward position as cadence changes. Changes inside
  // the deadband accumulate against the last followed cadence, so jitter does
  // not move the motor while a slow drift is still followed. Power measured
  // while the motor is moving can lag the new cadence and position; it must
  // not turn a valid feed-forward adjustment into a PID handoff.
  // A drop sized at the held cadence does not follow the rider's cadence while it moves toward the held cadence
  // (down from a fast effort, or up from a low-cadence climb); once it gets there the seek follows cadence as usual.
  if (tableSeekDropCadence && (targetAmended || cadence * tableSeekDropDirection >= tableSeekCadence * tableSeekDropDirection)) tableSeekDropCadence = false;
  const int rise             = pedals.withinLookahead(tableSeekStartedAt) ? tableSeekTargetWatts - tableSeekStartWatts : 0;
  const int brakeTarget      = _brakeTarget(tableSeekTargetWatts, rise);
  const int reduction        = tableSeekTargetWatts - brakeTarget;
  const bool forecastChanged = abs(reduction - tableSeekReduction) >= 4 || (tableSeekReduction && !reduction);
  if (!tableSeekDropCadence && (targetAmended || forecastChanged || abs(cadence - tableSeekCadence) >= ERG_CADENCE_FOLLOW_DEADBAND_RPM)) {
    if (!_canSeekTableTarget(tableSeekTargetWatts, cadence) || (reduction && !_tableTargetIsUsable(brakeTarget, cadence))) {
      _stopTrustedTableSeek("cadence lookup is no longer usable", true, true);
      return;
    }
    const int32_t lookupPosition   = _lookupSeekPosition(brakeTarget, cadence);
    const int64_t adjustedPosition = static_cast<int64_t>(lookupPosition) + tableSeekOffset;
    int32_t cadencePosition        = adjustedPosition > rtConfig->getMinStep() && adjustedPosition < rtConfig->getMaxStep() ? static_cast<int32_t>(adjustedPosition) : RETURN_ERROR;
    double cadenceSlope;
    if (!tablePower && !targetAmended && !forecastChanged && ErgControl::measuredCadenceSlope(powerTable->ptData, powerTable->referenceWatts(brakeTarget), cadence, cadenceSlope)) {
      const double position = tableSeekPosition + cadenceSlope * (cadence - tableSeekCadence);
      if (position > rtConfig->getMinStep() && position < rtConfig->getMaxStep()) cadencePosition = static_cast<int32_t>(std::round(position));
    }
    if (lookupPosition == RETURN_ERROR || cadencePosition == RETURN_ERROR) {
      _stopTrustedTableSeek("cadence lookup failed", false, true);
      return;
    }
    const bool followsCadenceDirection =
        targetAmended || (forecastChanged && cadence == tableSeekCadence) || (cadence > tableSeekCadence && cadencePosition <= tableSeekPosition) ||
        (cadence < tableSeekCadence && cadencePosition >= tableSeekPosition);
    tableSeekCadence = cadence;
    tableSeekReduction = reduction;
    // More cadence needs less brake position at a fixed watt target. Sparse
    // edge extrapolation can violate that physical relationship; ignore those
    // feed-forward updates and let measured power feedback correct the seek.
    if (followsCadenceDirection && abs(cadencePosition - tableSeekPosition) > ERG_TABLE_POSITION_PADDING_STEPS) {
      tableSeekPosition      = cadencePosition;
      tableSeekState         = TableSeekState::MOVING;
      tableSeekStableMatches = 0;
      tableSeekStableMisses  = 0;
      tableSeekLastWatts     = INT32_MIN;
      tableSeekDeadline      = _trustedTableMoveDeadline(cadencePosition);
      rtConfig->setTargetIncline(cadencePosition);
      _trackControlMove(cadencePosition);
      SS2K_LOG(ERG_MODE_LOG_TAG, "Trusted table seek followed cadence to %drpm, position %d%s", cadence, cadencePosition,
               _tableTargetIsWithinMeasuredBounds(tableSeekTargetWatts, cadence) ? "" : " (edge extrapolation)");
    }
  }

  const int startingError  = tableSeekTargetWatts - tableSeekStartWatts;
  const int remainingError = tableSeekTargetWatts - watts;
  const int progress       = abs(startingError) - abs(remainingError);
  double responseCadenceSlope;
  // Cadence retargeting can repeatedly restart settling. Once the original
  // move has produced a response, let normal feedback finish the correction
  // if it has a measured cadence slope to continue that compensation.
  if (!tablePower && cadence != tableSeekStartCadence && tableSeekFirstArrivalValid &&
      static_cast<int32_t>(powerSample.timestamp - tableSeekFirstArrivedAt) >= static_cast<int32_t>(ERG_FEEDBACK_SETTLE_MS) &&
      progress >= std::max(ERG_FEEDBACK_MIN_RESPONSE_WATTS, abs(startingError) / ERG_FEEDBACK_RESPONSE_DIVISOR) && abs(remainingError) > ERG_MODE_PID_WINDOW &&
      ErgControl::approachingError(remainingError, responseTrend) != 0 && ErgControl::measuredCadenceSlope(powerTable->ptData, powerTable->referenceWatts(target), cadence, responseCadenceSlope)) {
    _stopTrustedTableSeek("initial table response acquired");
    return;
  }

  const unsigned long now = millis();
  if (tableSeekState == TableSeekState::MOVING) {
    if (static_cast<long>(now - tableSeekDeadline) >= 0) {
      _stopTrustedTableSeek("motor movement timed out", false, true);
      return;
    }
    if (ss2k->stepperIsRunning || abs(ss2k->getCurrentPosition() - tableSeekPosition) > ERG_TABLE_SETTLED_POSITION_STEPS) return;

    tableSeekState     = TableSeekState::SETTLING;
    tableSeekArrivedAt = now;
    if (!tableSeekFirstArrivalValid) {
      tableSeekFirstArrivalValid = true;
      tableSeekFirstArrivedAt    = now;
    }
    tableSeekStableMatches  = 0;
    tableSeekStableMisses   = 0;
    tableSeekLastWatts      = INT32_MIN;
    tableSeekWattsTimestamp = powerSample.timestamp;
    tableSeekDeadline       = now + ERG_TABLE_SETTLE_TIMEOUT_MS;
    SS2K_LOG(ERG_MODE_LOG_TAG, "Trusted table seek reached position %d; waiting for stable power", tableSeekPosition);
    return;
  }

  if (static_cast<long>(now - tableSeekDeadline) >= 0) {
    // Expiring a timer is not a settled observation of table accuracy.
    _stopTrustedTableSeek("power settling timed out", false, true);
    return;
  }

  // A temporarily lighter brake can look stable while the acceleration
  // estimate is fading. Let the next crank report finish the table move.
  // Independent pedals can already confirm the actual setpoint.
  if (tablePower && tableSeekReduction) return;

  const unsigned long wattsTimestamp = powerSample.timestamp;
  if (wattsTimestamp == tableSeekWattsTimestamp) return;
  tableSeekWattsTimestamp = wattsTimestamp;

  const bool stable  = tableSeekLastWatts != INT32_MIN && abs(watts - tableSeekLastWatts) <= ERG_TABLE_STABLE_WATTS_DELTA;
  tableSeekLastWatts = watts;
  if (!stable) {
    tableSeekStableMatches = 0;
    tableSeekStableMisses  = 0;
    return;
  }

  const bool accurate = abs(watts - tableSeekTargetWatts) <= ERG_MODE_PID_WINDOW && _positionPredictionIsAccurate(watts, cadence, ss2k->getCurrentPosition());
  if (accurate) {
    ++tableSeekStableMatches;
    tableSeekStableMisses = 0;
  } else {
    ++tableSeekStableMisses;
    tableSeekStableMatches = 0;
  }

  if (tableSeekStableMatches >= ERG_TABLE_STABLE_READINGS) {
    _scoreTable(tableSeekTargetWatts, tableSeekCadence, true);
    _stopTrustedTableSeek("power stabilized inside prediction window");
  } else if (tableSeekStableMisses >= ERG_TABLE_STABLE_READINGS) {
    _scoreTable(tableSeekTargetWatts, tableSeekCadence, false);
    _stopTrustedTableSeek("power stabilized outside prediction window");
  }
}

// Limit the combined feedback and cadence move to the near edge of the
// seek's power window. Keep the original offset and follow the current RPM.
// A moving boundary can shorten a retreat, never reverse or enlarge it.
float ErgMode::_limitSeekRetreat(float proposed, int cadence) const {
  const float current   = ss2k->getCurrentPosition();
  const bool increasing = tableSeekTargetWatts > tableSeekStartWatts;
  if (increasing ? proposed >= current : proposed <= current) return proposed;
  if (!_canSeekTableTarget(tableSeekTargetWatts, cadence)) return proposed;

  const int edgeWatts = tableSeekTargetWatts + (increasing ? -ERG_MODE_PID_WINDOW : ERG_MODE_PID_WINDOW);
  const int32_t edge  = _lookupSeekPosition(edgeWatts, cadence);
  const int64_t limit = static_cast<int64_t>(edge) + tableSeekOffset;
  if (edge == RETURN_ERROR || limit <= rtConfig->getMinStep() || limit >= rtConfig->getMaxStep()) return proposed;
  const float boundary = static_cast<float>(limit);
  return increasing ? std::max(proposed, std::min(current, boundary)) : std::min(proposed, std::max(current, boundary));
}

// Incremental position feedback, with gain scheduling and power-trend braking.
int32_t ErgMode::_inSetpointState() {
  const int watts         = rtConfig->watts.getValue();
  const int target        = rtConfig->watts.getTarget();
  const int measuredError = target - watts;
  int error               = ErgControl::approachingError(measuredError, responseTrend);

  const double sustainedTrend = responseTrend * responsePreviousTrend > 0 ? responseTrend : 0;
  if (abs(measuredError) <= ERG_MODE_PID_WINDOW && std::abs(responseTrend) < 2.0) {
    transitionTarget             = INT32_MIN;
    boundedSeekTransition       = false;
    if (target <= ErgControl::HIGH_GAIN_WATTS) highPowerTransition = false;
    tableCorrectionNeedsProgress = false;
  }
  if (_steppedHold(measuredError)) return static_cast<int32_t>(rtConfig->getTargetIncline());

  // A safety crossing can hand off before the motor arrives. Never extend
  // the guard by following subsequent changes of cadence.
  const int seekDelta         = target - tableSeekStartWatts;
  const uint32_t responseFrom = tableSeekFirstArrivalValid ? tableSeekFirstArrivedAt : tableSeekStartedAt;
  const bool acquiringSeek    = boundedSeekTransition && target == tableSeekTargetWatts && !highPowerTransition && !tableSeekHadHighTarget &&
                                (!usingTablePower() || pedals.active()) && rtConfig->getHomed() && abs(seekDelta) > ERG_TABLE_CORRECTION_WATTS &&
                                static_cast<uint32_t>(millis()) - responseFrom < ERG_FEEDBACK_TIMEOUT_MS;
  if (!acquiringSeek) rapidSeekResponse = false;
  if ((tableCorrectionNeedsProgress || transitionTarget == target) && (measuredError * sustainedTrend <= 0 || abs(measuredError) <= ErgControl::ERG_TRANSIENT_APPROACH_WATTS) &&
      std::abs(sustainedTrend) >= ErgControl::ERG_TRANSIENT_MIN_TREND_WPS) {
    const int projectedError = measuredError - static_cast<int>(std::round(sustainedTrend * ErgControl::ERG_TRANSIENT_BRAKING_SECONDS));
    // A forecast beyond the entire approach window on the far side of
    // the target can be delayed flywheel acceleration. Bound this and the
    // next few corrections together, including when the meter catches up.
    if (acquiringSeek && projectedError * seekDelta < 0 && abs(projectedError) > ErgControl::ERG_TRANSIENT_APPROACH_WATTS) rapidSeekResponse = true;
    // Retain the existing high-power divergence and recovery rules. During
    // a rapid crossing the forecast may reverse, but never enlarge, the error.
    error = projectedError;
    if (target > ErgControl::HIGH_GAIN_WATTS && measuredError * sustainedTrend < 0) {
      const double sensitivity = ErgControl::sanitizeSensitivity(userConfig->getERGSensitivity());
      const double predictionScale = std::min(1.0, ERG_SENSITIVITY / sensitivity);
      const int predictionLimit = std::max(abs(measuredError), static_cast<int>(std::round(std::abs(projectedError) * predictionScale)));
      error = std::max(-predictionLimit, std::min(predictionLimit, projectedError));
    } else if (rapidSeekResponse || highPowerTransition || target > ErgControl::HIGH_GAIN_WATTS) {
      error = std::max(-abs(measuredError), std::min(abs(measuredError), projectedError));
    } else if (hasHighPowerRequest && boundedSeekTransition) {
      const double sensitivity = ErgControl::sanitizeSensitivity(userConfig->getERGSensitivity());
      const double predictionScale = std::min(1.0, ERG_SENSITIVITY / sensitivity);
      const int predictionLimit = std::max(abs(measuredError), static_cast<int>(std::round(std::abs(projectedError) * predictionScale)));
      error = std::max(-predictionLimit, std::min(predictionLimit, projectedError));
    }
  }

  // A table move must earn another acquisition pause by producing a meaningful
  // power response. After a miss, use fresh-sample proportional control until
  // power settles back inside the target window (or a new target is requested).
  // A single report beyond the limit is usually a pedaling disturbance (standing, shifting position) that has
  // already passed by the next report, so the previous fresh report must agree.
  const int previousError = target - responsePreviousWatts;
  if (!tableCorrectionNeedsProgress && abs(measuredError) > ERG_TABLE_CORRECTION_WATTS && abs(error) > ERG_TABLE_CORRECTION_WATTS && error * measuredError > 0 &&
      responsePreviousFresh && abs(previousError) > ERG_TABLE_CORRECTION_WATTS && previousError * measuredError > 0) {
    const int tableError     = measuredError > 0 ? std::min(measuredError, error) : std::max(measuredError, error);
    const int32_t correction = _tableCorrection(target - tableError, target, rtConfig->cad.getValue());
    if (correction != RETURN_ERROR) {
      mode                  = Mode::MAINTAIN;
      tableSeekPidSeedValid = false;
      _startFeedbackWait();
      return correction;
    }
  }

  // Scale the proportional gain to the local power-table slope. This compensates for the eddy-current brake producing fewer watts per step at low resistance
  // and more watts per step at high resistance. ERG sensitivity controls how much of the predicted correction is applied and bounds bad model slopes.
  const double configuredSensitivity       = userConfig->getERGSensitivity();
  bool usedPowerTable                      = false;
  PowerTableSlopeStatus::Value slopeStatus = PowerTableSlopeStatus::InvalidRequest;
  double Kp                                = scheduledErgGain(configuredSensitivity, target, rtConfig->cad.getValue(), usedPowerTable, slopeStatus);
  const double controlSensitivity          = ErgControl::sanitizeSensitivity(configuredSensitivity);

  // Without a target-local slope or a trusted feed-forward seek, do not
  // suppress the whole climb using the distant target's fallback gain.
  // Floor acquisition at nominal authority for the observed operating point,
  // never entering the low-power boost. This floor does not scale up with
  // above-default sensitivity and does not replace a larger existing gain.
  if (target > ErgControl::HIGH_GAIN_WATTS && transitionTarget == target && !boundedSeekTransition && !usedPowerTable && measuredError > 0) {
    const int operatingWatts = std::max(ErgControl::HIGH_GAIN_WATTS, std::min(target, watts));
    const double nominalGain = ErgControl::fallbackGain(std::min(controlSensitivity, static_cast<double>(ERG_SENSITIVITY)), operatingWatts);
    Kp = std::max(Kp, nominalGain);
  }

  // A final minimum would erase high-target error attenuation (e.g. 1000 W).
  // Move that floor before attenuation only; ordinary/amplified error tiers
  // and all low targets retain their previous minimum/maximum gain order.
  const bool highTarget = target > ErgControl::HIGH_GAIN_WATTS;
  const bool attenuatedHighTarget = highTarget && ErgControl::errorScheduledGain(1.0, error, mode == Mode::MAINTAIN) < 1.0;
  if (attenuatedHighTarget) Kp = ErgControl::clampGain(Kp, controlSensitivity);
  Kp = ErgControl::errorScheduledGain(Kp, error, mode == Mode::MAINTAIN);

  if (watts < userConfig->getMinWatts()) {
    Kp = Kp * controlSensitivity;  // Increase gain at very low watts to prevent Zwift from timing out on an initial interval.
  }
  // Keep the safety ceiling after both error scheduling and startup boost.
  Kp = attenuatedHighTarget ? std::min(Kp, controlSensitivity * ErgControl::GAIN_MAX_SENSITIVITY_RATIO) : ErgControl::clampGain(Kp, controlSensitivity);

  mode = Mode::MAINTAIN;

  double PID_output = Kp * error;

  // Cap the change to no more than we can move until the next reading
  int maxChange = round((long)((userConfig->getStepperSpeed() * ERG_MODE_DELAY)) / 1000.0f);  // max change based on stepper speed and delay
  if (PID_output > maxChange) {
    PID_output = maxChange;
  } else if (PID_output < -maxChange) {
    PID_output = -maxChange;
  }

  // Calculate new incline. On the first PID update after a table safety
  // handoff, retain whichever of the cadence feed-forward position or normal
  // PID correction reduces the current error more decisively. This prevents
  // PID from cancelling a useful edge-cadence response before the motor has
  // had a chance to execute it.
  float newIncline  = ss2k->getCurrentPosition() + PID_output;
  const int cadence = rtConfig->cad.getValue();
  double cadenceSlope;
  if (target == prevWatts.getTarget() && cadenceReference > MIN_ERG_CADENCE && abs(cadence - cadenceReference) >= ERG_CADENCE_FOLLOW_DEADBAND_RPM &&
      tableConfidence.trusted() && ErgControl::measuredCadenceSlope(powerTable->ptData, powerTable->referenceWatts(target), cadence, cadenceSlope)) {
    // After a rapid crossing the rider can accelerate faster than ordinary
    // cadence following. Allow one extra increment only when measured power
    // has crossed the target and both corrections are backing out of the seek.
    const int rpmChange = cadence - cadenceReference;
    const bool catchUp  = rapidSeekResponse && !tableSeekPidSeedValid && seekDelta * measuredError < 0 && rpmChange * measuredError < 0 &&
                          error * measuredError > 0 && abs(measuredError) <= ErgControl::ERG_TRANSIENT_APPROACH_WATTS;
    const int rpmLimit     = catchUp ? 2 * ERG_CADENCE_COMPENSATION_MAX_RPM : ERG_CADENCE_COMPENSATION_MAX_RPM;
    const int cadenceDelta = std::max(-rpmLimit, std::min(rpmLimit, rpmChange));
    // Stepped-resistance bikes apply half the move (see ERG_STEPPED_CADENCE_COMPENSATION_GAIN); others the full move.
    const double cadenceGain = _hasSteppedFeedback() ? ERG_STEPPED_CADENCE_COMPENSATION_GAIN : 1.0;
    const double cadenceMove = cadenceGain * cadenceSlope * cadenceDelta;
    const bool diverging     = measuredError * sustainedTrend < 0 && std::abs(sustainedTrend) >= ErgControl::ERG_TRANSIENT_MIN_TREND_WPS;
    // Delayed watts can still show a confirmed worsening residual. Do not
    // add resistance into a growing overshoot (or remove it into a growing
    // undershoot), even during a high-power request or its recovery.
    if ((abs(measuredError) <= ErgControl::ERG_TRANSIENT_APPROACH_WATTS && !diverging) || cadenceMove * measuredError >= 0) {
      newIncline += cadenceMove;
      SS2K_LOG(ERG_MODE_LOG_TAG, "Cadence compensation: %d -> %drpm, applied %+drpm, %+.0f steps", cadenceReference, cadence, cadenceDelta, cadenceMove);
      // Consume the applied part of the cadence change even if feedback exactly cancels its move. With the
      // stepped half gain only half is consumed. The 1 RPM remainder of a 2-3 RPM change is inside the follow
      // deadband, so it survives the move and is compensated on a later update if it persists; after a larger
      // (capped) change _updateValues() refreshes the reference to the current cadence and power feedback
      // corrects the rest (simulated Bike+, 3 seeds: mean error 7.79 W vs 7.96 W when consuming the full change).
      cadenceReference += static_cast<int>(std::lround(cadenceGain * cadenceDelta));
    }
  }
  newIncline = std::max(static_cast<float>(ss2k->getCurrentPosition() - maxChange), std::min(static_cast<float>(ss2k->getCurrentPosition() + maxChange), newIncline));
  // A safety crossing always gets an immediate correction. A persistent
  // miss or two severe and worsening readings also override the position
  // limit, while retaining the measured-error bound on prediction.
  if (rapidSeekResponse && !tableSeekPidSeedValid) {
    const bool levelMiss = responsePreviousFresh && abs(measuredError) > ERG_MODE_PID_WINDOW && std::abs(responseTrend) < ErgControl::ERG_TRANSIENT_MIN_TREND_WPS &&
                           abs(cadence - prevCadence.getValue()) < ERG_CADENCE_FOLLOW_DEADBAND_RPM;
    const bool worsening = responsePreviousFresh && abs(previousError) > ErgControl::ERG_TRANSIENT_APPROACH_WATTS &&
                           previousError * measuredError > 0 && abs(measuredError) > abs(previousError);
    if (!levelMiss && !worsening) newIncline = _limitSeekRetreat(newIncline, cadence);
  }
  if (tableSeekPidSeedValid) {
    if (watts > target) {
      newIncline = std::min(newIncline, static_cast<float>(tableSeekPidSeedPosition));
    } else if (watts < target) {
      newIncline = std::max(newIncline, static_cast<float>(tableSeekPidSeedPosition));
    }
    tableSeekPidSeedValid = false;
  }

  // Log output at the configured ERG interval.
  static unsigned long lastTime = 0;
  if (millis() - lastTime > ERG_MODE_LOG_INTERVAL_MS) {
    lastTime = millis();
    SS2K_LOG(ERG_MODE_LOG_TAG, "%dw, Target %dw, Kp: %.3f (%s%s%s), PID Output: %f, Moving to: %f", rtConfig->watts.getValue(), rtConfig->watts.getTarget(), Kp,
             usedPowerTable ? "table" : "fallback", usedPowerTable ? "" : ": ", usedPowerTable ? "" : PowerTableSlopeStatus::name(slopeStatus), PID_output, newIncline);
  }

  return newIncline;
}

// Fresh, real resistance-level feedback (Grupetto). This is "Grupetto feedback is present", not a measured
// test that the brake is stepped: Grupetto on an original Peloton Bike also qualifies.
bool ErgMode::_hasSteppedFeedback() const {
  const auto resistance = rtConfig->resistance.getValueSample();
  return !resistance.simulate && resistance.timestamp != 0 && resistance.value > 0 &&
         static_cast<uint32_t>(millis()) - resistance.timestamp <= ERG_STEPPED_FEEDBACK_MAX_AGE_MS;
}

// Keep the rider's cadence history for sizing recovery drops. Samples are marked settled once power has stayed
// within ERG_STEPPED_IMMEDIATE_WATTS of an unchanged target for ERG_STEPPED_HISTORY_SETTLE_MS outside any seek,
// feedback wait or spin-up hold.
void ErgMode::_recordCadenceHistory(bool holding) {
  const uint32_t now = millis();
  const int target   = rtConfig->watts.getTarget();
  const bool erg     = rtConfig->getFTMSMode() == FitnessMachineControlPointProcedure::SetTargetPower;
  if (!erg || !_hasSteppedFeedback()) {
    historySettledAt = 0;
    return;
  }
  // First Grupetto feedback: allocate the (small) cadence memory. Without it, drops keep the current cadence.
  if (cadenceHistory == nullptr) cadenceHistory = new (std::nothrow) ErgControl::CadenceHistory();
  if (cadenceHistory == nullptr) return;
  const bool near = target > 0 && abs(rtConfig->watts.getValue() - target) < ERG_STEPPED_IMMEDIATE_WATTS;
  if (target != historyTarget || !near || holding || isTableSeeking() || feedbackWaiting) {
    historyTarget    = target;
    historySettledAt = near && !holding && !isTableSeeking() && !feedbackWaiting ? now : 0;
  } else if (historySettledAt == 0) {
    historySettledAt = now;
  }
  const bool settled = historySettledAt != 0 && now - historySettledAt >= ERG_STEPPED_HISTORY_SETTLE_MS;
  cadenceHistory->record(now, rtConfig->cad.getValue(), settled ? target : 0);
}

// The cadence used to size a table seek. Only a real easing-off with fresh stepped feedback changes it: a lower
// target than before, with measured power still above it. Then the held (or typical) cadence is used, between the
// current cadence minus ERG_STEPPED_DROP_CADENCE_ALLOWANCE_RPM and plus ERG_STEPPED_DROP_CADENCE_RISE_MAX_RPM.
// Otherwise, and on other bikes, the current cadence.
int ErgMode::_dropSeekCadence(int target, int cadence, const char*& source) {
  source               = "current";
  const int previous   = prevWatts.getTarget();
  if (cadenceHistory == nullptr || !_hasSteppedFeedback() || previous <= 0 || target >= previous || rtConfig->watts.getValue() <= target) return cadence;
  const uint32_t now = millis();
  int remembered     = cadenceHistory->cadenceAt(target, now);
  source             = "held";
  if (remembered < 0) {
    remembered = cadenceHistory->typicalCadence(now);
    source     = "typical";
  }
  if (remembered < 0) {
    source = "current";
    return cadence;
  }
  const int floor   = cadence - ERG_STEPPED_DROP_CADENCE_ALLOWANCE_RPM;
  const int ceiling = cadence + ERG_STEPPED_DROP_CADENCE_RISE_MAX_RPM;
  if (floor > remembered) source = "floored";
  if (remembered > ceiling) source = "capped";
  // A held cadence above the rider's is a recovery after a low-cadence climb: the rider spins back up to it.
  const int chosen = std::min(ceiling, std::max(remembered, floor));
  if (chosen == cadence || !_canSeekTableTarget(target, chosen)) {
    source = "current";
    return cadence;
  }
  return chosen;
}

bool ErgMode::_steppedHold(int measuredError) {
  // Only bikes reporting real resistance levels through Grupetto qualify (see _hasSteppedFeedback()).
  const bool stepped = _hasSteppedFeedback();
  // Never hold while a transition, table move or recovery still owns the knob.
  if (!stepped || transitionTarget != INT32_MIN || tableCorrectionNeedsProgress || abs(measuredError) >= ERG_STEPPED_IMMEDIATE_WATTS) {
    steppedErrorSign = 0;
    return false;
  }
  if (abs(measuredError) <= ERG_STEPPED_HOLD_WATTS) {
    steppedErrorSign = 0;
    return true;
  }
  const int sign     = measuredError > 0 ? 1 : -1;
  const uint32_t now = millis();
  if (sign != steppedErrorSign) {
    steppedErrorSign  = sign;
    steppedErrorSince = now;
  }
  if (now - steppedErrorSince < ERG_STEPPED_PERSIST_MS) return true;
  return false;
}

void ErgMode::_resetSpinUp() {
  spinUpLowSince = spinUpSince = spinUpRidingAt = spinUpSlowdownSince = 0;
  spinUpSlowdownTarget = -1;
  spinUpRidingCadence = 0;
  spinUpArmed = spinUpEased = spinUpSeekPending = spinUpFromSlowdown = false;
  spinUpBucketCount = spinUpBucketNext = 0;
}

// Rolling stability: every cadence report of the last ERG_SPINUP_STABLE_MS lies within ERG_SPINUP_CADENCE_RANGE_RPM,
// and the window is full (the rider has been above MIN_ERG_CADENCE that long).
bool ErgMode::_spinUpCadenceSettled(uint32_t now, int cadence) {
  // Bucket the reports: a new bucket every ERG_SPINUP_BUCKET_MS, each holding the range of cadence seen in it.
  SpinUpBucket* bucket = spinUpBucketCount == 0 ? nullptr : &spinUpBuckets[(spinUpBucketNext + ERG_SPINUP_BUCKETS - 1) % ERG_SPINUP_BUCKETS];
  if (bucket == nullptr || now - bucket->at >= ERG_SPINUP_BUCKET_MS) {
    spinUpBuckets[spinUpBucketNext] = SpinUpBucket{now, static_cast<int16_t>(cadence), static_cast<int16_t>(cadence)};
    spinUpBucketNext                = (spinUpBucketNext + 1) % ERG_SPINUP_BUCKETS;
    if (spinUpBucketCount < ERG_SPINUP_BUCKETS) ++spinUpBucketCount;
  } else {
    bucket->low  = std::min<int16_t>(bucket->low, cadence);
    bucket->high = std::max<int16_t>(bucket->high, cadence);
  }
  if (now - spinUpSince < ERG_SPINUP_STABLE_MS) return false;
  // Every report of the last ERG_SPINUP_STABLE_MS (rounded out to whole buckets) lies within the allowed range.
  int low = cadence, high = cadence;
  for (int i = 0; i < spinUpBucketCount; ++i) {
    const SpinUpBucket& b = spinUpBuckets[i];
    if (now - b.at > ERG_SPINUP_STABLE_MS + ERG_SPINUP_BUCKET_MS) continue;
    low  = std::min<int>(low, b.low);
    high = std::max<int>(high, b.high);
  }
  return high - low <= ERG_SPINUP_CADENCE_RANGE_RPM;
}

// Once per hold: if the restored target needs less resistance than the knob holds (e.g. the app lowered the target
// while the rider was stopped), move straight to the table position for the new target at the rider's pre-stop
// cadence (or the current one, if higher). Higher cadence means less resistance, so this can only ease off.
void ErgMode::_spinUpEase(int cadence) {
  spinUpEased = true;
  // _tableHasSeekSupport() judges the current (spin-up) cadence; support is checked below at the riding cadence the
  // move is sized for. A lower position only ever eases off.
  if (!rtConfig->getHomed() || isTableSeeking() || feedbackWaiting) return;
  const int target = rtConfig->watts.getTarget();
  const int easeCadence = std::max(cadence, static_cast<int>(spinUpRidingCadence));
  if (target <= 0 || easeCadence <= MIN_ERG_CADENCE) return;
  // A table-sized move needs seek support at the cadence it is sized for (two supported rows, or a constrained
  // curve there); a non-error forward lookup from an incomplete table is not enough (Codex review, #775).
  if (!powerTable->hasErgSeekSupport() && ErgControl::constrainedTablePosition(powerTable->ptData, powerTable->referenceWatts(target), easeCadence) == RETURN_ERROR) {
    SS2K_LOG(ERG_MODE_LOG_TAG, "Spin-up: no easing for %dw at %d rpm (no table support)", target, easeCadence);
    return;
  }
  const int32_t position = _lookupSeekPosition(target, easeCadence);
  if (position == RETURN_ERROR || position <= rtConfig->getMinStep() || position >= ss2k->getCurrentPosition() - ERG_TABLE_SETTLED_POSITION_STEPS) {
    SS2K_LOG(ERG_MODE_LOG_TAG, "Spin-up: no easing for %dw at %d rpm (table %ld, knob %ld)", target, easeCadence, static_cast<long>(position),
             static_cast<long>(ss2k->getCurrentPosition()));
    return;
  }
  SS2K_LOG(ERG_MODE_LOG_TAG, "Spin-up: target %dw needs less resistance; easing to %ld at %d rpm", target, static_cast<long>(position), easeCadence);
  mode = Mode::DECREASING;
  _updateValues(static_cast<float>(position));
  // Like any table-based correction: wait for the move and its power response before another correction, and
  // reference the cadence the move was sized for, so a rising cadence is not compensated a second time.
  cadenceReference = easeCadence;
  _startFeedbackWait();
}

// Tracks stops and spin-ups; true while ERG should not add resistance. When the hold ends, one setpoint seek at the
// settled cadence is queued (spinUpSeekPending, applied in runERG).
bool ErgMode::_spinUpHold(uint32_t now) {
  const int cadence = rtConfig->cad.getValue();
  if (rtConfig->getFTMSMode() != FitnessMachineControlPointProcedure::SetTargetPower) {
    _resetSpinUp();
    return false;
  }
  if (cadence <= MIN_ERG_CADENCE) {
    if (spinUpLowSince == 0) spinUpLowSince = now == 0 ? 1 : now;
    if (now - spinUpLowSince >= ERG_SPINUP_STOP_MS) spinUpFromSlowdown = false;  // a slowdown that became a real stop
    if (!spinUpArmed && now - spinUpLowSince >= ERG_SPINUP_STOP_MS) {
      spinUpArmed       = true;
      spinUpEased       = false;
      spinUpSeekPending = false;
      spinUpFromSlowdown   = false;
      SS2K_LOG(ERG_MODE_LOG_TAG, "Stopped for %lums; holding resistance until cadence settles", static_cast<unsigned long>(now - spinUpLowSince));
    }
    spinUpSince       = 0;  // a renewed stop restarts the spin-up
    spinUpBucketCount = spinUpBucketNext = 0;
    return spinUpArmed;
  }
  spinUpLowSince = 0;
  // A sudden collapse from the riding cadence (braking the flywheel; Bike+/fixed-gear bikes cannot coast) holds like a
  // stop. Not right after a target change: a rider settling from a sprint (125 -> 85 rpm as the target drops) is not braking.
  if (rtConfig->watts.getTarget() != spinUpSlowdownTarget) {
    spinUpSlowdownTarget      = rtConfig->watts.getTarget();
    spinUpSlowdownTargetSince = now == 0 ? 1 : now;
  }
  if (!spinUpArmed && spinUpRidingAt != 0 && now - spinUpSlowdownTargetSince >= ERG_SLOWDOWN_AFTER_TARGET_MS && cadence <= spinUpRidingCadence - ERG_SLOWDOWN_DROP_RPM &&
      cadence * 100 <= spinUpRidingCadence * (100 - ERG_SLOWDOWN_DROP_PERCENT)) {
    if (spinUpSlowdownSince == 0) spinUpSlowdownSince = now == 0 ? 1 : now;
    if (now - spinUpSlowdownSince >= ERG_SLOWDOWN_CONFIRM_MS) {
      spinUpArmed       = true;
      spinUpEased       = false;
      spinUpSeekPending = false;
      spinUpSince       = 0;
      spinUpBucketCount = spinUpBucketNext = 0;
      spinUpSlowdownSince  = 0;
      spinUpFromSlowdown   = true;
      SS2K_LOG(ERG_MODE_LOG_TAG, "Cadence fell from %d to %d rpm; holding resistance until cadence settles", static_cast<int>(std::lround(spinUpRidingCadence)), cadence);
    }
    // Add no resistance while the collapse is being confirmed either: a brief glitch only delays a correction.
    return true;
  }
  spinUpSlowdownSince = 0;
  if (!spinUpArmed) {
    // Track the riding cadence (~5 s average) so a later spin-up can ease off at the cadence the rider will return to.
    const double dt = spinUpRidingAt == 0 ? 0 : std::min(1.0, (now - spinUpRidingAt) / 1000.0);
    spinUpRidingCadence = spinUpRidingAt == 0 ? cadence : spinUpRidingCadence + dt / (5.0 + dt) * (cadence - spinUpRidingCadence);
    spinUpRidingAt      = now == 0 ? 1 : now;
    return false;
  }
  if (spinUpSince == 0) spinUpSince = now == 0 ? 1 : now;
  // Easing toward a lower restored target is for a real stop; a slowdown keeps the target it was riding.
  if (!spinUpEased && !spinUpFromSlowdown && rtConfig->watts.getTarget() != userConfig->getMinWatts()) _spinUpEase(cadence);
  const bool settled = _spinUpCadenceSettled(now, cadence) && std::abs(responseTrend) < ERG_SPINUP_TREND_WPS;
  const bool expired = now - spinUpSince >= ERG_SPINUP_MAX_MS;
  if (!settled && !expired) return true;
  spinUpArmed       = false;
  spinUpSince       = 0;
  spinUpSeekPending = true;
  spinUpFromSlowdown   = false;
  // The cadence the rider settled at is the new riding baseline: a lower settled cadence must not re-arm the slowdown hold
  // (independent review: a 92 -> 60 rpm drill re-armed it every ~4 s).
  spinUpRidingCadence = cadence;
  spinUpRidingAt      = now == 0 ? 1 : now;
  // The spin-up's rising power is not a response to a move: do not let it brake the seek.
  responseTrend = responsePreviousTrend = 0;
  SS2K_LOG(ERG_MODE_LOG_TAG, "Spin-up complete at %d rpm (%s); seeking target %dw", cadence, settled ? "stable" : "timeout", rtConfig->watts.getTarget());
  return false;
}

int32_t ErgMode::_tableCorrection(int watts, int target, int cadence) {
  if (!rtConfig->getHomed() || watts <= 0 || cadence <= MIN_ERG_CADENCE || !_tableHasSeekSupport()) return RETURN_ERROR;
  const int32_t from = powerTable->lookup(watts, cadence);
  const int32_t to   = powerTable->lookup(_brakeTarget(target), cadence);
  if (from == RETURN_ERROR || to == RETURN_ERROR || from < 0 || to < 0) return RETURN_ERROR;
  const double distance = static_cast<double>(to) - from;
  if (distance * (target - watts) <= 0) return RETURN_ERROR;
  const double fraction  = std::min(1.0, ErgControl::sanitizeSensitivity(userConfig->getERGSensitivity()) / (tableConfidence.trusted() ? 5.0 : 10.0));
  const double limit     = userConfig->getStepperSpeed() * ERG_MODE_DELAY / 1000.0;
  const double move      = std::max(-limit, std::min(distance * fraction, limit));
  const int32_t position = std::max(rtConfig->getMinStep(), std::min(rtConfig->getMaxStep(), static_cast<int32_t>(ss2k->getCurrentPosition() + move)));
  if (position == ss2k->getCurrentPosition()) return RETURN_ERROR;
  SS2K_LOG(ERG_MODE_LOG_TAG, "Table feedback correction: %dw -> %dw at %drpm, fraction %.2f, position %d", watts, target, cadence, fraction, position);
  return position;
}

void ErgMode::_observePowerResponse() {
  const auto sample  = rtConfig->watts.getValueSample();
  const uint32_t now = millis();
  if (sample.value <= rtConfig->watts.getTarget() + ERG_MODE_PID_WINDOW) feedbackEarlyRetreatTarget = INT32_MIN;
  if (sample.timestamp == responseTimestamp) {
    if (now - sample.timestamp > ERG_FEEDBACK_MAX_AGE_MS) responseTrend = responsePreviousTrend = 0;
    return;
  }
  const uint32_t elapsed = sample.timestamp - responseTimestamp;
  // Fast reports must not continually replace the anchor and disable braking.
  // Keep raw measurements available to seek safety and use a spaced pair for trend.
  if (responseTimestamp != 0 && elapsed < ERG_TREND_INTERVAL_MS) return;
  responsePreviousTrend  = responseTrend;
  responsePreviousFresh  = responseTimestamp != 0 && elapsed <= ERG_FEEDBACK_MAX_AGE_MS;
  responsePreviousWatts  = responseWatts;
  responseTrend          = responseTimestamp != 0 && elapsed <= ERG_FEEDBACK_MAX_AGE_MS ? (sample.value - responseWatts) * 1000.0 / elapsed : 0;
  responseTimestamp      = sample.timestamp;
  responseWatts          = sample.value;
}

void ErgMode::_updateValues(float newIncline) {
  if (isTableSeeking() || feedbackWaiting) _trackControlMove(static_cast<int32_t>(newIncline));
  // A move refreshes the cadence reference, except for changes still inside the deadband: those must accumulate
  // so a slow 1 RPM-per-report drift is still compensated once it reaches the deadband.
  const int cadence = rtConfig->cad.getValue();
  if (!isTableSeeking() && static_cast<int32_t>(newIncline) != ss2k->getCurrentPosition() && abs(cadence - cadenceReference) >= ERG_CADENCE_FOLLOW_DEADBAND_RPM) {
    cadenceReference = cadence;
  }
  rtConfig->setTargetIncline(newIncline);
  _writeLog(ss2k->getCurrentPosition(), newIncline, this->prevWatts.getTarget(), rtConfig->watts.getTarget(), this->prevWatts.getValue(), rtConfig->watts.getValue(),
            this->prevCadence.getValue(), rtConfig->cad.getValue());

  this->prevWatts   = rtConfig->watts;
  this->prevCadence = rtConfig->cad;
}

void ErgMode::_writeLog(float currentIncline, float newIncline, int currentSetPoint, int newSetPoint, int currentWatts, int newWatts, int currentCadence, int newCadence) {
  SS2K_LOGW(ERG_MODE_LOG_CSV_TAG, "%.2f;%.2f;%d;%d;%d;%d;%d;%d", currentIncline, newIncline, currentSetPoint, newSetPoint, currentWatts, newWatts, currentCadence, newCadence);
}
