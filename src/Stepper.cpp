/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "Stepper.h"
#include "Main.h"
#include "SS2KLog.h"
#include "BLE_Fitness_Machine_Service.h"
#include "ERG_Mode.h"
#include "Power_Table.h"
#include "settings.h"
#include <Constants.h>
#include "ThermalSafety.h"
#include "FtmsHoming.h"
#include "freertos/semphr.h"

HardwareSerial stepperSerial(2);
// Construct after hardware detection so the selected board's sense resistor is used.
static TMC2209Stepper* driver = nullptr;
static SS2KStepper pulseStepper;
static MotorStepper logicalStepper;
MotorStepper* stepper = nullptr;

extern Board currentBoard;

void initializeStepperSerial(bool restart) {
  if (restart) {
    stepperSerial.end();
  }

  // The TMC2209 requires an idle-high interval to reset and resynchronize its
  // UART receiver after an incomplete or invalid datagram. Drive TX manually
  // before handing the pin to the UART peripheral so boot state is deterministic.
  digitalWrite(currentBoard.stepperSerialTxPin, HIGH);
  pinMode(currentBoard.stepperSerialTxPin, OUTPUT);
  delay(20);

  stepperSerial.begin(57600, SERIAL_8N1, currentBoard.stepperSerialRxPin, currentBoard.stepperSerialTxPin);
}

namespace {

// Serialize UART exchanges and the boundary between homing and safety checks.
// Maintenance uses a nonblocking lock so it never waits for a homing operation.
class DriverLock {
 public:
  explicit DriverLock(bool wait = true) {
    static SemaphoreHandle_t mutex = xSemaphoreCreateRecursiveMutex();
    configASSERT(mutex);
    mutex_ = mutex;
    locked_ = xSemaphoreTakeRecursive(mutex_, wait ? portMAX_DELAY : 0) == pdTRUE;
  }
  ~DriverLock() {
    if (locked_) xSemaphoreGiveRecursive(mutex_);
  }
  bool locked() const { return locked_; }

 private:
  SemaphoreHandle_t mutex_;
  bool locked_;
};

portMUX_TYPE enableMux = portMUX_INITIALIZER_UNLOCKED;
bool motorInhibited    = true;
bool driverConfigured  = false;
bool driverBegun       = false;
bool configuringDriver = false;
int requestedCurrent   = 0;
int s3CurrentLimit     = 100;
#if defined(SMARTSPIN2K_S3)
bool s3MotorInhibited = true;  // Await the first valid temperature sample.
#else
bool s3MotorInhibited = false;
#endif
ThermalSafety::TmcProtection tmcProtection;
bool homingActive = false;

void applyMotorInterlock(bool resumeAfterHoming = false);
bool applyDriverCurrent(bool logChange);

// Pause safety for the whole original homing routine, including all early exits.
// No driver mutex is held during motion or StallGuard sampling.
class HomingSafetyPause {
 public:
  HomingSafetyPause() {
    DriverLock lock;
    portENTER_CRITICAL(&enableMux);
    homingActive      = true;
    portEXIT_CRITICAL(&enableMux);
    // Homing skips maintenance's cadence-based enable calls. Its moves must
    // re-enable outputs after long dwells and refresh the automatic idle timer.
    if (stepper) stepper->setAutoEnable(true);
  }
  ~HomingSafetyPause() {
    DriverLock lock;
    // Homing can outlast the TMC cooldown deadline. No new telemetry is needed
    // to retain/expire a hot latch; only a later valid cool report may clear it.
    tmcProtection.update(false, false, false, millis());
    // Close the bypass and reassert EN/stop queued motion even when the inhibit
    // was already set before homing. Do this before any current-setting UART work.
    applyMotorInterlock(true);
    requestedCurrent = userConfig->getStepperPower();
    if (driver && driverConfigured) applyDriverCurrent(true);
  }
};

// Outside homing, close the race between thermal inhibition and auto-enable.
// During homing, pass enable requests through unchanged.
bool guardedEnablePin(uint8_t pin, uint8_t value) {
  portENTER_CRITICAL(&enableMux);
  bool level = (!homingActive && motorInhibited) || value == HIGH;
  digitalWrite(pin, level ? HIGH : LOW);
  portEXIT_CRITICAL(&enableMux);
  return level;
}

void applyMotorInterlock(bool resumeAfterHoming) {
  if (homingActive && !resumeAfterHoming) return;
  bool inhibit = !driverConfigured || s3MotorInhibited || tmcProtection.disabled();
  if (!inhibit && !ss2k->stepperSafetyReady() && stepper) {
    // Discard any movement submitted while blocked. Reset enable bookkeeping
    // before opening the gate after cadence selected manual enable mode.
    stepper->forceStopAtCurrentPosition();
    stepper->disableOutputs();
    stepper->setAutoEnable(true);
  }
  portENTER_CRITICAL(&enableMux);
  // End the homing bypass atomically with the restored enable policy.
  if (resumeAfterHoming) homingActive = false;
  bool newlyInhibited = inhibit && (!motorInhibited || resumeAfterHoming);
  motorInhibited      = inhibit;
  if (inhibit) digitalWrite(currentBoard.enablePin, HIGH);
  portEXIT_CRITICAL(&enableMux);
  if (newlyInhibited) {
    if (stepper) {
      stepper->forceStopAtCurrentPosition();
      stepper->disableOutputs();  // Also reset auto-enable's cached enable timer.
    }
    SS2K_LOG(MAIN_LOG_TAG, "Motor inhibited: TMC configured=%d, TMC thermal stop=%d, S3 stop=%d; EN held high", driverConfigured, tmcProtection.disabled(), s3MotorInhibited);
  }
}

void driverCommunicationFailed(const char* stage) {
  driverConfigured  = false;
  applyMotorInterlock();
  SS2K_LOG(MAIN_LOG_TAG, "TMC configuration/communication unavailable at %s; EN held high, retry in 10s", stage);
}

bool applyDriverCurrent(bool logChange) {
  int current = ThermalSafety::limitedCurrent(requestedCurrent, tmcProtection.percent(), s3CurrentLimit);
  // Below the smallest high-sensitivity current step, the requested limit is
  // unrepresentable. In particular, rms_current(0) underflows in TMCStepper 0.7.3.
  float minimumCurrent = 1000.0f * 0.180f / (32.0f * 1.41421f * (currentBoard.rSense + 0.02f));
  if (current < ceilf(minimumCurrent)) {
    SS2K_LOG(MAIN_LOG_TAG, "TMC requested current %d mA is below safe library range; motor inhibited", current);
    driverCommunicationFailed("current range");
    return false;
  }
  driver->rms_current(current, HOLD_PWR_SCALER);
  if (logChange)
    SS2K_LOG(MAIN_LOG_TAG, "Stepper current requested=%d mA, applied=%d mA, TMC limit=%d%%, S3 limit=%d%%", requestedCurrent, current, tmcProtection.percent(), s3CurrentLimit);
  return true;
}

void updateTmcTemperature(bool valid, uint32_t status) {
  auto previous = tmcProtection.state;
  // Higher temperature flags also count as hot. OTP may change the OT threshold.
  bool hot      = (status & ((0xFUL << 8) | 0x1UL)) != 0;
  bool shutdown = (status & 0x2UL) != 0;
  tmcProtection.update(valid, hot, shutdown, millis());
  if (previous != tmcProtection.state) {
    switch (tmcProtection.state) {
      case ThermalSafety::TmcState::Normal:
        SS2K_LOG(MAIN_LOG_TAG, "TMC temperature flags cleared; restoring current subject to S3 limit");
        break;
      case ThermalSafety::TmcState::Reduced:
        SS2K_LOG(MAIN_LOG_TAG, "TMC T120/temperature warning asserted; halving motor current, 30s cooldown deadline");
        break;
      case ThermalSafety::TmcState::Disabled:
        SS2K_LOG(MAIN_LOG_TAG, "TMC cooling failed after 30s or OT shutdown asserted; EN held high until temperature flags clear");
        break;
    }
  }
}

constexpr uint8_t TMC2209_OTP_IHOLD_SHIFT      = 21;
constexpr uint32_t TMC2209_OTP_IHOLD_MASK      = 0x03UL << TMC2209_OTP_IHOLD_SHIFT;
constexpr uint32_t TMC2209_OTP_IHOLD_9_PERCENT = 0x01UL << TMC2209_OTP_IHOLD_SHIFT;
constexpr uint16_t TMC2209_OTP_PROGRAM_IHOLD_9 = 0xBD25;  // Magic 0xBD, OTP byte 2, bit 5.

bool recoverTmc2209OperationalConnection(TMC2209Stepper* tmcDriver) {
  if (!homingActive) {
    // test_connection() infers connectivity from DRV_STATUS != 0. Use the
    // fixed chip identity instead, so status/thermal state cannot block the
    // reads needed to release an interlock. Keep EN high during recovery.
    auto probe = TmcUart::probe(*tmcDriver);
    if (probe.valid()) return true;
    SS2K_LOG(MAIN_LOG_TAG, "TMC UART identity failed: IOIN=0x%08lX, CRC error=%d; forcing idle-high recovery", static_cast<unsigned long>(probe.ioin), probe.crcError);
    initializeStepperSerial(true);
    probe = TmcUart::probe(*tmcDriver);
    if (!probe.valid()) {
      SS2K_LOG(MAIN_LOG_TAG, "TMC UART identity recovery failed: IOIN=0x%08lX, CRC error=%d", static_cast<unsigned long>(probe.ioin), probe.crcError);
      return false;
    }
    SS2K_LOG(MAIN_LOG_TAG, "TMC UART recovered");
    return true;
  }

  // Preserve the original connection check during homing.
  uint8_t connectionStatus = tmcDriver->test_connection();
  if (connectionStatus == 0) {
    return true;
  }

  SS2K_LOG(MAIN_LOG_TAG, "TMC UART test failed (%u); forcing idle-high recovery", static_cast<unsigned>(connectionStatus));
  initializeStepperSerial(true);
  connectionStatus = tmcDriver->test_connection();
  if (connectionStatus != 0) {
    SS2K_LOG(MAIN_LOG_TAG, "TMC UART recovery failed (%u)", static_cast<unsigned>(connectionStatus));
    return false;
  }

  SS2K_LOG(MAIN_LOG_TAG, "TMC UART recovered");
  return true;
}

bool verifyTmc2209ConnectionForOtp(TMC2209Stepper* tmcDriver) {
  static uint8_t lastInterfaceCounter = 0;
  static bool interfaceCounterValid   = false;

  uint8_t connectionStatus = tmcDriver->test_connection();
  if (connectionStatus == 0) {
    const uint8_t interfaceCounter = tmcDriver->IFCNT();
    if (tmcDriver->CRCerror) {
      SS2K_LOG(MAIN_LOG_TAG, "TMC IFCNT read failed CRC; forcing idle-high recovery");
    } else if (!interfaceCounterValid) {
      lastInterfaceCounter  = interfaceCounter;
      interfaceCounterValid = true;
      return true;
    } else if (interfaceCounter != lastInterfaceCounter) {
      lastInterfaceCounter = interfaceCounter;
      return true;
    } else {
      SS2K_LOG(MAIN_LOG_TAG, "TMC IFCNT did not increment from %u; forcing idle-high recovery", static_cast<unsigned>(interfaceCounter));
    }
  } else {
    SS2K_LOG(MAIN_LOG_TAG, "TMC UART test failed (%u); forcing idle-high recovery", static_cast<unsigned>(connectionStatus));
  }

  initializeStepperSerial(true);
  connectionStatus = tmcDriver->test_connection();

  if (connectionStatus != 0) {
    SS2K_LOG(MAIN_LOG_TAG, "TMC UART recovery failed (%u)", static_cast<unsigned>(connectionStatus));
    return false;
  }

  lastInterfaceCounter = tmcDriver->IFCNT();
  if (tmcDriver->CRCerror) {
    SS2K_LOG(MAIN_LOG_TAG, "TMC UART recovered, but IFCNT read failed CRC");
    interfaceCounterValid = false;
    return false;
  }
  interfaceCounterValid = true;
  SS2K_LOG(MAIN_LOG_TAG, "TMC UART recovered");
  return true;
}

void programTmc2209LowHoldCurrentOtp(TMC2209Stepper* tmcDriver) {
  uint32_t otpRead        = tmcDriver->OTP_READ();
  const uint32_t otpIhold = otpRead & TMC2209_OTP_IHOLD_MASK;
  if (otpIhold == TMC2209_OTP_IHOLD_9_PERCENT) {
    SS2K_LOG(MAIN_LOG_TAG, "TMC OTP hold current is already programmed to 9%%");
    return;
  }
  if (otpIhold != 0) {
    const uint8_t otpIholdSetting = static_cast<uint8_t>(otpIhold >> TMC2209_OTP_IHOLD_SHIFT);
    SS2K_LOG(MAIN_LOG_TAG, "TMC OTP hold current is already programmed (setting %u); leaving irreversible OTP unchanged", static_cast<unsigned>(otpIholdSetting));
    return;
  }

  SS2K_LOG(MAIN_LOG_TAG, "Programming TMC OTP hold current to 9%%");
  tmcDriver->OTP_PROG(TMC2209_OTP_PROGRAM_IHOLD_9);
  delay(10);
  otpRead = tmcDriver->OTP_READ();

  if ((otpRead & TMC2209_OTP_IHOLD_MASK) != TMC2209_OTP_IHOLD_9_PERCENT) {
    // The datasheet recommends retrying a missing OTP bit with a 100 ms programming time.
    tmcDriver->OTP_PROG(TMC2209_OTP_PROGRAM_IHOLD_9);
    delay(100);
    otpRead = tmcDriver->OTP_READ();
  }

  if ((otpRead & TMC2209_OTP_IHOLD_MASK) == TMC2209_OTP_IHOLD_9_PERCENT) {
    SS2K_LOG(MAIN_LOG_TAG, "TMC OTP hold current programmed and verified at 9%%");
  } else {
    SS2K_LOG(MAIN_LOG_TAG, "TMC OTP hold-current programming failed verification (OTP_READ=0x%06lX)", static_cast<unsigned long>(otpRead & 0xFFFFFFUL));
  }
}

}  // namespace

void SS2K::moveStepper() {
  if (!ss2k->stepperSafetyReady()) return;
  static bool _stepperDir = userConfig->getStepperDir();
  if (stepper) {
    ss2k->stepperIsRunning = stepper->isRunning();
    ss2k->currentPosition  = stepper->getCurrentPosition();
    ergMode->prepareMode();
    if (!ss2k->externalControl) {
      if ((rtConfig->getFTMSMode() == FitnessMachineControlPointProcedure::SetTargetPower)) {
#ifdef ERG_GUARDRAILS
        // don't drive lower out of bounds. This is a final test that should never happen.
        if ((stepper->getCurrentPosition() > rtConfig->getTargetIncline()) && (rtConfig->watts.getValue() < rtConfig->watts.getTarget())) {
          rtConfig->setTargetIncline(stepper->getCurrentPosition() + 1);
        }
        // don't drive higher out of bounds. This is a final test that should never happen.
        if ((stepper->getCurrentPosition() < rtConfig->getTargetIncline()) && (rtConfig->watts.getValue() > rtConfig->watts.getTarget())) {
          rtConfig->setTargetIncline(stepper->getCurrentPosition() - 1);
        }
#endif
        ss2k->targetPosition = rtConfig->getTargetIncline();
      } else if ((rtConfig->getFTMSMode() == FitnessMachineControlPointProcedure::SetTargetResistanceLevel)) {
        ss2k->_resistanceMove();
      } else {
        // Simulation Mode
        ss2k->targetPosition = ss2k->simulationTargetPosition();
      }
    } else {
      // periodically log external control message
      static long int lastTime = millis();
      if (millis() - lastTime > 5000) {
        SS2K_LOG(MAIN_LOG_TAG, "External Control Mode");
        lastTime = millis();
      }
    }

    if (ss2k->syncMode) {
      stepper->stopMove();
      SS2K_LOG(MAIN_LOG_TAG, "Sync Mode");
      stepper->setCurrentPosition(ss2k->targetPosition);
      ss2k->syncMode = false;
    }

    const bool pelotonLimits = ss2k->pelotonIsConnected && !rtConfig->getHomed() && !ss2k->homingFallback && !rtConfig->resistance.getSimulate();
    if (pelotonLimits) {
      // Retain the edge in the shared travel limits: resuming the old gear target
      // as soon as resistance recovers would repeatedly drive back into the edge.
      const int resistance = rtConfig->resistance.getValue();
      // Shared clamps keep one step inside a boundary. Offset the recorded edge
      // accordingly so equality holds position instead of creeping every pass.
      if (resistance <= rtConfig->getMinResistance()) {
        const int64_t minimum = static_cast<int64_t>(ss2k->currentPosition) + (resistance < rtConfig->getMinResistance() ? 20 : 0) - 1;
        if (minimum > rtConfig->getMinStep() && minimum < rtConfig->getMaxStep()) rtConfig->setMinStep(minimum);
      }
      if (resistance >= rtConfig->getMaxResistance()) {
        const int64_t maximum = static_cast<int64_t>(ss2k->currentPosition) - (resistance > rtConfig->getMaxResistance() ? 20 : 0) + 1;
        if (maximum < rtConfig->getMaxStep() && maximum > rtConfig->getMinStep()) rtConfig->setMaxStep(maximum);
      }
    }
    // Keep every target inside the known or provisional range, including a
    // Peloton edge retained above and commands from ERG or external control.
    if (ss2k->targetPosition < rtConfig->getMinStep()) {
      ss2k->targetPosition = rtConfig->getMinStep() + 1;
    } else if (ss2k->targetPosition > rtConfig->getMaxStep()) {
      ss2k->targetPosition = rtConfig->getMaxStep() - 1;
    }

    if (pelotonLimits && ss2k->localGearingSelected()) {
      const int32_t requested = ss2k->gearTargetPosition(rtConfig->getShifterPosition());
      if (requested < rtConfig->getMinStep() || requested > rtConfig->getMaxStep()) {
        // Keep the accepted gear at its guarded position using the existing SIM
        // offset, so a single shift away works after a queued multi-gear move.
        const int64_t offset = static_cast<int64_t>(ss2k->ftmsSimulationOffset) + ss2k->targetPosition - requested;
        if (offset >= INT32_MIN && offset <= INT32_MAX) ss2k->ftmsSimulationOffset = static_cast<int32_t>(offset);
      }
    }

    // If we have a resistance bike attached, slow down when we're close to the limits.
    if (stepper && ss2k->pelotonIsConnected && !rtConfig->getHomed() && !spinBLEServer.spinDownFlag) {
      int speed           = userConfig->getStepperSpeed();
      float resistance    = rtConfig->resistance.getValue();
      float maxResistance = rtConfig->getMaxResistance();

      // Slow down when resistance is within 20% of the lower limit
      if (resistance < (maxResistance * 0.2)) {
        float factor = resistance / (maxResistance * 0.2);
        speed        = static_cast<int>(factor * userConfig->getStepperSpeed());
        if (speed < 500) {
          speed = 500;
        }
        if (ss2k->targetPosition > stepper->getCurrentPosition()) {
          speed = userConfig->getStepperSpeed();
        }
      }

      // Slow down when resistance is within 20% of the upper limit
      if (resistance > (maxResistance * 0.8)) {
        float factor = (maxResistance - resistance) / (maxResistance * 0.2);
        speed        = static_cast<int>(factor * userConfig->getStepperSpeed());
        if (speed < 500) {
          speed = 500;
        }
        if (ss2k->targetPosition < stepper->getCurrentPosition()) {
          speed = userConfig->getStepperSpeed();
        }
      }
      ss2k->updateStepperSpeed(speed);
    }

    stepper->moveTo(ss2k->targetPosition);

    if (rtConfig->cad.getValue() > 1) {
      stepper->enableOutputs();
      stepper->setAutoEnable(false);
    } else {
      stepper->setAutoEnable(true);
    }
    if (_stepperDir != userConfig->getStepperDir()) {  // User changed the config direction of the stepper wires
      _stepperDir = userConfig->getStepperDir();
      while (stepper->isRunning()) {  // Wait until the motor stops running
        delay(100);
      }
      stepper->setDirectionPin(currentBoard.dirPin, _stepperDir);
    }
    ss2k->currentPosition = stepper->getCurrentPosition();
  }
}

void SS2K::_resistanceMove() {
  // Get absolute position for a given resistance percent (0-100)
  if (rtConfig->resistance.getSimulate()) {
    int32_t minPos, maxPos;
    bool usePwr = false;
    if (rtConfig->getHomed() && userConfig->getHMin() != INT32_MIN && userConfig->getHMax() != INT32_MIN) {
      minPos = userConfig->getHMin();
      maxPos = userConfig->getHMax();
    } else if (rtConfig->getMinStep() != -DEFAULT_STEPPER_TRAVEL && rtConfig->getMaxStep() != DEFAULT_STEPPER_TRAVEL) {
      minPos = rtConfig->getMinStep();
      maxPos = rtConfig->getMaxStep();
    } else {  // No good position information. Fallback to using ERG
      minPos = userConfig->getMinWatts();
      maxPos = userConfig->getMaxWatts();
      usePwr = true;
    }
    int resistancePercent = rtConfig->resistance.getTarget();
    if (resistancePercent < 0) resistancePercent = 0;
    if (resistancePercent > 100) resistancePercent = 100;
    int64_t span = (int64_t)maxPos - (int64_t)minPos;
    int32_t pos  = minPos + (int32_t)round((span * resistancePercent) / 100.0f);
    if (usePwr) {  // fallback to using ERG
      rtConfig->watts.setTarget(pos);
      rtConfig->setFTMSMode(FitnessMachineControlPointProcedure::SetTargetPower);
      return;
    }
    rtConfig->setTargetIncline(pos);
  } else {
    static ResistanceControl::Controller controller;
    const auto sample = rtConfig->resistance.getValueSample();
    const float previousDamping = controller.damping();
    rtConfig->setTargetIncline(controller.update(ss2k->getCurrentPosition(), sample.value, rtConfig->resistance.getTarget(), sample.timestamp, millis(),
                                               userConfig->getShiftStep(), userConfig->getERGSensitivity()));
    if (controller.damping() != previousDamping) {
      SS2K_LOG(MAIN_LOG_TAG, "Resistance damping: D=%.1fs target=%d actual=%d", controller.damping(), rtConfig->resistance.getTarget(), sample.value);
    }
  }
  ss2k->targetPosition = rtConfig->getTargetIncline();
}

void SS2K::setupTMCStepperDriver(bool reset) {
  DriverLock lock;
  if (!homingActive) {
    driverConfigured = false;
    applyMotorInterlock();
  }
  if (!driver) {
    driver = new TMC2209Stepper(&stepperSerial, currentBoard.rSense, 0b00);
  }
  const bool initializePulseGenerator = !reset || stepper == nullptr;

  // The pulse generator only owns the ESP32 pulse-generation peripheral; it does
  // not require a responding TMC UART. Initialize it even when the physical
  // driver is absent so runtime setting writes cannot encounter a null object.
  if (initializePulseGenerator) {
    stepper = logicalStepper.attach(pulseStepper.begin(currentBoard.stepPin, guardedEnablePin) ? &pulseStepper : nullptr);
    if (stepper == nullptr) {
      SS2K_LOG(MAIN_LOG_TAG, "Unable to initialize MCPWM/PCNT step generator on pin %u", static_cast<unsigned>(currentBoard.stepPin));
      return;
    }
    stepper->setDirectionPin(currentBoard.dirPin, userConfig->getStepperDir());
    stepper->setEnablePin(currentBoard.enablePin);
    stepper->setAutoEnable(true);
    stepper->setSpeedInHz(DEFAULT_STEPPER_SPEED);
    stepper->setAcceleration(STEPPER_ACCELERATION);
    stepper->setDelayToDisable(65535);
  }

  // Confirm UART reads and writes during setup. Normal temperature polling
  // does not reconfigure or disable a working driver on a missed reply.
  if (!recoverTmc2209OperationalConnection(driver)) {
    if (homingActive) {
      SS2K_LOG(MAIN_LOG_TAG, "Skipping TMC driver setup because UART is unavailable");
    } else {
      driverCommunicationFailed("UART identity");
    }
    return;
  }

  if (!driverBegun && !homingActive) {
    // TMC Driver Setup
    driver->begin();
    if (verifyTmc2209ConnectionForOtp(driver)) {
      programTmc2209LowHoldCurrentOtp(driver);
    } else {
      SS2K_LOG(MAIN_LOG_TAG, "Skipping irreversible TMC OTP programming because IFCNT verification failed");
    }
    driverBegun = true;
  }

  uint8_t setupCounter = 0;
  if (!homingActive) {
    uint32_t status = driver->DRV_STATUS();
    if (driver->CRCerror) {
      driverCommunicationFailed("setup DRV_STATUS (CRC)");
      return;
    }
    SS2K_LOG(MAIN_LOG_TAG, "TMC setup thermal status: DRV_STATUS=0x%08lX", static_cast<unsigned long>(status));
    updateTmcTemperature(true, status);
    setupCounter = driver->IFCNT();
    if (driver->CRCerror) {
      driverCommunicationFailed("setup IFCNT before write (CRC)");
      return;
    }
    driver->GSTAT(1);  // Acknowledge reset; later resets trigger reconfiguration.
  }
  driver->pdn_disable(true);       // Use PDN pin to enable UART communication instead of grounding signal
  driver->mstep_reg_select(true);  // Use register instead of ms1&ms2 pins for microstep selection
  driver->microsteps(MotorStepper::microsteps);  // LogicalStepper preserves quarter-step firmware units.
  driver->iholddelay(5);           // Controls the number of clock cycles for motor power down after standstill is detected
  driver->TPOWERDOWN(16);          // delay until hold current (0-255). 255 = 5.6s, 2 is minimum for StealthChop.
  driver->toff(5);                 // needs >0 for driver enable. 1-15 controls duration of slow decay phase of pwm.
  configuringDriver = true;
  this->updateStealthChop();
  configuringDriver = false;
  this->updateStepperSpeed();
  if (homingActive) {
    // Preserve the original between-tap restore: no EN/queue changes, thermal
    // reads, current derating or added IFCNT checks during homing.
    this->updateStepperPower();
    this->setCurrentPosition(stepper->getCurrentPosition());
    return;
  }
  requestedCurrent = userConfig->getStepperPower();
  if (!applyDriverCurrent(true)) return;
  uint8_t finalCounter  = driver->IFCNT();
  if (driver->CRCerror || finalCounter == setupCounter) {
    SS2K_LOG(MAIN_LOG_TAG, "TMC setup writes not acknowledged: IFCNT %u -> %u, read error=%d; retry in 10s", setupCounter, finalCounter, driver->CRCerror);
    driverCommunicationFailed("setup write acknowledgement");
    return;
  }
  driverConfigured = true;
  applyMotorInterlock();
  SS2K_LOG(MAIN_LOG_TAG, "TMC setup complete; UART reads and writes working");
  this->setCurrentPosition(stepper->getCurrentPosition());
}

bool SS2K::stepperSafetyReady() {
  portENTER_CRITICAL(&enableMux);
  bool ready = homingActive || !motorInhibited;
  portEXIT_CRITICAL(&enableMux);
  return ready;
}

void SS2K::updateHardwareSafety() {
  DriverLock lock(false);
  if (!lock.locked() || homingActive) return;
  checkHardwareSafety();
}

void SS2K::updateDriverSafety(int s3Percent, bool s3Disabled) {
  DriverLock lock;
  if (homingActive) return;
  bool limitChanged = s3CurrentLimit != s3Percent;
  s3CurrentLimit    = s3Percent;
  // Apply an S3 temperature stop immediately, independently of TMC telemetry.
  if (s3Disabled) {
    s3MotorInhibited = true;
    applyMotorInterlock();
  }
  s3MotorInhibited = s3Disabled;
  if (!driverConfigured) {
    SS2K_LOG(MAIN_LOG_TAG, "Retrying TMC setup with motor inhibited");
    setupTMCStepperDriver(true);
    return;
  }
  uint32_t status = driver->DRV_STATUS();
  bool valid      = !driver->CRCerror;
  auto previous   = tmcProtection.state;
  updateTmcTemperature(valid, status);
  // Close promptly on overtemperature. A missed read alone is not a motor fault.
  if (tmcProtection.disabled()) applyMotorInterlock();
  if (!valid) {
    SS2K_LOG(MAIN_LOG_TAG, "TMC temperature read failed; keeping previous thermal state, retry in 10s");
  }
  uint8_t resetStatus = driver->GSTAT();
  if (driver->CRCerror) {
    SS2K_LOG(MAIN_LOG_TAG, "TMC reset-status read failed; keeping driver configured, retry in 10s");
  } else if (resetStatus & 1) {
    SS2K_LOG(MAIN_LOG_TAG, "TMC reset detected; reapplying complete configuration");
    setupTMCStepperDriver(true);
    return;
  }
  if ((limitChanged || previous != tmcProtection.state) && !applyDriverCurrent(true)) return;
  bool wasReady = stepperSafetyReady();
  applyMotorInterlock();
  if (!wasReady && stepperSafetyReady()) SS2K_LOG(MAIN_LOG_TAG, "Motor thermal stop cleared; resuming with current limit");
}

static int lastHomingSgThreshold = 0;

static int getScaledHomingSensitivity() { return round(userConfig->getHomingSensitivity() * currentBoard.homingSensitivityScaler); }

static HomingSgBaseline getHomingSgBaseline() {
  int samples[HOMING_SG_SAMPLE_COUNT];
  int totalSgResult  = 0;
  int minSampleIndex = 0;
  int maxSampleIndex = 0;

  for (int i = 0; i < HOMING_SG_SAMPLE_COUNT; i++) {
    samples[i] = driver->SG_RESULT();
    if (samples[i] == 0) {
      delay(30);
      samples[i] = driver->SG_RESULT();
    }
    totalSgResult += samples[i];
    if (samples[i] < samples[minSampleIndex]) minSampleIndex = i;
    if (samples[i] > samples[maxSampleIndex]) maxSampleIndex = i;
    delay(30);
  }

  int trimmedTotal = totalSgResult - samples[minSampleIndex] - samples[maxSampleIndex];
  int trimmedCount = HOMING_SG_SAMPLE_COUNT - 2;
  int trimmedMin   = INT_MAX;
  int trimmedMax   = INT_MIN;

  for (int i = 0; i < HOMING_SG_SAMPLE_COUNT; i++) {
    if (i == minSampleIndex || i == maxSampleIndex) continue;
    if (samples[i] < trimmedMin) trimmedMin = samples[i];
    if (samples[i] > trimmedMax) trimmedMax = samples[i];
  }

  int configuredSensitivity = getScaledHomingSensitivity();
  int threshold             = round(trimmedTotal / (float)trimmedCount);
  int normalLowDrop         = threshold - trimmedMin;
  int measuredSensitivity   = max(configuredSensitivity, normalLowDrop + max(configuredSensitivity / 2, HOMING_SG_MIN_SAMPLE_MARGIN));
  int maxSensitivity        = min(HOMING_MAX_SENSITIVITY, max(threshold, 1));
  measuredSensitivity       = constrain(measuredSensitivity + 10, 1, maxSensitivity);
  SS2K_LOG(MAIN_LOG_TAG, "Homing SG baseline used %d/%d trimmed samples. Dropped: %d/%d, Spread: %d-%d, measured sensitivity: %d", trimmedCount, HOMING_SG_SAMPLE_COUNT,
           samples[minSampleIndex], samples[maxSampleIndex], trimmedMin, trimmedMax, measuredSensitivity);
  return {threshold, measuredSensitivity};
}

/**
 * @brief Private helper function to find a single end stop using StallGuard.
 * @param moveForward True to move forward to find the max end stop, false to move backward for the min.
 */
bool SS2K::_findEndStop(bool moveForward) {
  unsigned long timeoutTimer = millis();

  // --- SETUP DRIVER FOR SENSORLESS HOMING ---
  // Use very low power for sensitive stall detection
  updateStealthChop(false);
  updateStepperPower(userConfig->getStepperPower() * PWR_SCALER_FOR_HOMING);  // Use reduced power for homing. This prevents a stuck knob, we can free it using higher power.
  updateStepperSpeed(1500);                                                   // Use a slow-medium speed for homing

  // Start the motor moving in the specified direction
  if (moveForward) {
    stepper->runForward();
  } else {
    stepper->runBackward();
  }

  // Wait for the motor to reach a stable speed before sampling
  delay(300);

  const HomingSgBaseline baseline = getHomingSgBaseline();
  lastHomingSgThreshold = baseline.threshold;

  SS2K_LOG(MAIN_LOG_TAG, "Homing %s. Stable Threshold: %d, Sensitivity: %d", moveForward ? "forward (max)" : "backward (min)", baseline.threshold, baseline.sensitivity);
  SS2K_LOG(MAIN_LOG_TAG, "pos: %d", stepper->getCurrentPosition());

  unsigned long lastLogTime = millis() - LOG_INTERVAL;  // Initialize last log time
  while ((millis() - timeoutTimer) < HOME_TIMEOUT) {
    delay(5);
    // Allow user to abort the homing process with a shift
    if (rtConfig->getShifterPosition() != ss2k->lastShifterPosition) {
      SS2K_LOG(MAIN_LOG_TAG, "Homing aborted by user.");
      stepper->forceStop();
      setupTMCStepperDriver(true);  // Restore normal driver settings
      return false;
    }

    int currentSgResult = driver->SG_RESULT();
    // if zero detected, wait 10ms and sample again.
    if (currentSgResult == 0) {
      delay(10);
      currentSgResult = driver->SG_RESULT();
    }

    // Periodically log the status for tuning
    if (millis() - lastLogTime > LOG_INTERVAL) {
      SS2K_LOG(MAIN_LOG_TAG, "Homing... Current SG: %d, Baseline: %d, Target: < %d", currentSgResult, baseline.threshold, baseline.threshold - baseline.sensitivity);
      SS2K_LOG(MAIN_LOG_TAG, "pos: %d", stepper->getCurrentPosition());
      lastLogTime = millis();
      if (moveForward) fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_StopPedaling);
    }

    // Check for the stall condition
    if (currentSgResult < (baseline.threshold - baseline.sensitivity)) {
      int32_t stallPosition = stepper->getCurrentPosition();
      stepper->forceStop();
      SS2K_LOG(MAIN_LOG_TAG, "Stall detected! SG dropped to %d. Threshold: %d", currentSgResult, baseline.threshold - baseline.sensitivity);
      SS2K_LOG(MAIN_LOG_TAG, "pos: %d", stallPosition);
      delay(100);                   // Let motor settle
      setupTMCStepperDriver(true);  // Restore normal driver settings
      return true;
    }
  }
  // If we get here, the loop timed out
  int32_t timeoutPosition = stepper->getCurrentPosition();
  stepper->forceStop();
  SS2K_LOG(MAIN_LOG_TAG, "Homing timed out!");
  SS2K_LOG(MAIN_LOG_TAG, "pos: %d", timeoutPosition);
  setupTMCStepperDriver(true);  // Restore normal driver settings
  return false;
}

void SS2K::syncFtmsPosition() {
  static FtmsCalibration::DriftGuard guard;
  const auto sample = rtConfig->resistance.getValueSample();
  const uint32_t now = millis();
  DriverLock lock(false);
  if (!lock.locked()) { guard.interrupt(); return; }
  const uint8_t mode = rtConfig->getFTMSMode();
  const bool positionMode = mode == FitnessMachineControlPointProcedure::SetTargetPower || mode == FitnessMachineControlPointProcedure::SetTargetResistanceLevel;
  const int32_t desired = positionMode ? rtConfig->getTargetIncline() : simulationTargetPosition();
  const int32_t current = stepper ? stepper->getCurrentPosition() : 0;
  const bool eligible = stepper && rtConfig->getHomed() && !homingActive && !isUpdating && !spinBLEServer.spinDownFlag && !ergMode->isTableSeeking() &&
                        !externalControl && !syncMode && !sample.simulate && stepperSafetyReady() && !stepper->isRunning() &&
                        desired == current && targetPosition == current && userConfig->getHMin() == 0 && (positionMode || localGearingSelected()) &&
                        powerTable->ftmsCalibration.matches(FtmsCalibration::identity(userConfig->getConnectedPowerMeter(), userConfig->getStepperDir()),
                                                            userConfig->getHMax());
  // Direction of the last motor travel before this pass, for the sync log (the map holds downward crossings).
  static int32_t lastPosition = current;
  static int lastDirection    = 0;
  if (current != lastPosition) lastDirection = current > lastPosition ? 1 : -1;
  lastPosition = current;
  const int delta = guard.correction(powerTable->ftmsCalibration, now, sample.timestamp, sample.value, current, eligible);
  static uint32_t lastSyncLog = 0;
  if (!delta && rtConfig->getHomed() && powerTable->ftmsCalibration.valid() && now - lastSyncLog >= FtmsCalibration::INTERVAL_MS) {
    lastSyncLog = now;
    SS2K_LOG(MAIN_LOG_TAG, "FTMS sync check: resistance=%d steps=%d eligible=%d state=%s", sample.value, current, eligible, guard.reason());
  }
  if (!delta) return;
  const int64_t corrected = static_cast<int64_t>(current) + delta;
  const int64_t offset = static_cast<int64_t>(ftmsSimulationOffset) + delta;
  if (corrected <= rtConfig->getMinStep() || corrected >= rtConfig->getMaxStep() || offset < INT32_MIN || offset > INT32_MAX) return;
  // Rebase all active position owners together. In simulation, retain the
  // current gear's physical setting; its next command must not undo this sync.
  stepper->setCurrentPosition(static_cast<int32_t>(corrected));
  currentPosition = targetPosition = static_cast<int32_t>(corrected);
  ftmsSimulationOffset = static_cast<int32_t>(offset);
  if (positionMode) rtConfig->setTargetIncline(static_cast<int32_t>(corrected));
  ++powerTable->positionEpoch;
  lastPosition = currentPosition;  // The rebase is not motor travel.
  // A deadband-edge correction of up to TABLE_TRUST_SYNC_LEVELS (TABLE_TRUST_SYNC_LEVELS_DOWN when negative: the table
  // then reads high, and a climb would overshoot by it) keeps the power table trusted: a direct seek lands within about
  // that far and PID finishes it. Dropping trust made the next effort climb in 30% steps with 2.5 s power waits: on
  // Nov 29 a -269-step sync (1.2 levels) 4 s before a 378 W effort took it ~25 s to arrive. A rebase never keeps it.
  const int64_t levelSteps = powerTable->ftmsCalibration.stepsPerLevel();
  const bool keepTrust     = levelSteps > 0 && !guard.rebased() && delta <= FtmsCalibration::TABLE_TRUST_SYNC_LEVELS * levelSteps &&
                             delta >= -FtmsCalibration::TABLE_TRUST_SYNC_LEVELS_DOWN * levelSteps;
  if (!keepTrust) ergMode->resetTableConfidence();
  SS2K_LOG(MAIN_LOG_TAG, "FTMS position sync: resistance=%d resistance2=%d lastMove=%s steps=%d->%d correction=%d (%s, no motor move, table %s)", sample.value,
           guard.resistance2(), lastDirection > 0 ? "up" : (lastDirection < 0 ? "down" : "none"), current, currentPosition, delta,
           guard.rebased() ? "rebased to map" : "to deadband edge", keepTrust ? "trust kept" : "untrusted");
}

void SS2K::_findFTMSHome(bool bothDirections) {
  // These progress phrases are parsed by the companion calibration widgets.
  SS2K_LOG(MAIN_LOG_TAG, "Starting FTMS Homing...");
  SS2K_LOG(MAIN_LOG_TAG, "FTMS homing request: both=%d resistance=%d range=%d-%d savedMax=%d", bothDirections, rtConfig->resistance.getValue(),
           rtConfig->resistance.getMin(), rtConfig->resistance.getMax(), userConfig->getHMax());
  rtConfig->setHomed(false);
  struct HomingIO {
    int shifterPosition;
    uint32_t source;
    bool searchingMax = false;
    int targetResistance = 10;
    uint32_t lastLog = 0;
    uint32_t lastMoveLog = 0;
    uint32_t now() { return millis(); }
    Measurement::ValueSample sample() { return rtConfig->resistance.getValueSample(); }
    int32_t position() { return stepper->getCurrentPosition(); }
    bool moving() { return stepper->isRunning(); }
    bool cancelled() {
      return rtConfig->getShifterPosition() != shifterPosition ||
             FtmsCalibration::identity(userConfig->getConnectedPowerMeter(), userConfig->getStepperDir()) != source;
    }
    void stop() { stepper->forceStop(); }
    void logProgress() {
      SS2K_LOG(MAIN_LOG_TAG, "Homing to %s Resistance... Current: %d, Target: %d, pos: %d", searchingMax ? "Max" : "Min", sample().value,
               targetResistance, position());
      lastLog = now();
    }
    void setBoundaryTarget(int target) {
      targetResistance = target;
      logProgress();
    }
    bool moveTo(int32_t target, int speed) {
      if (now() - lastMoveLog >= LOG_INTERVAL) {
        SS2K_LOG(MAIN_LOG_TAG, "FTMS seek: resistance=%d position=%d target=%d speed=%d", sample().value, position(), target, speed);
        lastMoveLog = now();
      }
      ss2k->updateStepperSpeed(speed);
      return stepper->moveTo(target) == 0;
    }
    void poll() {
      delay(5);
      ss2k->setCurrentPosition(position());
      if (now() - lastLog > LOG_INTERVAL) {
        logProgress();
        // The companion interprets this status as minimum found / seeking max.
        if (searchingMax) fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_StopPedaling);
      }
    }
  } io{ss2k->lastShifterPosition, FtmsCalibration::identity(userConfig->getConnectedPowerMeter(), userConfig->getStepperDir())};

  auto fail = [&]() {
    if (io.cancelled()) SS2K_LOG(MAIN_LOG_TAG, "Homing aborted by user.");
    rtConfig->setHomed(false);
    stepper->forceStop();
    while (stepper->isRunning()) delay(5);
    ss2k->setCurrentPosition(stepper->getCurrentPosition());
    ss2k->setTargetPosition(ss2k->getCurrentPosition());
    rtConfig->setTargetIncline(ss2k->getCurrentPosition());
    setupTMCStepperDriver(true);
    SS2K_LOG(MAIN_LOG_TAG, "FTMS homing failed or aborted. Calibration was not saved.");
  };

  // Only the interior 1..99 levels are required; advertised 0/100 are optional.
  if (!FtmsHoming::supportsRange(rtConfig->resistance.getMin(), rtConfig->resistance.getMax())) {
    SS2K_LOG(MAIN_LOG_TAG, "FTMS transition homing requires the 1-99 interior of the 0-100 resistance scale.");
    fail();
    return;
  }
  const bool requestedFull = bothDirections;
  if (!bothDirections && !powerTable->loadFtmsCalibration()) {
    SS2K_LOG(MAIN_LOG_TAG, "PTAB has no matching FTMS map; performing full FTMS calibration.");
    bothDirections = true;
    fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_SpinDownRequested);
  }
  FtmsHoming::Search<HomingIO> search(io, userConfig->getShiftStep(), userConfig->getERGSensitivity());
  int32_t minimum, maximum;
  auto searchFailed = [&]() {
    auto sample = io.sample();
    SS2K_LOG(MAIN_LOG_TAG, "FTMS homing failure: %s; resistance=%d simulated=%d age=%lu ms position=%d", FtmsHoming::failureName(search.failure()), sample.value,
             sample.simulate, static_cast<unsigned long>(io.now() - sample.timestamp), io.position());
    if (search.failure() == FtmsHoming::Failure::Timeout) SS2K_LOG(MAIN_LOG_TAG, "Homing timed out!");
    fail();
    return false;
  };
  auto findEndpoint = [&](bool upper, int32_t& endpoint) { return search.endpoint(upper, endpoint) || searchFailed(); };
  FtmsCalibration::Map calibration;
  if (bothDirections) {
    if (!findEndpoint(false, minimum)) return;
  } else if (!search.recover(powerTable->ftmsCalibration, minimum)) {
    searchFailed();
    return;
  }
  SS2K_LOG(MAIN_LOG_TAG, "Min position found: 0 (FTMS origin: %d)", minimum);
  if (bothDirections) {
    io.searchingMax = true;
    io.setBoundaryTarget(90);
    fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_StopPedaling);
    if (!findEndpoint(true, maximum)) return;
    const int64_t measuredRange = static_cast<int64_t>(maximum) - minimum;
    if (measuredRange <= 0 || measuredRange > INT32_MAX) { fail(); return; }
    // Keep the app in its post-minimum phase while collecting the sparse map.
    for (int i = FtmsCalibration::COUNT - 1; i >= 0; --i) {
      int32_t reference;
      const int scale = static_cast<int>(measuredRange / 100);
      if (!search.reference(FtmsCalibration::FIRST + i * FtmsCalibration::GAP, reference, calibration.level2[i], scale)) {
        searchFailed();
        return;
      }
      int64_t coordinate = static_cast<int64_t>(reference) - minimum;
      if (coordinate <= 0 || coordinate > INT32_MAX) { fail(); return; }
      calibration.position[i] = static_cast<int32_t>(coordinate);
      SS2K_LOG(MAIN_LOG_TAG, "FTMS map sample: resistance=%.1f position=%d travel=%.1f%%", calibration.level2[i] / 2.0,
               calibration.position[i], 100.0 * coordinate / measuredRange);
    }
  }
  int64_t range = bothDirections ? static_cast<int64_t>(maximum) - minimum : userConfig->getHMax();
  if (range <= 0 || range > INT32_MAX || io.cancelled()) {
    fail();
    return;
  }
  if (bothDirections) {
    calibration.maximum = static_cast<int32_t>(range);
    calibration.source = io.source;
    if (!calibration.valid()) { fail(); return; }
  }

  // Rebase only after all requested measurements succeeded. The motor is stopped
  // at a measured interior point; zero is a virtual, extrapolated coordinate.
  int64_t rebased = static_cast<int64_t>(stepper->getCurrentPosition()) - minimum;
  if (rebased < 0 || rebased > range || rebased > INT32_MAX) {
    fail();
    return;
  }
  stepper->setCurrentPosition(static_cast<int32_t>(rebased));
  ss2k->setCurrentPosition(static_cast<int32_t>(rebased));
  rtConfig->setMinStep(0);
  rtConfig->setMaxStep(static_cast<int32_t>(range));
  if (bothDirections) {
    // A legacy migration adds metadata without discarding existing watt data.
    if (requestedFull && !userConfig->getPTab4Pwr()) powerTable->clearRuntime();
    powerTable->ftmsCalibration = calibration;
  }
  setupTMCStepperDriver(true);
  rtConfig->setHomed(true);
  if (bothDirections) {
    // Load legacy watts without writing anything until the final atomic save.
    if (!powerTable->_hasBeenLoadedThisSession) powerTable->_manageSaveState(false, false);
    if (!powerTable->_save()) { fail(); return; }
    userConfig->setHMin(0);
    userConfig->setHMax(static_cast<int32_t>(range));
    userConfig->saveToLittleFS();
    SS2K_LOG(MAIN_LOG_TAG, "Max Position found: %d", static_cast<int32_t>(range));
  }
  ss2k->setTargetPosition(static_cast<int32_t>(rebased));
  ++powerTable->positionEpoch;
  rtConfig->setTargetIncline(0);
  ss2k->homingFallback = false;
  resetStartingGear();
  // Homing establishes the gear origin. Queue the selected gear's absolute
  // offset from zero; normal motor control applies it after homing exits and
  // restores its safety policy. Ride-time synchronization may add an offset
  // later, but must not redefine where the starting gear is at each home.
  ss2k->ftmsSimulationOffset = 0;
  if (localGearingSelected()) ss2k->setTargetPosition(simulationTargetPosition());
  else rtConfig->setTargetIncline(static_cast<int32_t>(rebased));
  SS2K_LOG(MAIN_LOG_TAG, "FTMS homing complete: estimated zero=%d, range=%d steps", minimum, static_cast<int32_t>(range));
  SS2K_LOG(MAIN_LOG_TAG, "Homing procedure complete.");
}

void SS2K::useUnhomedFallback() {
  // The failed search may have moved or rebased the motor. Establish a fresh
  // local origin while stopped; neither saved bounds nor old watts are valid here.
  if (stepper) {
    stepper->forceStop();
    while (stepper->isRunning()) delay(5);
    stepper->setCurrentPosition(0);
  }
  currentPosition = targetPosition = 0;
  stepperIsRunning = false;
  homingFallback = true;
  externalControl = syncMode = false;
  ftmsSimulationOffset = 0;
  rtConfig->setHomed(false);
  rtConfig->setMinStep(-DEFAULT_STEPPER_TRAVEL);
  rtConfig->setMaxStep(DEFAULT_STEPPER_TRAVEL);
  rtConfig->setFTMSMode(FitnessMachineControlPointProcedure::SetIndoorBikeSimulationParameters);
  rtConfig->setTargetIncline(0);
  powerTable->clearRuntime();
  ergMode->resetTableConfidence();
  legacyShifterPosition = 0;
  localGearingActive = localGearingSelected();
  resetStartingGear();
  SS2K_LOG(MAIN_LOG_TAG, "Homing unavailable; using Unlimited gearing and temporary power-table limits. Saved calibration retained.");
}

void SS2K::goHome(bool bothDirections) {
  HomingSafetyPause safetyPause;
  // Every unsuccessful exit takes the same rideable fallback, including early
  // returns and FTMS save failures. Preserve persisted calibration settings.
  struct HomingOutcome {
    int32_t savedMin = userConfig->getHMin();
    int32_t savedMax = userConfig->getHMax();
    ~HomingOutcome() {
      if (!rtConfig->getHomed()) {
        userConfig->setHMin(savedMin);
        userConfig->setHMax(savedMax);
        ss2k->useUnhomedFallback();
      }
    }
  } outcome;
  SS2K_LOG(MAIN_LOG_TAG, "Starting homing procedure...");
  // Only shifts made during homing should abort it. Clear any pending delta that the
  // shift modifier never got to consume (it is skipped while spinDownFlag is set).
  ss2k->lastShifterPosition = rtConfig->getShifterPosition();
  ss2k->ftmsSimulationOffset = 0;
  rtConfig->setHomed(false);
  // Startup/low-stop homing only recovers the existing table's origin. Keep
  // incoming custom-characteristic rows and their pending save intact.
  if (bothDirections) {
    powerTable->clearRuntime(userConfig->getPTab4Pwr());
  } else {
    ++powerTable->positionEpoch;
  }
  ergMode->resetTableConfidence();
  // Wired Peloton resistance is useful for control, but home it with the faster
  // mechanical end stops, including when an external BLE power meter is selected.
  const bool useFTMSHoming = !ss2k->pelotonIsConnected && !rtConfig->resistance.getSimulate() &&
                             strcmp(userConfig->getConnectedPowerMeter(), NONE) != 0 && rtConfig->resistance.getMax() > 0;
  if (bothDirections) {
    fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_SpinDownRequested);
  }

  if (!stepper) {
    SS2K_LOG(MAIN_LOG_TAG, "Homing unavailable because the stepper pulse generator is not initialized.");
    fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_Error);
    return;
  }

  // if we're using real resistance from a FTMS bike, find those values for the reported min and max resistance instead of using hard stops.
  if (useFTMSHoming) {
    ss2k->_findFTMSHome(bothDirections);
    if (rtConfig->getHomed()) {
      fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_Success);
    } else {
      fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_Error);
    }
    // An FTMS abort/failure must not start a different, mechanical homing run.
    return;
  }

  if (!currentBoard.homingSupported) {
    SS2K_LOG(MAIN_LOG_TAG, "Homing is not supported by this board.");
    fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_Error);
    return;
  }

  const int32_t homingBackoffSteps = (userConfig->getShiftStep() > DEFAULT_SHIFT_STEP ? userConfig->getShiftStep() : DEFAULT_SHIFT_STEP) * 2;

  auto backOffEndStop = [&](bool moveForward, bool recovery = false) {
    int32_t backoffSteps = recovery ? homingBackoffSteps * HOMING_RECOVERY_BACKOFF_MULT : homingBackoffSteps;
    if (recovery) updateStepperPower(userConfig->getStepperPower());
    stepper->move(moveForward ? -backoffSteps : backoffSteps, true);
    if (recovery) updateStepperPower(userConfig->getStepperPower() * PWR_SCALER_FOR_HOMING);
  };

  auto findStableEndStop = [&](bool moveForward, const char* endStopName) -> bool {
    int32_t previousPosition = 0;
    bool havePrevious        = false;
    bool haveBaseThreshold   = false;
    int baseThreshold        = 0;
    int stableTapCount       = 0;
    int requiredStableTaps   = 2;

    for (int attempt = 1; attempt <= HOMING_TAP_MAX_ATTEMPTS; attempt++) {
      if (!ss2k->_findEndStop(moveForward)) {
        SS2K_LOG(MAIN_LOG_TAG, "%s end stop search failed on tap %d/%d.", endStopName, attempt, HOMING_TAP_MAX_ATTEMPTS);
        return false;
      }

      int32_t foundPosition  = stepper->getCurrentPosition();
      int thresholdDelta     = abs(lastHomingSgThreshold - baseThreshold);
      int thresholdReference = max(abs(baseThreshold), 1);
      if (haveBaseThreshold && (thresholdDelta * 100) > (thresholdReference * HOMING_SG_MAX_THRESHOLD_DRIFT)) {
        SS2K_LOG(MAIN_LOG_TAG, "%s homing SG threshold drifted from %d to %d. Recovering from possible stalled baseline.", endStopName, baseThreshold, lastHomingSgThreshold);
        backOffEndStop(moveForward, true);
        haveBaseThreshold  = false;
        havePrevious       = false;
        stableTapCount     = 0;
        requiredStableTaps = 2;
        continue;
      }

      if (!haveBaseThreshold) {
        baseThreshold     = lastHomingSgThreshold;
        haveBaseThreshold = true;
      }

      if (havePrevious) {
        int32_t tapDelta = abs(foundPosition - previousPosition);
        SS2K_LOG(MAIN_LOG_TAG, "%s end stop tap %d/%d found %d, previous %d, delta %d steps", endStopName, attempt, HOMING_TAP_MAX_ATTEMPTS, foundPosition, previousPosition,
                 tapDelta);
        if (tapDelta <= HOMING_TAP_TOLERANCE) {
          stableTapCount++;
          if (stableTapCount >= requiredStableTaps) {
            SS2K_LOG(MAIN_LOG_TAG, "%s end stop stable with %d consecutive taps within %d steps.", endStopName, stableTapCount, HOMING_TAP_TOLERANCE);
            return true;
          }
        } else {
          if (attempt == 2) requiredStableTaps = HOMING_TAP_REQUIRED_STABLE;
          stableTapCount = 1;
        }
      } else {
        SS2K_LOG(MAIN_LOG_TAG, "%s end stop tap %d/%d found %d", endStopName, attempt, HOMING_TAP_MAX_ATTEMPTS, foundPosition);
        stableTapCount = 1;
      }

      previousPosition = foundPosition;
      havePrevious     = true;
      if (attempt < HOMING_TAP_MAX_ATTEMPTS) backOffEndStop(moveForward);
    }

    SS2K_LOG(MAIN_LOG_TAG, "%s end stop did not stabilize within %d taps.", endStopName, HOMING_TAP_MAX_ATTEMPTS);
    return false;
  };

  // --- FIND MIN END STOP (Mandatory) ---
  // First, back off the limit in case we are already there
  backOffEndStop(false);
  if (!findStableEndStop(false, "Min")) {
    setupTMCStepperDriver(true);
    rtConfig->setHomed(false);
    fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_Error);
    return;
  }
  stepper->move(userConfig->getShiftStep(), true);  // Back off the end stop slightly
  stepper->setCurrentPosition(0);
  ss2k->setTargetPosition(0);
  rtConfig->setMinStep(0);
  SS2K_LOG(MAIN_LOG_TAG, "Min position found and set to 0.");

  // --- FIND MAX END STOP (Optional) ---
  if (bothDirections) {
    fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_StopPedaling);
    if (!findStableEndStop(true, "Max")) {
      setupTMCStepperDriver(true);
      rtConfig->setHomed(false);
      fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_Error);
      return;
    }
    rtConfig->setMaxStep(stepper->getCurrentPosition() - userConfig->getShiftStep());
    SS2K_LOG(MAIN_LOG_TAG, "Max Position found: %d", rtConfig->getMaxStep());
  }

  if (!bothDirections) rtConfig->setMaxStep(userConfig->getHMax());
  if (rtConfig->getMaxStep() <= rtConfig->getMinStep()) {
    setupTMCStepperDriver(true);
    SS2K_LOG(MAIN_LOG_TAG, "Homing failed. Invalid range. Min:%d Max:%d", rtConfig->getMinStep(), rtConfig->getMaxStep());
    fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_Error);
    return;
  }

  // Retire an old mechanical table only after both endpoints are confirmed.
  // A failed search must leave it intact, but a successful full recalibration
  // must not reload old coordinates on the next boot before new watts are saved.
  if (bothDirections && !userConfig->getPTab4Pwr() && !powerTable->reset()) {
    setupTMCStepperDriver(true);
    SS2K_LOG(MAIN_LOG_TAG, "Homing failed. Could not reset the saved power table.");
    fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_Error);
    return;
  }

  rtConfig->setHomed(true);
  setupTMCStepperDriver(true);  // Restore normal driver settings
  ss2k->setTargetPosition(0);
  stepper->moveTo(0);
  if (bothDirections) fitnessMachineService.spinDown(FitnessMachineStatus::SpinDown_Success);

  // --- FINALIZE AND SAVE ---
  if (bothDirections) {
    userConfig->setHMin(rtConfig->getMinStep());
    userConfig->setHMax(rtConfig->getMaxStep());
    userConfig->saveToLittleFS();
  }
  SS2K_LOG(MAIN_LOG_TAG, "Homing procedure complete.");
  if (rtConfig->getHomed()) {
    ss2k->homingFallback = false;
    resetStartingGear();
  }
}

// Applies current power to driver
void SS2K::updateStepperPower(int pwr) {
  DriverLock lock;
  requestedCurrent = (pwr == 0) ? userConfig->getStepperPower() : pwr;
  if (homingActive) {
    // Original homing current path, including its operational UART recovery.
    if (driver == nullptr || !recoverTmc2209OperationalConnection(driver)) {
      SS2K_LOG(MAIN_LOG_TAG, "Skipping stepper power update because TMC UART is unavailable");
      return;
    }
    uint16_t rmsPwr = requestedCurrent;
    driver->rms_current(rmsPwr, HOLD_PWR_SCALER);
    SS2K_LOG(MAIN_LOG_TAG, "Stepper power is now %d mA (driver setpoint %d mA)", rmsPwr, driver->rms_current());
    return;
  }
  if (!driverConfigured) return;  // The 10s recovery path applies full setup.
  applyDriverCurrent(true);
}

// Applies current StealthChop to driver
void SS2K::updateStealthChop(bool coolStepEnabled) {
  DriverLock lock;
  if (driver == nullptr || (!homingActive && !driverConfigured && !configuringDriver)) {
    SS2K_LOG(MAIN_LOG_TAG, "Skipping StealthChop update because the TMC driver is not initialized");
    return;
  }

  bool stealthChopEnabled = userConfig->getStealthChop();
  driver->en_spreadCycle(!stealthChopEnabled);
  driver->pwm_autoscale(stealthChopEnabled);
  driver->pwm_autograd(stealthChopEnabled);

  // Reuse homing sensitivity as CoolStep load tolerance when StealthChop is active.
  uint8_t coolstepTolerance = (uint8_t)constrain(userConfig->getHomingSensitivity(), 0, 255);
  if (stealthChopEnabled && coolStepEnabled) {
    driver->SGTHRS(coolstepTolerance);
    driver->semin(1);  // Enable CoolStep
    driver->seup(1);
    driver->sedn(1);
    driver->semax((uint8_t)constrain((coolstepTolerance / 16) + 1, 1, 15));
    driver->seimin(false);
  } else {
    driver->semin(0);  // Disable CoolStep
    driver->SGTHRS(0);
  }

  SS2K_LOG(MAIN_LOG_TAG, "StealthChop:%d CoolStep:%d SGTHRS:%d", stealthChopEnabled, stealthChopEnabled && coolStepEnabled, coolstepTolerance);
}

// Applies userconfig stepper speed if speed not specified
/**
 * @brief Updates the speed of the stepper motor.
 *
 * This function updates the speed of the stepper motor to the specified value.
 * If the provided speed is 0, it retrieves the speed from the user configuration.
 * The function also includes a tolerance check to avoid unnecessary updates if
 * the current speed is within 5 units of the target speed.
 *
 * @param speed The desired speed for the stepper motor. If 0, the speed is retrieved from user configuration.
 */
void SS2K::updateStepperSpeed(int speed) {
  if (stepper == nullptr) {
    SS2K_LOG(MAIN_LOG_TAG, "Skipping stepper speed update because the pulse generator is unavailable");
    return;
  }

  if (speed == 0) {
    speed = userConfig->getStepperSpeed();
  }
  int s = stepper->getSpeedInMilliHz() / 1000;
  // Because the conversion to/from the TMC driver is not perfect, we need to allow a little bit of slop.
  // Skip the update if the speed is within 5 of the target.
  if (abs(s - speed) < 5) {
    return;
  }
  // SS2K_LOG(MAIN_LOG_TAG, "StepperSpeed is now %d, %d", speed, s);
  stepper->setSpeedInHz(speed);
}
