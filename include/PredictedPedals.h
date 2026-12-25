/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include <cstdint>

// Experimental, reporting only. Supply the existing unsmoothed, temperature-corrected
// table lookup at the actual brake position. Never feed this back into ERG, heat or learning.
// Instantiate with MAX_ESTIMATED_POWER_WATTS and ERG_FEEDBACK_MAX_AGE_MS. The standalone
// header deliberately has no Arduino, BLE, floating-point or allocator dependency.
// ESP32/S3 -Os probe: 12 bytes of state, 32-byte stack frame, no heap. Estimate
// 100-200 additional cycles per fresh sample (one integer divide), excluding the existing lookup.
template <int MaxWatts, uint32_t MaxAgeMs>
class PredictedPedals {
  static_assert(MaxWatts > 0 && MaxWatts <= UINT16_MAX / 8, "Brake history uses eighths of a watt");
  static_assert(MaxAgeMs >= 1000 && MaxAgeMs <= 3000, "Expected a 1 Hz cadence source");

 public:
  static constexpr int Unavailable = -1;

  // Reset on a change of sensor, power source, table or homing origin.
  void reset() { previousRpm = 0; }

  // Use the cadence VALUE timestamp, even on ticks where only resistance changed.
  // A repeated packet timestamp can change the current brake term but cannot
  // manufacture a second acceleration. A new packet with equal RPM is a real sample.
  int update(uint32_t now, uint32_t cadenceAt, int rpm, int brakeWatts) {
    if (now - cadenceAt > MaxAgeMs || rpm < 0 || rpm > 200 || brakeWatts < 0 || brakeWatts > MaxWatts) {
      reset();
      return Unavailable;
    }
    if (brakeWatts == 0 || rpm < 40) {
      reset();
      if (!rpm) return 0;
      return brakeWatts ? brakeWatts : Unavailable;
    }

    const uint32_t elapsed = cadenceAt - previousAt;
    if (!previousRpm || elapsed > MaxAgeMs) {
      // Do not assign the energy of starting or reconnecting to a single report.
      previousAt   = cadenceAt;
      previousRpm  = rpm;
      previousLoad = brakeWatts;
      lagQ3        = 8 * brakeWatts;
      inertiaQ3    = 0;
      return brakeWatts;
    }
    if (elapsed >= 500) {
      // 8 * 1000 * (1/2) * J * (pi/30)^2 for effective crank inertia J = 6 kg m^2.
      // Signed change in rotational energy / actual elapsed time. Max numerator
      // 263 * 200^2 fits int32_t. Cap at +/-100 W before filtering cadence noise.
      int accelQ3 = 263 * (rpm * rpm - previousRpm * previousRpm) / static_cast<int>(elapsed);
      if (accelQ3 > 800) accelQ3 = 800;
      if (accelQ3 < -800) accelQ3 = -800;
      inertiaQ3    = (5 * inertiaQ3 + 3 * accelQ3) / 8;
      lagQ3        = (32 * previousLoad + lagQ3 + 2) / 5;
      previousAt   = cadenceAt;
      previousRpm  = rpm;
      previousLoad = brakeWatts;
    }

    // Brake response uses 3/8 live load and 5/8 filtered history. Constant
    // resistance and cadence converge to the original table value exactly.
    const int watts = (24 * brakeWatts + 5 * lagQ3 + 8 * inertiaQ3 + 32) / 64;
    return watts < 0 ? 0 : (watts > MaxWatts ? MaxWatts : watts);
  }

 private:
  uint32_t previousAt   = 0;
  uint16_t previousRpm  = 0;
  uint16_t previousLoad = 0;
  uint16_t lagQ3        = 0;
  int16_t inertiaQ3     = 0;
};
