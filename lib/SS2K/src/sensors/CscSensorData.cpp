/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <chrono>
#include "Data.h"
#include "ByteUtils.h"
#include "sensors/CscSensorData.h"

// Replacement for Arduino's millis() using standard C++
static unsigned long getTimeMillis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now().time_since_epoch()
  ).count();
}

bool CscSensorData::hasHeartRate() { return false; }

bool CscSensorData::hasCadence() { return !std::isnan(this->cadence); }

bool CscSensorData::hasPower() { return false; }

bool CscSensorData::hasSpeed() { return !std::isnan(this->speed); }

bool CscSensorData::hasResistance() { return false; }

int CscSensorData::getHeartRate() { return INT_MIN; }

float CscSensorData::getCadence() { return this->cadence; }

int CscSensorData::getPower() { return INT_MIN; }

float CscSensorData::getSpeed() { return this->speed; }

int CscSensorData::getResistance() { return INT_MIN; }

void CscSensorData::decode(uint8_t *data, size_t length) {
  if (!data || !length) return;
  const uint8_t flags = data[0];
  if (length < 1u + ((flags & 0x01) ? 6u : 0u) + ((flags & 0x02) ? 4u : 0u)) return;
  int pos = 1;

  // CSC event ticks wrap every 64 s. Subtract modulo the wire width, including the tick at zero.
  // Two flags reuse the upper half of the old crank count. Ignore an initial all-zero idle sample.
  // Xtensa -Os: same 52-byte object, 48-byte frame and no allocations. Estimate +10-20 cycles/packet for validation and state checks.

  // Check wheel revolution data present flag (bit 0)
  if (flags & 0x01) {
    uint32_t wheelRevolutions = get_le32(&data[pos]);
    pos += 4;
    uint16_t wheelEventTime = get_le16(&data[pos]);
    pos += 2;

    if (haveWheelEvent) {
      const uint16_t timeDiff = static_cast<uint16_t>(wheelEventTime - lastWheelEventTime);
      if (timeDiff > 0) {
        // Convert to meters/second then km/h
        // Time is in 1/1024th of a second
        float wheelCircumference = 2.095f; // Default 700c wheel circumference in meters
        float revolutions = wheelRevolutions - lastWheelRevolutions;
        float timeSeconds = timeDiff / 1024.0f;
        float speedMS = (revolutions * wheelCircumference) / timeSeconds;
        this->speed = speedMS * 3.6f; // Convert m/s to km/h
      }
    } else {
      haveWheelEvent = wheelRevolutions != 0 || wheelEventTime != 0;
    }

    lastWheelRevolutions = wheelRevolutions;
    lastWheelEventTime = wheelEventTime;
  }

  // Check crank revolution data present flag (bit 1)
  if (flags & 0x02) {
    uint16_t crankRevolutions = get_le16(&data[pos]);
    pos += 2;
    uint16_t crankEventTime = get_le16(&data[pos]);

    if (haveCrankEvent) {
      const uint16_t timeDiff = static_cast<uint16_t>(crankEventTime - lastCrankEventTime);
      if (timeDiff > 0) {
        // Time is in 1/1024th of a second
        const uint16_t revolutions = static_cast<uint16_t>(crankRevolutions - lastCrankRevolutions);
        float timeMinutes = (timeDiff / 1024.0f) / 60.0f;
        float calculatedCadence = std::round(revolutions / timeMinutes);
        
        if (calculatedCadence > 1) {
          if (calculatedCadence > 200) {  // Human is unlikely producing 200+ cadence
            // Cadence Error: Could happen if cadence measurements were missed
            //                Leave cadence unchanged
            calculatedCadence = this->cadence;
          }
          this->cadence = calculatedCadence;
          this->lastUpdateTime = getTimeMillis();
        }
      } else {
        unsigned long currentTime = getTimeMillis();
        if (currentTime - lastUpdateTime > 2500) {
          this->cadence = 0;
        }
      }
    } else {
      haveCrankEvent = crankRevolutions != 0 || crankEventTime != 0;
    }

    lastCrankRevolutions = crankRevolutions;
    lastCrankEventTime = crankEventTime;
  }
}
