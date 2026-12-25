/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

// Host-only replay. On the device the table and temperature already exist.
// This executable never receives pedal readings, reported watts or ERG targets.
#include <iostream>
#include <string>

#include "ERG_Mode_Settings.h"
#include "Power_Table.h"
#include "PredictedPedals.h"

using Estimator = PredictedPedals<MAX_ESTIMATED_POWER_WATTS, ERG_FEEDBACK_MAX_AGE_MS>;
static_assert(sizeof(Estimator) == 12, "Check the observer's RAM budget");
userParameters settings;
userParameters* userConfig = &settings;

int main(int argc, char** argv) {
  std::ios_base::sync_with_stdio(false);
  std::cin.tie(nullptr);
  if (argc == 2 && std::string(argv[1]) == "--grid") {
    std::cout << POWERTABLE_CAD_SIZE << ' ' << POWERTABLE_WATT_SIZE << ' ' << MINIMUM_TABLE_CAD << ' ' << POWERTABLE_CAD_INCREMENT << ' '
              << POWERTABLE_WATT_INCREMENT << ' ' << TABLE_DIVISOR << ' ' << MINIMUM_RELIABLE_POSITIONS + 1 << ' ' << ERG_FEEDBACK_MAX_AGE_MS << '\n';
    return 0;
  }
  if (argc != 1) return 2;

  PowerTable table;
  for (auto& row : table.ptData.tableRow) {
    for (auto& cell : row.tableEntry) {
      if (!(std::cin >> cell.targetPosition)) return 2;
      cell.readings = cell.targetPosition == INT16_MIN ? 0 : MINIMUM_RELIABLE_POSITIONS + 1;
    }
  }
  table.flywheel.source = PowerSource::Table;
  Estimator estimate, withoutAcceleration;
  uint32_t now;
  int32_t position;
  int cadence;
  while (std::cin >> now >> position >> cadence) {
    int reference = 0;
    const int brake = table.lookupWatts(cadence, position, &reference);
    const int pedals = estimate.update(now, now, cadence, brake);
    // Ablation: the same brake watts at the real RPM, but no RPM change in the energy term.
    const int lagOnly = withoutAcceleration.update(now, now, 80, brake);
    // As in runERG, the uncorrected lookup drives heat. No pedal estimate is recirculated.
    table.flywheel.update(now, now, reference);
    std::cout << brake << ' ' << lagOnly << ' ' << pedals << '\n';
  }
  return std::cin.eof() ? 0 : 2;
}
