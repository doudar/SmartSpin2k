/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <unity.h>
#include "test.h"

#ifndef ARDUINO
#include <errno.h>  // For errno and EEXIST
#include <stdio.h>  // For perror
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#endif
#endif

void setUp(void) {
  // set stuff up here
}

void tearDown(void) {
  // clean stuff up here
}

void setup() {
// delay for stability (when running on actual hardware)
#ifdef ARDUINO
  delay(2000);
#endif

  // Start Unity
  UNITY_BEGIN();

  RUN_TEST(TestThermalSafety::test_tmc_cooldown_and_recovery);
  RUN_TEST(TestThermalSafety::test_tmc_missing_samples_and_timer_wrap);
  RUN_TEST(TestThermalSafety::test_tmc_uart_probe_while_disabled);
  RUN_TEST(TestThermalSafety::test_tmc_uart_probe_rejects_invalid_responses);
  RUN_TEST(TestThermalSafety::test_s3_thresholds_and_hysteresis);
  RUN_TEST(TestThermalSafety::test_s3_failed_sensor_preserves_protection);
  RUN_TEST(TestThermalSafety::test_combined_limits_and_setting_changes);

  // FitnessMachineIndoorBike Tests
  {
    test_fitnessMachineIndoorBikeData test;
    RUN_TEST(test.test_parses_heartrate);
    RUN_TEST(test.test_parses_cadence);
    RUN_TEST(test.test_parses_power);
  }

  // Cycle Power Tests
  {
    test_cyclePowerData test;
    RUN_TEST(test.test_parses_power);
    RUN_TEST(test.test_parses_cadence);
    RUN_TEST(test.test_parses_heartrate);
    RUN_TEST(test.test_parses_speed);
  }

  RUN_TEST(TestPelotonData::test_window_averages_and_boundaries);
  RUN_TEST(TestPelotonData::test_independent_counts_precision_and_stops);
  RUN_TEST(TestPelotonData::test_gap_wrap_and_device_isolation);
  RUN_TEST(TestPelotonData::test_invalid_packets_do_not_refresh_or_pollute);

  // Power Table Lookup Tests
  {
    TestPTLookupResistance forwardLookupTests;
    RUN_TEST(forwardLookupTests.test_cadence_collection_boundaries);
    RUN_TEST(forwardLookupTests.test_active_ride_forward_lookup);
    RUN_TEST(forwardLookupTests.test_erg_slope_quality);
    RUN_TEST(forwardLookupTests.test_flat_row_extrapolation_uses_informative_rows);
    RUN_TEST(forwardLookupTests.test_flat_row_preserves_measured_lookup_and_fallback);
    RUN_TEST(forwardLookupTests.test_flat_row_edges_remain_monotone);
    RUN_TEST(forwardLookupTests.test_flat_row_malformed_donor_is_not_reused);
    RUN_TEST(forwardLookupTests.test_near_flat_repair_uses_measured_edge);
    RUN_TEST(forwardLookupTests.test_near_flat_donor_threshold_and_fallback);
    RUN_TEST(forwardLookupTests.test_near_flat_continuity_and_inverse);
    RUN_TEST(forwardLookupTests.test_near_flat_rejects_malformed_donors);
    TestPTLookupWatts reverseLookupTests;
    RUN_TEST(reverseLookupTests.test_active_ride_reverse_lookup);
    RUN_TEST(reverseLookupTests.test_reverse_lookup_pathological_tables);
    TestPowerTableCsv csvTests;
    RUN_TEST(csvTests.test_active_table_round_trip);
    TestActiveRideTable replayTests;
    RUN_TEST(replayTests.test_active_ride_table_generation);
    RUN_TEST(replayTests.test_compact_status_log_replay);
    RUN_TEST(replayTests.test_status_ride_table_generation);
    RUN_TEST(replayTests.test_active_table_status_prediction_accuracy);
    RUN_TEST(replayTests.test_active_table_transient_power_estimation);
  }

  // ERG ride-log replay and gain scheduling tests
  {
    TestErgLogReplay ergReplayTests;
    RUN_TEST(ergReplayTests.test_active_ride_log_and_gain_limits);
    RUN_TEST(ergReplayTests.test_active_ride_new_gain_replay);
    RUN_TEST(ergReplayTests.test_table_position_confidence);
  }

  // BLE Device Unique Name Tests
  {
    TestAdevName2UniqueName test;
    RUN_TEST(test.test_traditional_device_keeps_address_suffix);
    RUN_TEST(test.test_android_device_no_address_suffix);
    RUN_TEST(test.test_random_address_pattern_detection);
    RUN_TEST(test.test_null_device_handling);
    RUN_TEST(test.test_device_without_name);
    RUN_TEST(test.test_backward_compatibility);
    RUN_TEST(test.test_case_insensitive_device_matching);
  }

  // Paired custom firmware stream tests
  {
    TestSettingsStreamProtocol test;
    RUN_TEST(test.test_begin_shape);
    RUN_TEST(test.test_chunk_bounds);
    RUN_TEST(test.test_offset_response);
    RUN_TEST(test.test_finish_and_abort);
  }

  // Shared endian helper tests
  {
    TestEndian test;
    RUN_TEST(test.test_little_endian_signed_decode_and_round_trip);
    RUN_TEST(test.test_protocol_endian_interoperability);
  }

  // BLE protocol encode/decode round-trip tests
  {
    TestBleWireRoundTrip test;
    RUN_TEST(test.test_factory_preserves_cached_parser_state);
    RUN_TEST(test.test_nimble_uuid_comparison_and_rendering);
    RUN_TEST(test.test_dircon_uuid_round_trip);
    RUN_TEST(test.test_all_custom_characteristic_formats);
    RUN_TEST(test.test_ftms_round_trip);
    RUN_TEST(test.test_csc_round_trip);
    RUN_TEST(test.test_heart_rate_round_trip);
  }

  {
    TestFtmsHoming test;
    RUN_TEST(test.test_repeatable_startup);
    RUN_TEST(test.test_both_ends_and_legacy);
    RUN_TEST(test.test_missing_stuck_and_skipped_reports);
    RUN_TEST(test.test_abort_and_feedback);
    RUN_TEST(test.test_measurement_value_timer);
    RUN_TEST(test.test_report_published_during_read);
    RUN_TEST(test.test_wrong_direction_stops_motor);
    RUN_TEST(test.test_delayed_crossing_after_stop);
    RUN_TEST(test.test_stationary_reading_confirmation);
    RUN_TEST(test.test_adjacent_boundary_noise);
    RUN_TEST(test.test_shifted_crossing_retries);
    RUN_TEST(test.test_responsive_retries_until_deadline);
    RUN_TEST(test.test_accelerated_probe_repeatability);
    RUN_TEST(test.test_one_second_startup_check);
    RUN_TEST(test.test_wide_resistance_four);
    RUN_TEST(test.test_calibrated_startup_and_map);
    RUN_TEST(test.test_stationary_drift_guard);
    RUN_TEST(test.test_sparse_noisy_observations);
    RUN_TEST(test.test_manual_knob_resync);
  }

  {
    TestVirtualGearing test;
    RUN_TEST(test.test_tooth_pairs_and_selection);
    RUN_TEST(test.test_tooth_packet_validation);
    RUN_TEST(test.test_unlimited_default_and_wire);
    RUN_TEST(test.test_ratio_api);
    RUN_TEST(test.test_offset_normalization);
    RUN_TEST(test.test_duplicate_and_identical_ratios);
    RUN_TEST(test.test_profile_bounds_and_scaling);
    RUN_TEST(test.test_offset_overflow);
    RUN_TEST(test.test_packet_validation);
  }

  {
    TestCentralLinkSubscribers test;
    RUN_TEST(test.test_records_and_reports_subscriptions);
    RUN_TEST(test.test_resubscribe_and_unsubscribe);
    RUN_TEST(test.test_disconnect_forgets_only_that_link);
    RUN_TEST(test.test_full_table);
  }

  UNITY_END();
}

void loop() {
  // Empty - required for Arduino
}

// For native testing
#ifndef ARDUINO
int main() {
  // Create test/output directory if it doesn't exist for native builds
  const char* dir_path = "test/output";
// Attempt to create the directory.
// On POSIX systems, mkdir requires <sys/stat.h> and <sys/types.h>.
// Mode 0777 gives read, write, execute permissions for owner, group, and others.
#ifdef _WIN32
  int result = _mkdir(dir_path);
#else
  int result = mkdir(dir_path, 0777);
#endif

  if (result == -1) {
    // If mkdir failed, check why
    if (errno != EEXIST) {
      // EEXIST means the directory already exists, which is not an error for our purpose.
      // For any other error, print it.
      perror("Error creating directory test/output");
      // Depending on requirements, you might want to exit here or let tests proceed/fail.
    }
    // If errno is EEXIST, directory already exists, which is fine.
  }

  setup();
  return 0;
}
#endif
