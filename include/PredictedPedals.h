/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include <cstdint>

// Table mode models brake response and the rider's change in kinetic energy.
// A real meter already sees both. Use only cadence to anticipate the brake
// setting for an ERG request. Never heat or learn from predicted power.
// 12 bytes per controller, no allocations or floating point.
template <int MaxWatts, uint32_t MaxAgeMs>
class PredictedPedals {
  static_assert(MaxWatts > 0 && MaxWatts <= UINT16_MAX / 8, "Brake history uses eighths of a watt");
  static_assert(MaxAgeMs >= 1000 && MaxAgeMs <= 3000, "Expected a 1 Hz cadence source");

 public:
  static constexpr int Unavailable = -1;
  static constexpr int LookaheadMs = 2000;

  // Reset on a change of sensor, power source, table or homing origin.
  void reset() {
    previousRpm = 0;
    inertiaQ3   = 0;
    leadRpm     = 0;
  }

  bool active() const { return previousRpm != 0; }

  bool accelerating() const { return inertiaQ3 >= 4; }  // rounds to at least one watt

  // Use the report clock so a timer alone cannot put the brake back on
  // between two crank packets. The most recent sample may precede the step.
  bool withinLookahead(uint32_t startedAt) const { return static_cast<int32_t>(previousAt - startedAt) < LookaheadMs; }

  // Project two seconds at the latest measured rate. Match pedal torque at
  // the current lookup RPM: (target - inertia) / projected RPM. Do not add
  // resistance into a slowdown, project single-RPM jitter or extrapolate
  // an entire sprint. Power feedback owns the rest of the move.
  int brakeTarget(int watts, int limit) const {
    if (!leadRpm || inertiaQ3 <= 0 || watts <= 0 || watts > MaxWatts || limit <= 0) return watts;
    const int projectedRpm = previousRpm + leadRpm;
    const int brake = ((watts - (inertiaQ3 + 4) / 8) * previousRpm + projectedRpm / 2) / projectedRpm;
    const int floor = watts - (limit < watts / 8 ? limit : watts / 8);
    return brake < floor ? floor : brake;
  }

  // Called directly for a real power meter. No inverse table lookup is required.
  void observeCadence(uint32_t now, uint32_t cadenceAt, int rpm) {
    if (now - cadenceAt > MaxAgeMs || rpm < 40 || rpm > 200) {
      reset();
      return;
    }
    const uint32_t elapsed = cadenceAt - previousAt;
    if (!previousRpm || elapsed > MaxAgeMs) {
      // Do not assign the energy of starting or reconnecting to a single report.
      previousLoad = 0;
      inertiaQ3    = 0;
      leadRpm      = 0;
    } else {
      if (elapsed < 500) return;
      // A single tick can be rounding. Follow it only if the previous
      // samples also showed a rise and this is a roughly 1 Hz report.
      const int delta = rpm - previousRpm;
      if (delta >= 2 || (delta == 1 && inertiaQ3 > 0 && elapsed >= 750)) {
        const int lead = LookaheadMs * delta / static_cast<int>(elapsed);
        leadRpm = lead < 6 ? lead : 6;
      } else {
        leadRpm = delta < 0 ? 0 : leadRpm / 2;
      }
      // 8 * 1000 * (1/2) * J * (pi/30)^2 for effective crank inertia J = 6 kg m^2.
      // Signed change in rotational energy / actual elapsed time. Max numerator
      // 263 * 200^2 fits int32_t. Cap at +/-100 W before filtering cadence noise.
      int accelQ3 = 263 * (rpm * rpm - previousRpm * previousRpm) / static_cast<int>(elapsed);
      if (accelQ3 > 800) accelQ3 = 800;
      if (accelQ3 < -800) accelQ3 = -800;
      // 3/8 at 1 Hz. Shorter reports must not apply a full second of
      // correction to a half-second change in kinetic energy.
      const int weight = elapsed < 1000 ? 3 * static_cast<int>(elapsed) : 3000;
      inertiaQ3 = ((8000 - weight) * inertiaQ3 + weight * accelQ3) / 8000;
    }
    previousAt  = cadenceAt;
    previousRpm = rpm;
  }

  // Use the cadence VALUE timestamp, even on ticks where only resistance changed.
  // A repeated packet timestamp can change the current brake term but cannot
  // manufacture a second acceleration. A new packet with equal RPM is a real sample.
  int update(uint32_t now, uint32_t cadenceAt, int rpm, int brakeWatts, uint32_t brakeIntervalMs = 0) {
    if (now - cadenceAt > MaxAgeMs || rpm < 0 || rpm > 200 || brakeWatts < 0 || brakeWatts > MaxWatts) {
      reset();
      return Unavailable;
    }
    if (brakeWatts == 0 || rpm < 40) {
      reset();
      if (!rpm) return 0;
      return brakeWatts ? brakeWatts : Unavailable;
    }

    const uint32_t lastAt = previousAt;
    observeCadence(now, cadenceAt, rpm);
    if (!previousLoad) {
      lagQ3 = 8 * brakeWatts;
      previousLoad = brakeWatts;
    } else if (brakeIntervalMs || previousAt != lastAt) {
      // Live motor samples arrive more often than crank packets. Advance
      // brake lag independently. The 1 Hz replay uses the original 4/5 gain.
      const int ms = brakeIntervalMs && brakeIntervalMs < 1000 ? brakeIntervalMs : 1000;
      lagQ3 = ((1250 - ms) * lagQ3 + ms * 8 * previousLoad + 625) / 1250;
      previousLoad = brakeWatts;
    }

    // Brake response uses 3/8 live load and 5/8 filtered history. Constant
    // resistance and cadence converge to the original table value exactly.
    const int watts = (24 * brakeWatts + 5 * lagQ3 + 8 * inertiaQ3 + 32) / 64;
    return watts < 0 ? 0 : (watts > MaxWatts ? MaxWatts : watts);
  }

 private:
  uint32_t previousAt   = 0;
  uint8_t previousRpm   = 0;
  uint8_t leadRpm       = 0;
  uint16_t previousLoad = 0;
  uint16_t lagQ3        = 0;
  int16_t inertiaQ3     = 0;
};
