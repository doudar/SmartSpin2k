/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

// Test-only peripheral adapter. Production implementations are inserted at
// build time; no copied ERG, learning, motor-dispatch, or stall decisions.
#include <algorithm>
#include <cmath>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include "ERG_Mode.h"
#include "Power_Table.h"
#include "BLE_Definitions.h"
using std::max;
using std::min;
template <typename T> T constrain(T x, T lo, T hi) { return min(hi, max(lo, x)); }
uint32_t clockMs = 1000;
void delay(int ms);
void record(const char* tag, const char* fmt, ...) {
  std::fprintf(stderr, "[%u](%s): ", clockMs, tag);
  va_list args; va_start(args, fmt); std::vfprintf(stderr, fmt, args); va_end(args);
  std::fputc('\n', stderr);
}
#define SS2K_LOG record
#define SS2K_LOGW record
#define MAIN_LOG_TAG "Main"

RuntimeParameters runtime;
RuntimeParameters* rtConfig = &runtime;
userParameters config;
userParameters* userConfig = &config;
void userParameters::saveToLittleFS() {}
#ifdef SS2K_PACKET_INGRESS
/* VIRTUAL_BLE_DECLARATIONS */
/* VIRTUAL_FTMS_DECLARATIONS */
#else
struct {
  bool connectedPM = true;
  struct { bool isFTMS = false; } myBLEDevices[1];
} spinBLEClient;
struct { int spinDownFlag = 0; } spinBLEServer;
#endif
struct { int dirPin = 0; float homingSensitivityScaler = 1; } currentBoard;
struct { bool exists(const char*) { return false; } bool remove(const char*) { return true; } } LittleFS;
int commits = 0;
struct BLE_ss2kCustomCharacteristic { static void notify(int, int) { ++commits; } };

#ifdef SS2K_TIMED_STEPPER
#include "SS2KStepper.h"
#include "LogicalStepper.h"

// Run the production planner and queue feeder against the same timed pulse
// peripheral as the controller tests. A retarget cannot cancel queued pulses
// or remove the stopping distance of an axis already moving at cruise.
struct Motor : LogicalStepper<SS2KStepper> {
  SS2KStepper axis;
  Motor() {
    attach(&axis);
    axis.begin(5, [](uint8_t, uint8_t level) {
      ss2k_motor::physicalEnabled = !level;
      return level != 0;
    });
    setDirectionPin(6, true);
    setEnablePin(7);
    setAcceleration(STEPPER_ACCELERATION);
  }
  int32_t targetPosition() const { return axis.plan_.target / pulsesPerStep; }
  int advance(int ms) {
    constexpr int serviceMs = 4;
    const int32_t before = getCurrentPosition();
    while (ms > 0) {
      // Keep SS2KStepper::taskEntry's 4 ms service cadence independent of
      // the outer simulation tick, including partial service periods.
      const int phase = nowMs % serviceMs;
      if (phase == 0) axis.service();
      const int dt = std::min(ms, serviceMs - phase);
      axis.queue_.consume(dt * (StepperPlan::clockHz / 1000));
      nowMs += dt;
      ms -= dt;
    }
    return getCurrentPosition() - before;
  }
} motor;
void vTaskDelay(uint32_t ms) { motor.advance(ms); }
#else
// Keep the original component model for historical empty-table comparisons.
struct Motor {
  double position = 0, velocity = 0;
  int32_t target = 0;
  double speed = DEFAULT_STEPPER_SPEED;
  bool enabled = true;
  int32_t getCurrentPosition() const { return std::lround(position); }
  int32_t targetPosition() const { return target; }
  void setSpeedInHz(uint32_t value) { speed = value; }
  bool isRunning() const { return std::abs(position-target) > .01 || std::abs(velocity) > .01; }
  void setCurrentPosition(int32_t p) { position = target = p; velocity = 0; }
  int moveTo(int32_t p) { target = p; return 0; }
  void forceStop() { target = getCurrentPosition(); position = target; velocity = 0; }
  void stopMove() { forceStop(); }
  void enableOutputs() { enabled = true; }
  void setAutoEnable(bool) { enabled = true; }
  void setDirectionPin(int, bool) {}
  void runForward() { target = INT32_MAX/2; }
  void runBackward() { target = INT32_MIN/2; }
  int advance(int ms) {
    const int before = getCurrentPosition();
    // A 1 ms integrator keeps pulse counts independent of outer IO tick size.
    for (int i=0; i<ms; ++i) {
      double error = target-position;
      const double wanted = std::copysign(min(speed, std::sqrt(2*STEPPER_ACCELERATION*std::abs(error))), error);
      velocity += constrain(wanted-velocity, -STEPPER_ACCELERATION*.001, STEPPER_ACCELERATION*.001);
      const double step = velocity*.001;
      if (error*step >= 0 && std::abs(step) >= std::abs(error)) { position = target; velocity = 0; }
      else position += step;
    }
    return getCurrentPosition()-before;
  }
} motor;
#endif
Motor* stepper = &motor;

struct SS2K {
  int32_t currentPosition = 0, targetPosition = 0;
  int lastShifterPosition = 0;
  bool stepperIsRunning = false, resetPowerTableFlag = false;
  bool isUpdating = false;
  bool externalControl = false, syncMode = false, pelotonIsConnected = false, homingFallback = false;
  int32_t getCurrentPosition() { return currentPosition; }
  int32_t getTargetPosition() { return targetPosition; }
  bool usePowerTableForPower() const;
  bool stepperSafetyReady() { return true; }
  int32_t simulationTargetPosition() { return targetPosition; }
  // Local SIM gearing is covered by test_gearing_integration.py. This adapter
  // exercises ERG and never enables the wired-Peloton edge/gear handoff.
  int32_t ftmsSimulationOffset = 0;
  bool localGearingSelected() const { return false; }
  int32_t gearTargetPosition(int) const { return targetPosition; }
  void _resistanceMove() { std::abort(); } // This harness deliberately accepts ERG only.
  void updateStealthChop(bool) {}
  void updateStepperPower(int) {}
  void updateStepperSpeed(int speed) { motor.setSpeedInHz(speed); }
  void setupTMCStepperDriver(bool) { updateStepperSpeed(userConfig->getStepperSpeed()); }
  void moveStepper();
  bool _findEndStop(bool forward);
} controllerMotor;
SS2K* ss2k = &controllerMotor;
PowerTable table;
PowerTable* powerTable = &table;
ErgMode controller;
ErgMode* ergMode = &controller;
bool PowerTable::_manageSaveState(bool, bool) {
  // Production gate: unhomed sessions never load or save, and retry each pass.
  if (!rtConfig->getHomed()) return false;
  _hasBeenLoadedThisSession=true; return true;
}
bool PowerTable::_save() { return true; }
void PowerTable::toLog() {}
struct Driver {
  double load = 0;
  int SG_RESULT() { return std::lround(300-290*constrain(load, 0.0, 1.0)); }
} driverObject;
Driver* driver = &driverObject;
#ifndef SS2K_PACKET_INGRESS
struct { void spinDown(int) {} } fitnessMachineService;
#endif
constexpr int LOG_INTERVAL = 1000;
struct HomingSgBaseline { int threshold; int sensitivity; };
#ifdef SS2K_PACKET_INGRESS
/* VIRTUAL_BLE_IMPLEMENTATION */
/* VIRTUAL_FTMS_IMPLEMENTATION */
#endif

/* PRODUCTION_TABLE_MODE */
/* PRODUCTION_TABLE */
/* PRODUCTION_ERG */
/* PRODUCTION_STEPPER */
/* PRODUCTION_HOMING */

void delay(int ms) {
  // Blocking firmware procedures still advance the shared simulation clock.
  const int pulses = motor.advance(ms);
  clockMs += ms;
  std::cout << "D " << clockMs << ' ' << pulses << '\n' << std::flush;
  std::string line;
  if (!std::getline(std::cin, line)) std::exit(3);
  std::istringstream input(line); char op; double load;
  if (!(input >> op >> load) || op != 'L') std::exit(4);
  driver->load = load;
}

int main() {
  std::string line;
  bool initialized = false, rideStarted = false, tableImported = false, tablePower = false, meterCrank = false;
  const char* sensorProfile = "cps_csc";
  while (std::getline(std::cin, line)) {
    std::istringstream input(line);
    char op; input >> op;
    if (op == 'I') {
      int pos, lo, hi, speed, minWatts, maxWatts, shiftStep, homed; double sensitivity;
      if (initialized || !(input >> pos >> lo >> hi >> speed >> sensitivity >> minWatts >> maxWatts >> shiftStep >> homed)) return 2;
      // 0 starts empty, 1 is table power, 2 seeds a CPS + CSC ride,
      // 3 seeds a pedal ride with the crank data in the CPS packet.
      int tableMode = 0;
      input >> std::ws;
      if (!input.eof() && (!(input >> tableMode) || tableMode < 0 || tableMode > 3)) return 2;
      tablePower = tableMode == 1;
      meterCrank = tableMode == 3;
      sensorProfile = tablePower ? "csc" : meterCrank ? "cps" : "cps_csc";
      if (tableMode && (!homed || lo != 0 || pos < lo || pos > hi)) return 2;
      initialized = true;
      userConfig->setPTab4Pwr(tablePower);
      userConfig->setERGSensitivity(sensitivity); userConfig->setStepperSpeed(speed);
      userConfig->setShiftStep(shiftStep); userConfig->setMinWatts(minWatts); userConfig->setMaxWatts(maxWatts);
      userConfig->setStepperDir(false);
      userConfig->setStepperPower(900); userConfig->setHomingSensitivity(10);
      if (homed) {
        userConfig->setHMin(lo); userConfig->setHMax(hi);
        rtConfig->setMinStep(lo); rtConfig->setMaxStep(hi); rtConfig->setHomed(true);
      } else {
        // Never calibrated (or failed homing): no saved travel, provisional
        // +/-DEFAULT_STEPPER_TRAVEL until setStepperMinMax() learns watt bounds.
        userConfig->setHMin(INT32_MIN); userConfig->setHMax(INT32_MIN);
        rtConfig->setMinStep(INT32_MIN); rtConfig->setMaxStep(INT32_MIN); rtConfig->setHomed(false);
      }
      // During a saved-table ride's lead-in the rider is already pedaling.
      // Hold the start position until the first real FTMS target selects ERG.
      rtConfig->setFTMSMode(tablePower || meterCrank ? FitnessMachineControlPointProcedure::SetIndoorBikeSimulationParameters
                                                     : FitnessMachineControlPointProcedure::SetTargetPower);
      motor.setCurrentPosition(pos); motor.setSpeedInHz(speed);
      ss2k->currentPosition = ss2k->targetPosition = pos;
      rtConfig->setTargetIncline(pos);
      table.clearRuntime();
#ifdef SS2K_PACKET_INGRESS
      userConfig->setPowerCorrectionFactor(1);
      virtualBleConnect(sensorProfile);
#else
      if (tableMode) return 2;
#endif
      std::cout << "I 1";
      if (tableMode) std::cout << ' ' << MINIMUM_RELIABLE_POSITIONS + 1;  // BLE_powerTableData write policy.
#ifdef SS2K_TIMED_STEPPER
      std::cout << " SS2KStepper";
#endif
      std::cout << '\n' << std::flush;
    } else if (!initialized) return 2;
#ifdef SS2K_PACKET_INGRESS
    else if (op == 'X') {
      disconnectVirtualBle();
      std::cout << "X 1\n" << std::flush;
    } else if (op == 'C') {
      virtualBleConnect(sensorProfile);
      std::cout << "C 1\n" << std::flush;
    }
    else if (op == 'S') {
      std::cout << "S " << virtualBleStats.attempted << ' ' << virtualBleStats.accepted << ' '
                << virtualBleStats.rejected << ' ' << virtualBleStats.queueDropped << ' '
                << virtualBleStats.processed << ' ' << virtualBleStats.bytes << ' '
                << rtConfig->watts.getValue() << ' ' << rtConfig->cad.getValue() << '\n' << std::flush;
    }
    else if (op == 'B' || op == 'F') {
      unsigned characteristic = 0; std::string hex;
      if (op == 'B' && !(input >> std::hex >> characteristic)) return 2;
      if (!(input >> hex) || hex.size()%2) return 2;
      std::vector<uint8_t> payload;
      for (size_t i=0; i<hex.size(); i+=2) {
        unsigned value; std::istringstream byte(hex.substr(i, 2));
        if (!(byte >> std::hex >> value)) return 2;
        payload.push_back(value);
      }
      if (op == 'B') {
        rideStarted = true;
        const bool accepted = virtualBleNotify(characteristic, payload);
        std::cout << "B " << accepted << "\n" << std::flush;
      } else {
        auto reply = virtualFtmsWrite(payload);
        std::cout << "F";
        for (auto byte: reply) std::cout << ' ' << static_cast<unsigned>(byte);
        std::cout << '\n' << std::flush;
      }
    }
#endif
    else if (op == 'T') {
      if ((tablePower || meterCrank) && !tableImported) return 2;
      rideStarted = true;
      uint32_t now; int watts, cadence, fresh, target; double load;
      if (!(input >> now >> watts >> cadence >> fresh >> target >> load) || now < clockMs || now-clockMs > 1000) return 2;
      int resistance = -1;  // Optional Grupetto-style resistance feedback.
      if (!(input >> resistance)) resistance = -1;
#ifndef SS2K_TIMED_STEPPER
      const int pulses = motor.advance(now-clockMs); clockMs = now;
#endif
#ifdef SS2K_PACKET_INGRESS
      // No watts/cadence or target scalar crosses this firmware boundary.
      if (fresh || watts || cadence || target != -1) return 2;
      pollVirtualBle();
#else
      // Deliberate component seam: not a transport-integrated firmware test.
      if (fresh & 1) {
#if __has_include("FlywheelTemperature.h")  // The comparison runner also builds earlier firmware revisions.
        rtConfig->rawBrakePower.setValue(watts);
#endif
        rtConfig->watts.setValue(watts, false);
      }
      if (fresh & 2) rtConfig->cad.setValue(cadence, false);
      if (target >= 0) rtConfig->watts.setTarget(target);
      if ((fresh & 1) && resistance >= 0) rtConfig->resistance.setValue(resistance, false);
#endif
      driver->load = load;
      ss2k->moveStepper();
      controller.runERG();
#ifdef SS2K_TIMED_STEPPER
      // Sensor packets and the ERG decision belong to the current boundary.
      // Emit the upcoming interval's pulses for the plant on that same interval.
      const int pulses = motor.advance(now-clockMs); clockMs = now;
#endif
      int cells = 0;
      for (const auto& row:table.ptData.tableRow) for (const auto& cell:row.tableEntry) cells += cell.readings >= 2;
      std::cout << "T " << pulses << ' ' << motor.getCurrentPosition() << ' ' << motor.targetPosition() << ' '
                << cells << ' ' << controller.isTableSeeking() << ' ' << rtConfig->watts.getTarget() << ' '
                << rtConfig->getMinStep() << ' ' << rtConfig->getMaxStep();
      if (tablePower || meterCrank) {
        std::cout << ' ' << rtConfig->watts.getValue() << ' ' << rtConfig->cad.getValue();
#if __has_include("FlywheelTemperature.h")
        std::cout << ' ' << table.flywheel.discCelsius(userConfig->getRoomTemperatureF()) * 1.8f + 32;
#else
        std::cout << " nan";
#endif
      }
      std::cout << '\n' << std::flush;
    } else if (op == 'U') {
      // Test-only initial saved-table analog. No mid-ride table/oracle feedback.
      // Fresh TableEntry runtime fields match the production disk-load path;
      // this does not test LittleFS, coordinate normalization or persistence.
      long long version, quality, homed, rows, columns, cadMin, cadStep, wattStep, divisor;
      bool valid = !rideStarted && !tableImported &&
          static_cast<bool>(input >> version >> quality >> homed >> rows >> columns >> cadMin >> cadStep >> wattStep >> divisor);
      valid = valid && version == TABLE_VERSION && rows == POWERTABLE_CAD_SIZE && columns == POWERTABLE_WATT_SIZE &&
          cadMin == MINIMUM_TABLE_CAD && cadStep == POWERTABLE_CAD_INCREMENT && wattStep == POWERTABLE_WATT_INCREMENT &&
          divisor == TABLE_DIVISOR && homed == static_cast<int>(rtConfig->getHomed()) && quality >= 0;
      PTData staged;
      long long total = 0;
      if (valid) {
        for (auto& row : staged.tableRow) for (auto& cell : row.tableEntry) {
          long long position = 0, readings = 0;
          if (!(input >> position >> readings) || position < INT16_MIN || position > INT16_MAX || readings < 0 || readings > INT8_MAX ||
              ((position == INT16_MIN) != (readings == 0))) {
            valid = false;
            continue;
          }
          cell.targetPosition = static_cast<int16_t>(position);
          cell.readings = static_cast<int8_t>(readings);
          total += readings;
        }
      }
      std::string extra;
      valid = valid && total == quality && !(input >> extra);
      if (valid) {
        table.clearRuntime();
        table.ptData = staged;
        tableImported = true;
      }
      std::cout << "U " << valid << '\n' << std::flush;
#ifdef SS2K_TIMED_STEPPER
    } else if (op == 'M') {
      // Count both directions, including reversals between pedal reports.
      std::cout << "M " << motor.axis.queue_.pulses << ' ' << Motor::pulsesPerStep << '\n' << std::flush;
#endif
    } else if (op == 'P') {
      // Read-only final RAM snapshot: never send the plant curve into learning.
      std::cout << "P " << TABLE_VERSION << ' ' << table.ptHelpers.getTotalReadings(table.ptData) << ' ' << rtConfig->getHomed() << ' '
                << POWERTABLE_CAD_SIZE << ' ' << POWERTABLE_WATT_SIZE << ' ' << MINIMUM_TABLE_CAD << ' ' << POWERTABLE_CAD_INCREMENT << ' '
                << POWERTABLE_WATT_INCREMENT << ' ' << TABLE_DIVISOR;
      for (const auto& row:table.ptData.tableRow) for (const auto& cell:row.tableEntry)
        std::cout << ' ' << cell.targetPosition << ' ' << static_cast<int>(cell.readings);
      std::cout << '\n' << std::flush;
    } else if (op == 'H') {
      rideStarted = true;
      int forward; if (!(input >> forward)) return 2;
      const bool found = ss2k->_findEndStop(forward != 0);
      std::cout << "H " << found << ' ' << clockMs << ' ' << motor.getCurrentPosition() << '\n' << std::flush;
    } else if (op == 'Q') return 0;
    else return 2;
  }
}
