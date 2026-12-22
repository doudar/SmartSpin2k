/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include "SmartSpin_parameters.h"

// Grupetto's provisional disc/hub model. Both nodes start at room temperature on a cold boot.
// Only the disc temperature enters the power correction.
class FlywheelTemperature {
 public:
  static constexpr uint32_t HOLD_MS = 3000;
  static constexpr float REFERENCE_C = (110.0f - 32.0f) / 1.8f;

  PowerSource source = PowerSource::None;
  bool active() const { return source == PowerSource::Meter || source == PowerSource::Table; }

  float discCelsius(int roomF = DEFAULT_ROOM_TEMPERATURE_F) const { return (roomF - 32) / 1.8f + fastRise + slowRise; }
  float powerFactor(int roomF = DEFAULT_ROOM_TEMPERATURE_F) const {
    if (!active()) return 1.0f;
    const float factor = 1.0f / (1.0f + 0.004f * (discCelsius(roomF) - REFERENCE_C));
    return std::max(0.85f, std::min(1.10f, factor));
  }

  // Both decay modes are needed to predict cooling, even at the same disc temperature.
  struct Checkpoint {
    uint64_t rtcUs;
    float fastRise, slowRise;
  };

  Checkpoint checkpoint(uint32_t now, uint64_t rtcUs) const {
    // Advance a copy so saving between power reports cannot consume a sample.
    auto current = *this;
    current.advance(now - lastUpdate);
    return {rtcUs, current.fastRise, current.slowRise};
  }

  bool restore(const Checkpoint& saved, uint32_t now, uint64_t rtcUs) {
    // After four hours at rest even the slow mode contributes less than 0.001 C.
    constexpr uint64_t maxAgeUs = 4ULL * 60 * 60 * 1000000;
    if (!saved.rtcUs || rtcUs < saved.rtcUs || rtcUs - saved.rtcUs >= maxAgeUs) return false;
    // Rounded-up steady-state limits for the maximum accepted 3000 W input.
    if (!(saved.fastRise >= 0 && saved.fastRise <= 180 && saved.slowRise >= 0 && saved.slowRise <= 280)) return false;

    // Only retained heat crosses the reboot. The next live sample establishes
    // the new power source and starts heating on this boot's millis() clock.
    *this      = FlywheelTemperature{};
    lastUpdate = now;
    fastRise   = saved.fastRise;
    slowRise   = saved.slowRise;
    step(static_cast<uint32_t>((rtcUs - saved.rtcUs) / 1000), 0);
    return true;
  }

  // Use the previous observation up to the new sample time, then the new one.
  // Unsigned ages support millis() rollover and bound heating across pauses.
  void update(uint32_t now, uint32_t sampleAt, int watts) {
    uint32_t elapsed = now - lastUpdate;
    const uint32_t age = now - sampleAt;
    if (age < elapsed) {
      advance(elapsed - age);
      elapsed = age;
    }
    const uint32_t ageAtStart = age - elapsed;
    if (ageAtStart < HOLD_MS) {
      heldWatts = watts >= 0 && watts <= 3000 ? watts : 0;
      holdRemaining = HOLD_MS - ageAtStart;
    }
    advance(elapsed);
    lastUpdate = now;
  }

 private:
  uint32_t lastUpdate = 0, holdRemaining = 0;
  int heldWatts = 0;
  float fastRise = 0, slowRise = 0;

  void advance(uint32_t ms) {
    const uint32_t heated = std::min(ms, holdRemaining);
    step(heated, heldWatts);
    step(ms - heated, 0);
    holdRemaining -= heated;
  }

  void step(uint32_t ms, int watts) {
    if (!ms || (!watts && fastRise == 0 && slowRise == 0)) return;
    // Exact constant-input solution expressed as two exponential modes.
    // Cd=2000, Ch=6000 J/K; disc-room=hub-room=4, disc-hub=8 W/K.
    // Their steady rises sum to 0.15 K/W and their initial rate to P/Cd.
    const float seconds = ms * 0.001f;
    fastRise += (0.05863366f * watts - fastRise) * -expm1f(-0.0070550505f * seconds);
    slowRise += (0.09136634f * watts - slowRise) * -expm1f(-0.0009449495f * seconds);
  }
};
