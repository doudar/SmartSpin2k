/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "PowerTable_Helpers.h"

#include <cmath>
#include <cstdint>

// if building PLATFORMIO_ENV_NATIVE environment define SS2K_LOG as Serial.printf(), else include the SS2KLog.h.
#ifdef PLATFORMIO_ENV_NATIVE
#define SS2K_LOG(tag, format, ...) do { } while (0)
#else
#include "SS2KLog.h"
#endif

namespace {
constexpr int MAX_MONOTONIC_PASSES = 64;
constexpr int MAX_PAVA_ENTRIES =
    POWERTABLE_WATT_SIZE > POWERTABLE_CAD_SIZE ? POWERTABLE_WATT_SIZE : POWERTABLE_CAD_SIZE;
constexpr int MIN_EXTRAPOLATION_POSITION_SPAN = 20;
constexpr double MAX_LOCAL_SLOPE_RATIO = 2.0;

int32_t storedPositionToSteps(float storedPosition) {
  const double steps = static_cast<double>(storedPosition) * TABLE_DIVISOR;
  if (!std::isfinite(steps)) return RETURN_ERROR;
  if (steps >= INT32_MAX) return INT32_MAX;
  // Keep INT32_MIN reserved as RETURN_ERROR.
  if (steps <= static_cast<double>(INT32_MIN) + 1.0) return INT32_MIN + 1;
  return static_cast<int32_t>(std::round(steps));
}

// Raw, continuous piecewise-linear response of one measured cadence row.
// Weak extrapolation is repaired only by lookup(), never recursively here.
struct RowPosition {
  float position = 0.0f;
  float edgeWatts = 0.0f;
  float edgePosition = 0.0f;
  int8_t flatExtrapolation = 0;
  bool canDonate = false;
};

bool lookupRowPosition(const TableRow& samples, float rowTargetWatts, RowPosition& result) {
  int reliableSamples = 0;
  int16_t minimumPosition = INT16_MAX;
  int16_t maximumPosition = INT16_MIN;
  bool monotone = true;
  for (int col = 0; col < POWERTABLE_WATT_SIZE; col++) {
    const TableEntry& entry = samples.tableEntry[col];
    if (entry.targetPosition != INT16_MIN && entry.readings >= 2) {
      reliableSamples++;
      if (entry.targetPosition < maximumPosition) monotone = false;
      minimumPosition = std::min(minimumPosition, entry.targetPosition);
      maximumPosition = std::max(maximumPosition, entry.targetPosition);
    }
  }
  // A lone point establishes no watt-to-position slope and can introduce a
  // discontinuity when mixed with complete neighboring rows.
  if (reliableSamples < 2) return false;
  result.canDonate = monotone && maximumPosition - minimumPosition >= MIN_EXTRAPOLATION_POSITION_SPAN;

  int below = -1;
  int above = -1;
  int first = -1;
  int second = -1;
  int penultimate = -1;
  int last = -1;

  for (int col = 0; col < POWERTABLE_WATT_SIZE; col++) {
    const TableEntry& entry = samples.tableEntry[col];
    if (entry.targetPosition == INT16_MIN || entry.readings < 2) continue;

    if (first < 0) {
      first = col;
    } else if (second < 0) {
      second = col;
    }
    penultimate = last;
    last = col;

    const int sampleWatts = col * POWERTABLE_WATT_INCREMENT;
    if (sampleWatts <= rowTargetWatts) below = col;
    if (sampleWatts >= rowTargetWatts && above < 0) above = col;
  }

  int lowerCol;
  int upperCol;
  if (below >= 0 && above >= 0 && below != above) {
    lowerCol = below;
    upperCol = above;
  } else if (below >= 0 && above >= 0) {
    result.position = samples.tableEntry[below].targetPosition;
    return true;
  } else if (below < 0 && first >= 0 && second >= 0) {
    lowerCol = first;
    upperCol = second;
    // Avoid extrapolating a long distance from an almost-flat segment. Use
    // the nearest sample that establishes a meaningful position span, or
    // the farthest available sample when the whole end of the row is flat.
    const int16_t firstPosition = samples.tableEntry[first].targetPosition;
    for (int col = second; col < POWERTABLE_WATT_SIZE; ++col) {
      const TableEntry& candidate = samples.tableEntry[col];
      if (candidate.targetPosition == INT16_MIN || candidate.readings < 2) continue;
      upperCol = col;
      if (candidate.targetPosition - firstPosition >= MIN_EXTRAPOLATION_POSITION_SPAN) break;
    }
  } else if (above < 0 && penultimate >= 0 && last >= 0) {
    lowerCol = penultimate;
    upperCol = last;
    const int16_t lastPosition = samples.tableEntry[last].targetPosition;
    for (int col = penultimate; col >= 0; --col) {
      const TableEntry& candidate = samples.tableEntry[col];
      if (candidate.targetPosition == INT16_MIN || candidate.readings < 2) continue;
      lowerCol = col;
      if (lastPosition - candidate.targetPosition >= MIN_EXTRAPOLATION_POSITION_SPAN) break;
    }
  } else {
    return false;
  }

  const float lowerWatts = lowerCol * POWERTABLE_WATT_INCREMENT;
  const float upperWatts = upperCol * POWERTABLE_WATT_INCREMENT;
  const float lowerPosition = samples.tableEntry[lowerCol].targetPosition;
  const float upperPosition = samples.tableEntry[upperCol].targetPosition;
  // The same minimum span used above to select extrapolation anchors also
  // applies when the entire row is nearly flat. One stored position unit is
  // not meaningful slope evidence for a distant recovery target.
  const float positionSpan = upperPosition - lowerPosition;
  result.flatExtrapolation = positionSpan >= 0 && positionSpan < MIN_EXTRAPOLATION_POSITION_SPAN ? (below < 0 ? -1 : above < 0 ? 1 : 0) : 0;
  result.edgeWatts = below < 0 ? lowerWatts : upperWatts;
  result.edgePosition = below < 0 ? lowerPosition : upperPosition;
  result.position = lowerPosition + (rowTargetWatts - lowerWatts) * (upperPosition - lowerPosition) / (upperWatts - lowerWatts);
  return true;
}

// Return the slope of the closest fully measured segment containing watts.
// Unlike a centered +/- one-bin probe, this permits a target close to a
// measured row edge while still refusing extrapolation beyond the table.
bool measuredRowSlope(const TableRow& row, double watts, double& slope) {
  int lower = -1;
  int upper = -1;
  for (int col = 0; col < POWERTABLE_WATT_SIZE; ++col) {
    const TableEntry& entry = row.tableEntry[col];
    if (entry.targetPosition == INT16_MIN || entry.readings < 2) continue;
    const int sampleWatts = col * POWERTABLE_WATT_INCREMENT;
    if (sampleWatts <= watts) lower = col;
    if (sampleWatts >= watts && upper < 0) upper = col;
  }
  if (lower < 0 || upper < 0) return false;

  // At an interior measured point use its two adjacent anchors, which gives a
  // centered estimate. At a true table endpoint we retain the one available
  // segment, but the headroom check below rejects it as unsafe for ERG gain.
  if (lower == upper) {
    int previous = -1;
    int next     = -1;
    for (int col = lower - 1; col >= 0; --col) {
      const TableEntry& entry = row.tableEntry[col];
      if (entry.targetPosition != INT16_MIN && entry.readings >= 2) {
        previous = col;
        break;
      }
    }
    for (int col = upper + 1; col < POWERTABLE_WATT_SIZE; ++col) {
      const TableEntry& entry = row.tableEntry[col];
      if (entry.targetPosition != INT16_MIN && entry.readings >= 2) {
        next = col;
        break;
      }
    }
    if (previous >= 0 && next >= 0) {
      lower = previous;
      upper = next;
    } else if (previous >= 0) {
      upper = lower;
      lower = previous;
    } else if (next >= 0) {
      lower = upper;
      upper = next;
    } else {
      return false;
    }
  }

  const double wattSpan = (upper - lower) * POWERTABLE_WATT_INCREMENT;
  if (wattSpan <= 0.0) return false;
  const double lowerWatts = lower * POWERTABLE_WATT_INCREMENT;
  const double upperWatts = upper * POWERTABLE_WATT_INCREMENT;
  // Do not calculate a gain from the final quarter-bin at either end of a
  // segment. This retains the old rejection of sparse-table edge estimates
  // while allowing a well-supported near-edge point such as 340 W in a
  // 330--360 W segment.
  const double requiredHeadroom = std::min(5.0, wattSpan / 4.0);
  if (watts - lowerWatts < requiredHeadroom || upperWatts - watts < requiredHeadroom) return false;
  slope = static_cast<double>(row.tableEntry[upper].targetPosition - row.tableEntry[lower].targetPosition) * TABLE_DIVISOR / wattSpan;
  return std::isfinite(slope) && slope > 0.0;
}

bool slopesAgree(double first, double second) {
  if (!std::isfinite(first) || !std::isfinite(second) || first <= 0.0 || second <= 0.0) return false;
  return std::max(first, second) <= std::min(first, second) * MAX_LOCAL_SLOPE_RATIO;
}

bool getObservedWattBounds(int cad, const PTData& ptData, int& minimumWatts, int& maximumWatts) {
  minimumWatts = MAX_ESTIMATED_POWER_WATTS;
  maximumWatts = 0;
  bool found   = false;

  for (int row = 0; row < POWERTABLE_CAD_SIZE; ++row) {
    int reliableSamples = 0;
    for (int col = 0; col < POWERTABLE_WATT_SIZE; ++col) {
      const TableEntry& entry = ptData.tableRow[row].tableEntry[col];
      if (entry.targetPosition != INT16_MIN && entry.readings >= 2) ++reliableSamples;
    }
    if (reliableSamples < 2) continue;

    const int sampleCadence = MINIMUM_TABLE_CAD + row * POWERTABLE_CAD_INCREMENT;
    for (int col = 0; col < POWERTABLE_WATT_SIZE; ++col) {
      const TableEntry& entry = ptData.tableRow[row].tableEntry[col];
      if (entry.targetPosition == INT16_MIN || entry.readings < 2) continue;

      const double normalizedWatts = static_cast<double>(col * POWERTABLE_WATT_INCREMENT) * cad / sampleCadence;
      const int boundedWatts = normalizedWatts >= MAX_ESTIMATED_POWER_WATTS
                                   ? MAX_ESTIMATED_POWER_WATTS
                                   : static_cast<int>(std::round(normalizedWatts));
      if (boundedWatts < minimumWatts) minimumWatts = boundedWatts;
      if (boundedWatts > maximumWatts) maximumWatts = boundedWatts;
      found = true;
    }
  }
  return found;
}

// Apply weighted pool-adjacent-violators to only the measured entries in a
// row or column. Empty grid cells are deliberately left empty: lookup owns
// interpolation and extrapolation between the measured calibration points.
bool enforceMonotonicEntries(TableEntry* const entries[], int entryCount, bool increasing) {
  if (entryCount < 2) return false;

  float blockPosition[MAX_PAVA_ENTRIES];
  float blockWeight[MAX_PAVA_ENTRIES];
  int blockStart[MAX_PAVA_ENTRIES];
  int blockEnd[MAX_PAVA_ENTRIES];
  int blockCount = 0;

  for (int i = 0; i < entryCount; ++i) {
    blockPosition[blockCount] = entries[i]->learningPosition;
    blockWeight[blockCount]   = std::min<int>(entries[i]->readings, POWER_TABLE_HISTORY);
    blockStart[blockCount]    = i;
    blockEnd[blockCount]      = i;
    ++blockCount;

    while (blockCount >= 2) {
      const int previous = blockCount - 2;
      const int current  = blockCount - 1;
      const bool violation = increasing ? blockPosition[previous] > blockPosition[current]
                                        : blockPosition[previous] < blockPosition[current];
      if (!violation) break;

      const float totalWeight = blockWeight[previous] + blockWeight[current];
      blockPosition[previous] = ((blockPosition[previous] * blockWeight[previous]) +
                                 (blockPosition[current] * blockWeight[current])) /
                                totalWeight;
      blockWeight[previous] = totalWeight;
      blockEnd[previous]    = blockEnd[current];
      --blockCount;
    }
  }

  bool changed = false;
  for (int block = 0; block < blockCount; ++block) {
    const float correctedPosition = blockPosition[block];
    for (int i = blockStart[block]; i <= blockEnd[block]; ++i) {
      if (entries[i]->learningPosition != correctedPosition) {
        entries[i]->learningPosition = correctedPosition;
        changed                    = true;
      }
    }
  }
  return changed;
}
}  // namespace

// Online weighted monotonic fitting. The previous fitted surface is the prior,
// so repeated evidence moves an entire conflicting block instead of being
// vetoed or forever averaged against an immutable neighboring raw observation.
uint16_t PTHelpers::enterData(PTData& ptData, ptIndex index, float pos, PowerSource source) {
  if (index.cadIndex < 0 || index.cadIndex >= POWERTABLE_CAD_SIZE || index.wattIndex < 0 || index.wattIndex >= POWERTABLE_WATT_SIZE || !std::isfinite(pos) || pos <= INT16_MIN ||
      pos > INT16_MAX)
    return 0;
  clean(ptData);
  for (auto& row : ptData.tableRow) {
    for (auto& cell : row.tableEntry) {
      // Loading/importing a cell invalidates the fractional prior. Also detect
      // direct coordinate edits used by calibration and native fixtures.
      if (cell.publishedPosition != cell.targetPosition) cell.learningPosition = cell.targetPosition;
    }
  }
  TableEntry& entry = ptData.tableRow[index.cadIndex].tableEntry[index.wattIndex];
  // Keep a row usable across a source change, but never average a new observation
  // with history learned under the other temperature policy.
  const bool differentSource = entry.learnedFrom != PowerSource::None && entry.learnedFrom != source;
  entry.learnedFrom = source;
  if (entry.readings == 0 || differentSource) {
    entry.learningPosition = pos;
    entry.targetPosition   = static_cast<int16_t>(std::round(pos));
    entry.readings         = 2;
  } else {
    const float history = std::min<int>(entry.readings, POWER_TABLE_HISTORY);
    entry.learningPosition += (pos - entry.learningPosition) / (history + 1.0f);
    if (entry.readings < MAX_NEIGHBOR_WEIGHT) ++entry.readings;
  }

  bool changed = false;
  int pass     = 0;
  do {
    const bool powerChanged   = enforceMonotonicAcrossPower(ptData);
    const bool cadenceChanged = enforceMonotonicAcrossCadence(ptData);
    changed = powerChanged || cadenceChanged;
  } while (++pass < MAX_MONOTONIC_PASSES && changed);

  if (changed) {
    // Bounded completion for pathological sparse grids / floating point tails.
    // This traversal follows both constraint directions and guarantees a valid
    // surface without deleting cells or unbounded work in the maintenance task.
    for (int row = POWERTABLE_CAD_SIZE - 1; row >= 0; --row) {
      float left = INT16_MIN;
      for (int col = 0; col < POWERTABLE_WATT_SIZE; ++col) {
        auto& cell = ptData.tableRow[row].tableEntry[col];
        if (cell.readings < 2) continue;
        cell.learningPosition = std::max(cell.learningPosition, left);
        for (int below = row + 1; below < POWERTABLE_CAD_SIZE; ++below) {
          const auto& neighbor = ptData.tableRow[below].tableEntry[col];
          if (neighbor.readings >= 2) {
            cell.learningPosition = std::max(cell.learningPosition, neighbor.learningPosition);
            break;
          }
        }
        left = cell.learningPosition;
      }
    }
    SS2K_LOG(PTDATA_LOG_TAG, "Monotonic fit completed with bounded envelope after %d passes", pass);
  }
  uint16_t changedRows = 1u << index.cadIndex;
  for (int row = 0; row < POWERTABLE_CAD_SIZE; ++row) {
    for (auto& cell : ptData.tableRow[row].tableEntry) {
      if (cell.readings < 2) continue;
      const int16_t fitted = static_cast<int16_t>(std::round(cell.learningPosition));
      if (fitted != cell.targetPosition) changedRows |= 1u << row;
      cell.targetPosition = cell.publishedPosition = fitted;
    }
  }
  SS2K_LOG(PTDATA_LOG_TAG, "Fitted entry (%d)(%d): observed %.2f, fitted %.2f, readings %d, rows 0x%x", index.cadIndex, index.wattIndex, pos, entry.learningPosition,
           entry.readings, changedRows);
  return changedRows;
}

// Calculate index in the table for the given watts and cadence
ptIndex PTHelpers::calculateIndex(int watts, int cad) {
  ptIndex index;
  index.wattIndex = round((float)watts / (float)POWERTABLE_WATT_INCREMENT);
  index.cadIndex  = round(((float)cad - (float)MINIMUM_TABLE_CAD) / (float)POWERTABLE_CAD_INCREMENT);

  // SS2K_LOG(PTDATA_LOG_TAG, "Calculated indices: wattIndex=%d, CadIndex=%d (cad=%d, watts=%d)", index.wattIndex, index.cadIndex, cad, watts);
  return index;
}

bool PTHelpers::cadenceIsWithinTable(int cad) {
  const ptIndex index = calculateIndex(0, cad);
  return index.cadIndex >= 0 && index.cadIndex < POWERTABLE_CAD_SIZE;
}


bool PTHelpers::hasErgSeekSupport(const PTData& ptData) {
  // Three watt anchors in each of two cadence rows give the forward seek
  // more than one local segment and an independently learned cadence trend.
  int supportedRows = 0;
  for (const auto& row : ptData.tableRow) {
    int reliablePoints = 0;
    for (const auto& entry : row.tableEntry) {
      if (entry.targetPosition != INT16_MIN && entry.readings >= 2 && ++reliablePoints >= 3) break;
    }
    if (reliablePoints >= 3 && ++supportedRows >= 2) return true;
  }
  return false;
}

int32_t PTHelpers::lookup(int watts, int cad, const PTData& ptData) {
  if (cad <= 0 || watts < 0) return RETURN_ERROR;

  float rowPosition[POWERTABLE_CAD_SIZE];
  float rowEdgeWatts[POWERTABLE_CAD_SIZE];
  float rowEdgePosition[POWERTABLE_CAD_SIZE];
  int rowCadence[POWERTABLE_CAD_SIZE];
  int8_t rowFlatExtrapolation[POWERTABLE_CAD_SIZE] = {};
  bool rowHasPositionSpan[POWERTABLE_CAD_SIZE] = {};
  int validRows = 0;

  // Compare equal-torque points independently in each measured cadence row.
  for (int row = 0; row < POWERTABLE_CAD_SIZE; ++row) {
    const int sampleCadence = MINIMUM_TABLE_CAD + row * POWERTABLE_CAD_INCREMENT;
    RowPosition result;
    if (!lookupRowPosition(ptData.tableRow[row], static_cast<float>(watts) * sampleCadence / cad, result)) continue;
    rowCadence[validRows] = sampleCadence;
    rowPosition[validRows] = result.position;
    rowEdgeWatts[validRows] = result.edgeWatts;
    rowEdgePosition[validRows] = result.edgePosition;
    rowFlatExtrapolation[validRows] = result.flatExtrapolation;
    rowHasPositionSpan[validRows++] = result.canDonate;
  }

  // A flat or under-resolved row has no reliable extrapolation slope. Borrow
  // an informative row's change, anchored at the measured edge. Borrowing an
  // absolute position (even clamped to the edge) jumps at that boundary and
  // can turn an ordinary 1 W ramp into a large unpaced controller command.
  // Use a fixed set of monotone donors with a measured position span; other
  // plateaus must not enter/leave that set at their own measured boundaries.
  // All-flat-only tables retain their legacy forward and inverse fallback.
  for (int row = 0; row < validRows; ++row) {
    if (rowFlatExtrapolation[row] == 0) continue;
    int lower = -1;
    int upper = -1;
    for (int candidate = 0; candidate < validRows; ++candidate) {
      // A malformed/nonmonotone row can have a span elsewhere yet select
      // flat extrapolation endpoints. It cannot donate to itself or others.
      if (!rowHasPositionSpan[candidate] || rowFlatExtrapolation[candidate] != 0) continue;
      if (rowCadence[candidate] <= rowCadence[row]) lower = candidate;
      if (rowCadence[candidate] >= rowCadence[row] && upper < 0) upper = candidate;
    }
    if (lower < 0 && upper < 0) continue;
    const auto donorDelta = [&](int donor) {
      RowPosition edge;
      const int sourceRow = (rowCadence[donor] - MINIMUM_TABLE_CAD) / POWERTABLE_CAD_INCREMENT;
      const float edgeWatts = rowEdgeWatts[row] * rowCadence[donor] / rowCadence[row];
      if (!lookupRowPosition(ptData.tableRow[sourceRow], edgeWatts, edge)) return 0.0f;
      return rowPosition[donor] - edge.position;
    };
    float delta;
    if (lower < 0 || upper < 0 || lower == upper) {
      delta = donorDelta(lower >= 0 ? lower : upper);
    } else {
      const float fraction = static_cast<float>(rowCadence[row] - rowCadence[lower]) / (rowCadence[upper] - rowCadence[lower]);
      const float lowerDelta = donorDelta(lower);
      delta = lowerDelta + fraction * (donorDelta(upper) - lowerDelta);
    }
    rowPosition[row] = rowEdgePosition[row] + (rowFlatExtrapolation[row] < 0 ? std::min(0.0f, delta) : std::max(0.0f, delta));
  }

  if (validRows == 0) return RETURN_ERROR;
  if (validRows == 1) return storedPositionToSteps(rowPosition[0]);

  // Beyond the measured cadence range, torque scaling above already maps the
  // request onto the nearest real row. Do not amplify row-to-row calibration
  // noise by extrapolating position across cadence as well.
  if (cad <= rowCadence[0]) return storedPositionToSteps(rowPosition[0]);
  if (cad >= rowCadence[validRows - 1]) return storedPositionToSteps(rowPosition[validRows - 1]);

  int lowerRow = 0;
  int upperRow = 1;
  for (int i = 1; i < validRows; i++) {
    if (cad <= rowCadence[i]) {
      lowerRow = i - 1;
      upperRow = i;
      break;
    }
  }

  // Blend the two estimates at equal torque for an in-range cadence.
  const float cadenceFraction = static_cast<float>(cad - rowCadence[lowerRow]) / (rowCadence[upperRow] - rowCadence[lowerRow]);
  const float position = rowPosition[lowerRow] + cadenceFraction * (rowPosition[upperRow] - rowPosition[lowerRow]);
  return storedPositionToSteps(position);
}

bool PTHelpers::lookupSlope(int watts, int cad, double& stepsPerWatt, const PTData& ptData, PowerTableSlopeStatus::Value* status) {
  stepsPerWatt = 0.0;
  const auto setStatus = [status](PowerTableSlopeStatus::Value value) {
    if (status != nullptr) *status = value;
  };
  const int sampleSpan = POWERTABLE_WATT_INCREMENT;
  if (cad <= 0 || watts < sampleSpan) {
    setStatus(PowerTableSlopeStatus::InvalidRequest);
    return false;
  }

  const auto positionAt = [](const TableRow& row, double requestedWatts, double& position) {
    int lower = -1;
    int upper = -1;
    for (int col = 0; col < POWERTABLE_WATT_SIZE; ++col) {
      const TableEntry& entry = row.tableEntry[col];
      if (entry.targetPosition == INT16_MIN || entry.readings < 2) continue;
      const int sampleWatts = col * POWERTABLE_WATT_INCREMENT;
      if (sampleWatts <= requestedWatts) lower = col;
      if (sampleWatts >= requestedWatts && upper < 0) upper = col;
    }
    if (lower < 0 || upper < 0) return false;
    if (lower == upper) {
      position = row.tableEntry[lower].targetPosition;
      return true;
    }
    const double fraction = (requestedWatts - lower * POWERTABLE_WATT_INCREMENT) / ((upper - lower) * POWERTABLE_WATT_INCREMENT);
    position = row.tableEntry[lower].targetPosition + fraction * (row.tableEntry[upper].targetPosition - row.tableEntry[lower].targetPosition);
    return std::isfinite(position);
  };

  int validRows[POWERTABLE_CAD_SIZE];
  int validCadences[POWERTABLE_CAD_SIZE];
  int validRowCount = 0;
  for (int row = 0; row < POWERTABLE_CAD_SIZE; ++row) {
    int reliableSamples = 0;
    for (int col = 0; col < POWERTABLE_WATT_SIZE; ++col) {
      const TableEntry& entry = ptData.tableRow[row].tableEntry[col];
      if (entry.targetPosition != INT16_MIN && entry.readings >= 2) ++reliableSamples;
    }
    if (reliableSamples < 2) continue;
    validRows[validRowCount] = row;
    validCadences[validRowCount++] = MINIMUM_TABLE_CAD + row * POWERTABLE_CAD_INCREMENT;
  }
  if (validRowCount < 2) {
    setStatus(PowerTableSlopeStatus::InsufficientRows);
    return false;
  }

  int lowerRow = 0;
  int upperRow = 1;
  if (cad >= validCadences[validRowCount - 1]) {
    lowerRow = validRowCount - 2;
    upperRow = validRowCount - 1;
  } else if (cad > validCadences[0]) {
    for (int row = 1; row < validRowCount; ++row) {
      if (cad <= validCadences[row]) {
        lowerRow = row - 1;
        upperRow = row;
        break;
      }
    }
  }

  double slopes[2];
  const int supportRows[2] = {lowerRow, upperRow};
  for (int i = 0; i < 2; ++i) {
    const int rowCadence = validCadences[supportRows[i]];
    double lowerPosition;
    double upperPosition;
    if (!positionAt(ptData.tableRow[validRows[supportRows[i]]], static_cast<double>(watts - sampleSpan) * rowCadence / cad, lowerPosition) ||
        !positionAt(ptData.tableRow[validRows[supportRows[i]]], static_cast<double>(watts + sampleSpan) * rowCadence / cad, upperPosition)) {
      setStatus(PowerTableSlopeStatus::MissingLocalSupport);
      return false;
    }
    slopes[i] = (upperPosition - lowerPosition) * TABLE_DIVISOR / (2.0 * sampleSpan);
  }
  if (!slopesAgree(slopes[0], slopes[1])) {
    setStatus(PowerTableSlopeStatus::InconsistentRows);
    return false;
  }
  const int32_t lowerPosition = lookup(watts - sampleSpan, cad, ptData);
  const int32_t centerPosition = lookup(watts, cad, ptData);
  const int32_t upperPosition = lookup(watts + sampleSpan, cad, ptData);
  if (lowerPosition == RETURN_ERROR || centerPosition == RETURN_ERROR || upperPosition == RETURN_ERROR ||
      !slopesAgree(static_cast<double>(centerPosition - lowerPosition) / sampleSpan, static_cast<double>(upperPosition - centerPosition) / sampleSpan)) {
    setStatus(PowerTableSlopeStatus::InconsistentRows);
    return false;
  }
  stepsPerWatt = static_cast<double>(upperPosition - lowerPosition) / (2.0 * sampleSpan);
  const bool trusted = std::isfinite(stepsPerWatt) && stepsPerWatt > 0.0;
  setStatus(trusted ? PowerTableSlopeStatus::Trusted : PowerTableSlopeStatus::InconsistentRows);
  return trusted;
}

bool PTHelpers::lookupErgSlope(int watts, int cad, double& stepsPerWatt, const PTData& ptData, PowerTableSlopeStatus::Value* status) {
  stepsPerWatt = 0.0;
  const auto setStatus = [status](PowerTableSlopeStatus::Value value) {
    if (status != nullptr) *status = value;
  };
  if (cad <= 0 || watts < 0) {
    setStatus(PowerTableSlopeStatus::InvalidRequest);
    return false;
  }

  struct SlopeCandidate {
    int cadence;
    double slope;
  };
  SlopeCandidate candidates[POWERTABLE_CAD_SIZE];
  int candidateCount = 0;
  for (int row = 0; row < POWERTABLE_CAD_SIZE; ++row) {
    int reliableSamples = 0;
    for (int col = 0; col < POWERTABLE_WATT_SIZE; ++col) {
      const TableEntry& entry = ptData.tableRow[row].tableEntry[col];
      if (entry.targetPosition != INT16_MIN && entry.readings >= 2) ++reliableSamples;
    }
    if (reliableSamples < 2) continue;
    const int rowCadence = MINIMUM_TABLE_CAD + row * POWERTABLE_CAD_INCREMENT;
    double rowSlope = 0.0;
    const double rowWatts = static_cast<double>(watts) * rowCadence / cad;
    if (!measuredRowSlope(ptData.tableRow[row], rowWatts, rowSlope)) continue;
    candidates[candidateCount++] = {rowCadence, rowSlope};
  }
  if (candidateCount < 2) {
    setStatus(candidateCount == 0 ? PowerTableSlopeStatus::MissingLocalSupport : PowerTableSlopeStatus::InsufficientRows);
    return false;
  }

  // Compare the two rows that bound the live cadence. This prevents two rows
  // on the same side of cadence from certifying a surface where the requested
  // cadence interpolation is actually unknown.
  int lowerCandidate = -1;
  int upperCandidate = -1;
  for (int i = 0; i < candidateCount; ++i) {
    if (candidates[i].cadence <= cad && (lowerCandidate < 0 || candidates[i].cadence > candidates[lowerCandidate].cadence)) lowerCandidate = i;
    if (candidates[i].cadence >= cad && (upperCandidate < 0 || candidates[i].cadence < candidates[upperCandidate].cadence)) upperCandidate = i;
  }
  if (lowerCandidate < 0 || upperCandidate < 0) {
    setStatus(PowerTableSlopeStatus::InsufficientRows);
    return false;
  }
  if (lowerCandidate == upperCandidate) {
    int neighbor = -1;
    for (int i = 0; i < candidateCount; ++i) {
      if (i == lowerCandidate) continue;
      if (neighbor < 0 || std::abs(candidates[i].cadence - cad) < std::abs(candidates[neighbor].cadence - cad)) neighbor = i;
    }
    if (neighbor < 0) {
      setStatus(PowerTableSlopeStatus::InsufficientRows);
      return false;
    }
    if (candidates[neighbor].cadence < cad) {
      lowerCandidate = neighbor;
    } else {
      upperCandidate = neighbor;
    }
  }
  if (!slopesAgree(candidates[lowerCandidate].slope, candidates[upperCandidate].slope)) {
    setStatus(PowerTableSlopeStatus::InconsistentRows);
    return false;
  }

  const double lowerWeight = 1.0 / std::max(1, std::abs(candidates[lowerCandidate].cadence - cad));
  const double upperWeight = 1.0 / std::max(1, std::abs(candidates[upperCandidate].cadence - cad));
  stepsPerWatt = (candidates[lowerCandidate].slope * lowerWeight + candidates[upperCandidate].slope * upperWeight) / (lowerWeight + upperWeight);
  const bool trusted = std::isfinite(stepsPerWatt) && stepsPerWatt > 0.0;
  setStatus(trusted ? PowerTableSlopeStatus::Trusted : PowerTableSlopeStatus::InconsistentRows);
  return trusted;
}

// returns the total number of readings in the power table
int PTHelpers::getTotalReadings(const PTData& ptData) {
  int totalReadings = 0;
  for (int i = 0; i < POWERTABLE_CAD_SIZE; i++) {
    for (int j = 0; j < POWERTABLE_WATT_SIZE; j++) {
      totalReadings += ptData.tableRow[i].tableEntry[j].readings;
    }
  }
  return totalReadings;
}

// Invert the cadence-blended forward surface. Inverting each cadence row
// independently makes nearly-flat row segments explode during extrapolation
// and creates discontinuities as cadence crosses a row boundary.
int32_t PTHelpers::invertForwardSurface(int cad, int32_t targetPosition, const PTData& ptData) {
  if (cad <= 0) return 0;

  int observedMinimumWatts;
  int observedMaximumWatts;
  if (!getObservedWattBounds(cad, ptData, observedMinimumWatts, observedMaximumWatts)) return 0;

  const int32_t zeroPosition = lookup(0, cad, ptData);
  if (zeroPosition == RETURN_ERROR) return 0;

  int searchHigh = observedMaximumWatts > 0 ? observedMaximumWatts : POWERTABLE_WATT_INCREMENT;
  int32_t highPosition = lookup(searchHigh, cad, ptData);
  if (highPosition == RETURN_ERROR || highPosition < zeroPosition) return 0;

  // A completely flat measured surface has no unique inverse. Return the
  // midpoint of its observed watt interval only when the position matches;
  // otherwise choose the nearest safe edge.
  if (highPosition == zeroPosition) {
    if (targetPosition < zeroPosition) return 0;
    if (targetPosition > zeroPosition) return observedMaximumWatts;
    return observedMinimumWatts + (observedMaximumWatts - observedMinimumWatts) / 2;
  }

  if (targetPosition < zeroPosition) return 0;

  while (highPosition < targetPosition && searchHigh < MAX_ESTIMATED_POWER_WATTS) {
    const int expandedHigh = searchHigh > MAX_ESTIMATED_POWER_WATTS / 2 ? MAX_ESTIMATED_POWER_WATTS : searchHigh * 2;
    if (expandedHigh == searchHigh) break;
    searchHigh  = expandedHigh;
    highPosition = lookup(searchHigh, cad, ptData);
    if (highPosition == RETURN_ERROR) return 0;
  }
  if (highPosition < targetPosition) return MAX_ESTIMATED_POWER_WATTS;

  // Find the first watt whose predicted position reaches the target.
  int lowerBound = 0;
  int upperBound = searchHigh;
  while (lowerBound < upperBound) {
    const int middle = lowerBound + (upperBound - lowerBound) / 2;
    const int32_t middlePosition = lookup(middle, cad, ptData);
    if (middlePosition == RETURN_ERROR) return 0;
    if (middlePosition < targetPosition) {
      lowerBound = middle + 1;
    } else {
      upperBound = middle;
    }
  }

  const int firstWatt = lowerBound;
  const int32_t firstPosition = lookup(firstWatt, cad, ptData);
  if (firstPosition == RETURN_ERROR) return 0;

  if (firstPosition == targetPosition) {
    // Resolve a non-unique inverse deterministically at the middle of the
    // plateau, but do not extend an observed plateau into extrapolated space.
    int plateauLower = firstWatt;
    int plateauUpper = firstWatt <= observedMaximumWatts ? observedMaximumWatts : searchHigh;
    while (plateauLower < plateauUpper) {
      const int middle = plateauLower + (plateauUpper - plateauLower + 1) / 2;
      const int32_t middlePosition = lookup(middle, cad, ptData);
      if (middlePosition == RETURN_ERROR) return 0;
      if (middlePosition <= targetPosition) {
        plateauLower = middle;
      } else {
        plateauUpper = middle - 1;
      }
    }
    return firstWatt + (plateauLower - firstWatt) / 2;
  }

  if (firstWatt == 0) return 0;
  const int previousWatt = firstWatt - 1;
  const int32_t previousPosition = lookup(previousWatt, cad, ptData);
  if (previousPosition == RETURN_ERROR || firstPosition <= previousPosition) return previousWatt;

  const double fraction = static_cast<double>(targetPosition - previousPosition) / (firstPosition - previousPosition);
  const double watts = previousWatt + fraction;
  if (!std::isfinite(watts) || watts <= 0.0) return 0;
  if (watts >= MAX_ESTIMATED_POWER_WATTS) return MAX_ESTIMATED_POWER_WATTS;
  return static_cast<int32_t>(std::round(watts));
}

int32_t PTHelpers::lookupWatts(int cad, int32_t targetPosition, const PTData& ptData) {
  if (cad <= 0) return 0;

  // Invert at the table cadence knots, then apply a cumulative monotonic
  // envelope before interpolating. Sparse rows can otherwise imply that the
  // same resistance produces less power at a slightly higher cadence.
  int32_t knotWatts[POWERTABLE_CAD_SIZE];
  for (int row = 0; row < POWERTABLE_CAD_SIZE; ++row) {
    const int knotCadence = MINIMUM_TABLE_CAD + row * POWERTABLE_CAD_INCREMENT;
    knotWatts[row] = invertForwardSurface(knotCadence, targetPosition, ptData);
  }

  // Apply the same cumulative cadence envelope at every resistance. Switching
  // to a separate path only when targetPosition exactly matched a measured
  // cell made watts discontinuous across resistance at those cell boundaries.
  // Each inverted knot is already monotonic in resistance; cumulative maxima
  // preserve that property while also preventing watts from falling as
  // cadence rises.
  for (int row = 1; row < POWERTABLE_CAD_SIZE; ++row) {
    if (knotWatts[row] < knotWatts[row - 1]) knotWatts[row] = knotWatts[row - 1];
  }

  if (cad <= MINIMUM_TABLE_CAD) {
    const double watts = static_cast<double>(knotWatts[0]) * cad / MINIMUM_TABLE_CAD;
    return watts > 0.0 ? static_cast<int32_t>(std::round(watts)) : 0;
  }

  const int maximumTableCadence = MINIMUM_TABLE_CAD + (POWERTABLE_CAD_SIZE - 1) * POWERTABLE_CAD_INCREMENT;
  if (cad >= maximumTableCadence) {
    const double watts = static_cast<double>(knotWatts[POWERTABLE_CAD_SIZE - 1]) * cad / maximumTableCadence;
    if (!std::isfinite(watts) || watts >= MAX_ESTIMATED_POWER_WATTS) return MAX_ESTIMATED_POWER_WATTS;
    return watts > 0.0 ? static_cast<int32_t>(std::round(watts)) : 0;
  }

  const int lowerRow = (cad - MINIMUM_TABLE_CAD) / POWERTABLE_CAD_INCREMENT;
  const int upperRow = lowerRow + 1;
  const int lowerCadence = MINIMUM_TABLE_CAD + lowerRow * POWERTABLE_CAD_INCREMENT;
  const double fraction = static_cast<double>(cad - lowerCadence) / POWERTABLE_CAD_INCREMENT;
  const double watts = knotWatts[lowerRow] + fraction * (knotWatts[upperRow] - knotWatts[lowerRow]);
  if (!std::isfinite(watts) || watts >= MAX_ESTIMATED_POWER_WATTS) return MAX_ESTIMATED_POWER_WATTS;
  return watts > 0.0 ? static_cast<int32_t>(std::round(watts)) : 0;
}

/**
 * @brief Enforces non-increasing resistance as cadence rises at fixed power.
 */
bool PTHelpers::enforceMonotonicAcrossCadence(PTData& ptData) {
  bool changed = false;
  for (int watt_idx = 0; watt_idx < POWERTABLE_WATT_SIZE; ++watt_idx) {
    TableEntry* measuredEntries[POWERTABLE_CAD_SIZE];
    int measuredCount = 0;
    for (int cad_idx = 0; cad_idx < POWERTABLE_CAD_SIZE; ++cad_idx) {
      TableEntry& entry = ptData.tableRow[cad_idx].tableEntry[watt_idx];
      if (entry.targetPosition != INT16_MIN && entry.readings >= 2) {
        measuredEntries[measuredCount++] = &entry;
      }
    }
    changed = enforceMonotonicEntries(measuredEntries, measuredCount, false) || changed;
  }
  return changed;
}

/**
 * @brief Enforces non-decreasing resistance as power rises at fixed cadence.
 */
bool PTHelpers::enforceMonotonicAcrossPower(PTData& ptData) {
  bool changed = false;
  for (int cad_idx = 0; cad_idx < POWERTABLE_CAD_SIZE; ++cad_idx) {
    TableEntry* measuredEntries[POWERTABLE_WATT_SIZE];
    int measuredCount = 0;
    for (int watt_idx = 0; watt_idx < POWERTABLE_WATT_SIZE; ++watt_idx) {
      TableEntry& entry = ptData.tableRow[cad_idx].tableEntry[watt_idx];
      if (entry.targetPosition != INT16_MIN && entry.readings >= 2) {
        measuredEntries[measuredCount++] = &entry;
      }
    }
    changed = enforceMonotonicEntries(measuredEntries, measuredCount, true) || changed;
  }
  return changed;
}

void PTHelpers::clean(PTData& ptData) {
  int removed = 0;

  // Unhomed sessions use a relative origin, so negative positions are valid.
  for (int i = 0; i < POWERTABLE_CAD_SIZE; i++) {
    for (int j = 0; j < POWERTABLE_WATT_SIZE; j++) {
      //human readings are 2+
      if (ptData.tableRow[i].tableEntry[j].readings < 2 || ptData.tableRow[i].tableEntry[j].targetPosition == INT16_MIN) {
        if (ptData.tableRow[i].tableEntry[j].targetPosition != INT16_MIN) {
          removed++;
        }
        ptData.tableRow[i].tableEntry[j] = TableEntry{};
      }
    }
  }

  if (removed > 0) {
    SS2K_LOG(PTDATA_LOG_TAG, "Cleaned %d readings", removed);
  }
}
