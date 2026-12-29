"""Peloton pedal references, cadence-only table power and saved-table meter rides."""

import csv
from dataclasses import replace
import json
from pathlib import Path
import tempfile
import unittest

try:
    import numpy as np
    import scipy
except ModuleNotFoundError as exc:
    raise unittest.SkipTest("Install scripts/erg_sim/requirements.txt for the table ride") from exc

from scripts.erg_sim.bikes import load_ptab, profile_from_ptab, travel_max
from scripts.erg_sim.bridge import Bridge, ROOT, build
from scripts.erg_sim.calibrate import fit_pedals, metrics, predict_reference
from scripts.erg_sim.meter_ride import AFTER_TABLE, CADENCE_TEST, grade_learning, grade_meter, replay_meter
from scripts.erg_sim.model import Bike, BikeConfig, equilibrium
from scripts.erg_sim.reference import METER_RECORDING, TABLE_FIELDS, import_table_reference, load_table_reference, read_watt_studio, table_recording
from scripts.erg_sim.runner import run
from scripts.erg_sim.sampling import SensorSchedule
from scripts.erg_sim.table_ride import recorded_workout, reference_predictions, replay, ride_metrics, rise_peaks
from scripts.erg_sim.workout import Segment, Workout

PROFILES = ROOT/"scripts/erg_sim/profiles"
TABLE = PROFILES/"tables/peloton_20261223.ptab"
PROFILE = json.loads((PROFILES/"peloton_20261223.json").read_text(encoding="utf-8"))
REFERENCE = table_recording()
HOLDOUT = table_recording(True)


class TestTableInputs(unittest.TestCase):
    def test_meter_import_padded_uptime_and_numbered_ant_channels(self):
        with tempfile.TemporaryDirectory() as folder:
            log, ride, cleaned = [Path(folder)/name for name in ("log.txt", "ride.csv", "clean.csv")]
            header = ["Seconds", "Power #12345 [ANT+] · Cadence (rpm)", "Power #12345 [ANT+] · Power  (W)",
                      "Power #12345 [ANT+] · Left power (W)", "Grupetto [BLE] · Power (W)",
                      "SmartTest [DirCon] · Power (W)", "SmartTest [DirCon] · FTMS Cadence (rpm)"]
            lines, rows = [], [",".join(header)]
            for i in range(60):
                watts = 100+(i*37) % 151
                lines.append(f"[{10000+i*1000:6d}][E](Main): W={watts} C=85 H=167 G=8 R=50 P=9600->9600 FT=75")
                if i == 12:
                    lines.append("[ 22250][E](FTMS_SERVER): ERG Mode Target: 180")
                if 5 <= i < 55:
                    rows.append(f"{i-5},85,{'' if i == 10 else i},999,888,{'' if i == 9 else watts},85")
            log.write_text("\n".join(lines), encoding="utf-8")
            ride.write_text("\n".join(rows), encoding="utf-8")
            info = import_table_reference(log, ride, cleaned, meter=True)
            self.assertAlmostEqual(info["csv_start_device_seconds"], 15, places=3)
            self.assertNotIn("12345", cleaned.read_text())
            data, events = load_table_reference(cleaned, meter=True)
            np.testing.assert_allclose(events, [[7.25, 180]])
            self.assertEqual(data[0, 1], 5)
            self.assertTrue(np.isnan(data[4, 6]) and np.isnan(data[5, 1]))
            with self.assertRaisesRegex(ValueError, "columns"):
                load_table_reference(cleaned, holdout=True)
            ride.write_text(rows[0].replace("Power #12345", "Power #56789", 1), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "unique ANT"):
                read_watt_studio(ride, meter=True)

    def test_measured_ride_is_a_separate_holdout(self):
        data, events = load_table_reference(METER_RECORDING, meter=True)
        self.assertEqual(len(data), 2595)
        self.assertEqual(np.isnan(data[:, [1, 6, 7]]).sum(axis=0).tolist(), [168, 1, 40])
        self.assertEqual(np.count_nonzero(events[:, 1]), 82)
        score = grade_meter(data[:, 0], data[:, 1], data[:, 2], events, CADENCE_TEST)
        self.assertEqual(score["erg"]["samples"], 2266)
        self.assertEqual(score["outside_test_after_5s"]["samples"], 1736)
        self.assertEqual(score["cadence_test"]["peak_w"], 586.5)
        self.assertEqual(score["cadence_test"]["first_within_15w_s"], 8)
        prediction, lag = reference_predictions(data, PROFILE)
        pedaling = data[:, 2] >= 40
        model, baseline = [metrics(data[pedaling, 1], values[pedaling]) for values in (prediction, lag)]
        self.assertEqual(model["samples"], 2396)
        self.assertLess(model["mae_w"], 7)
        self.assertLess(model["mae_w"], .7*baseline["mae_w"])
        self.assertAlmostEqual(prediction[1092], 586.5, delta=45)

    def test_meter_peak_recovery_does_not_cross_a_new_target(self):
        t = np.arange(6, dtype=float)
        watts = np.array([105, 320, np.nan, 240, 200, 195])
        report = grade_meter(t, watts, np.full(len(t), 85), np.array([[0, 200], [3.5, 195]]), (0, 6))
        self.assertIsNone(report["cadence_test"]["first_within_15w_s"])
        self.assertEqual(report["erg"]["samples"], 5)

    def test_peak_windows_do_not_include_the_next_interval(self):
        trace = np.zeros((25, 16))
        trace[:, 0] = np.arange(len(trace))
        trace[1:6, 1] = trace[9:19, 1] = 200
        trace[1:6, 2], trace[9:14, 2], trace[14:19, 2] = 225, 220, 195
        trace[6, 2] = trace[19, 2] = 500
        events = np.array([[0, 100], [.5, 200], [5.5, 100], [8.5, 200], [18.5, 100]])
        result = rise_peaks(trace, events)["200"]
        self.assertEqual(result["efforts"], 2)
        self.assertEqual(result["worst_peak_w"], 225)
        self.assertEqual(result["following_5s"], {"samples": 5, "mean_w": 195, "min_w": 195, "mae_w": 5})
        self.assertEqual(result["full_efforts"], {"efforts": 2, "mean_w": 216.25, "lowest_mean_w": 207.5})
        trace[:, 0] -= .25
        shifted = rise_peaks(trace, events, min_rise=100, exclude=(0, 6))["200"]
        self.assertEqual(shifted["time_s"], 8.75)
        self.assertEqual(shifted["full_efforts"]["efforts"], 1)
        self.assertEqual(rise_peaks(trace, events, min_rise=101), {})

    def test_sources_alignment_gaps_and_redaction(self):
        with tempfile.TemporaryDirectory() as folder:
            log, ride, cleaned = [Path(folder)/name for name in ("log.txt", "ride.csv", "clean.csv")]
            # Deliberately unrelated pedals and distractor channels. Offset
            # must come from the same instrument in the CSV and device log.
            header = ["Seconds", "Grupetto [DirCon] · Power (W)", "SmartTest [DirCon] · FTMS Cadence (rpm)",
                      "Assioma [ANT+] · Cadence (rpm)", "SmartTest [DirCon] · Power  (W)",
                      "Assioma [ANT+] · Power  (W)", "Assioma [ANT+] · Left power (W)", "UTC"]
            rows, lines = [], ["[111500][E](FTMS_SERVER): ERG Mode Target: 175"]
            for i in range(60):
                value = 100+(i*37) % 151
                lines.append(f"\t{i}\t[{100000+i*1000}][E](Main): W={value} C=85 H=167 G=8 R=50 P={10000+i}->14500 FT=99.5")
                if 5 <= i < 55:
                    rows.append([i-5, 800, 85, "" if i == 10 else 95, value,
                                 "" if i == 10 else 3*i, 444, "private"])
            log.write_text("\n".join(sorted(lines, key=lambda s: int(s.split("[")[1].split("]")[0]))), encoding="utf-8")
            with ride.open("w", encoding="utf-8-sig", newline="") as stream:
                csv.writer(stream).writerows([header, *rows])
            info = import_table_reference(log, ride, cleaned)
            self.assertAlmostEqual(info["csv_start_device_seconds"], 105, places=3)
            self.assertNotIn("private", cleaned.read_text())
            data, events = load_table_reference(cleaned)
            np.testing.assert_allclose(events, [[6.5, 175]])
            self.assertEqual(len(data), 50)
            self.assertEqual(data[0, 1], 15)
            self.assertTrue(np.isnan(data[5, 1]))
            self.assertEqual(data[5, 2], 95)
            self.assertEqual(data[7, 3:6].tolist(), [10012, 14500, 175])
            self.assertEqual(data[7, 8:].tolist(), [99.5, .5])
            self.assertEqual(ride_metrics(data)["table_minus_pedals"]["samples"], 49)
            log.write_text("\n".join(line for line in lines if not any(
                f"[{ms}]" in line for ms in (120000, 121000, 122000))), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "gap"):
                import_table_reference(log, ride, cleaned)
            # A holdout can have independent gaps on each device. Keep the
            # original clock, and never synthesize reference watts or motion.
            rows[0][2] = rows[10][4] = ""
            with ride.open("w", encoding="utf-8-sig", newline="") as stream:
                csv.writer(stream).writerows([header, *rows])
            with self.assertRaisesRegex(ValueError, "SmartTest"):
                import_table_reference(log, ride, cleaned)
            info = import_table_reference(log, ride, cleaned, holdout=True)
            self.assertAlmostEqual(info["csv_start_device_seconds"], 105, places=3)
            self.assertEqual(info["overlap_records"], 45)
            data, _ = load_table_reference(cleaned, holdout=True)
            self.assertTrue(np.isnan(data[10, 6]))
            self.assertTrue(np.isnan(data[15:18, [3, 4, 8]]).all())
            self.assertEqual(ride_metrics(data)["table_minus_pedals"]["samples"], 48)
            ride.write_text(",".join(header+[header[4]]), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "unique"):
                read_watt_studio(ride)

    def test_reference_keeps_power_gaps_and_rejects_long_cadence_gaps(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)/"gaps.csv"
            data = np.loadtxt(REFERENCE, skiprows=1, delimiter=",", max_rows=10)
            data[3:5, 1:3] = np.nan
            data[:, 7] = np.nan  # Logs without a flywheel column still contain usable power.
            path.with_suffix(".targets.csv").write_text("time_s,target_w\n1.5,135\n", encoding="utf-8")

            def load():
                np.savetxt(path, data, delimiter=",", header=",".join(TABLE_FIELDS), comments="")
                return load_table_reference(path)[0]

            filled = load()
            self.assertTrue(np.isnan(filled[3:5, 1]).all())
            self.assertTrue(np.isfinite(filled[:, 2]).all())
            data[5, 2] = np.nan
            with self.assertRaisesRegex(ValueError, "crank"):
                load()
            self.assertTrue(np.isfinite(load_table_reference(path, holdout=True)[0][:, 2]).all())
            data[6, 2] = np.nan
            with self.assertRaisesRegex(ValueError, "crank"):
                load()
            with self.assertRaisesRegex(ValueError, "crank"):
                load_table_reference(path, holdout=True)
            data[:, 1] = np.nan
            with self.assertRaisesRegex(ValueError, "Invalid table"):
                load()

    def test_subsecond_ftms_commands_and_exit_survive_import(self):
        data, events = load_table_reference(REFERENCE)
        workout, start = recorded_workout(events, len(data))
        self.assertAlmostEqual(start, 17.469)
        self.assertAlmostEqual(workout.duration, 3739.704)
        self.assertEqual([workout.at(t)[0] for t in (619, 619.5, 619.7, 3739.6)], [200, 205, 215, 70])
        self.assertEqual(len(workout.segments), 93)  # One lead-in and 92 FTMS targets.
        with self.assertRaisesRegex(ValueError, "No recorded ERG"):
            recorded_workout(np.array([[0, 0]]), len(data))

    def test_independent_ride_scores_the_frozen_bike_without_crossing_a_log_gap(self):
        with self.assertRaisesRegex(ValueError, "Invalid table"):
            load_table_reference(HOLDOUT)
        data, events = load_table_reference(HOLDOUT, holdout=True)
        self.assertEqual(len(data), 2565)
        self.assertEqual(np.count_nonzero(events[:, 1]), 82)
        summary = ride_metrics(data)
        self.assertEqual(summary["missing_pedal_seconds"], 308)
        self.assertEqual(summary["missing_table_seconds"], 13)
        self.assertEqual(summary["missing_motor_seconds"], 10)
        self.assertEqual(summary["table_minus_pedals"]["samples"], 2249)
        self.assertAlmostEqual(summary["table_minus_pedals"]["bias_w"], -1.998, places=3)
        self.assertEqual(summary["largest_gap"]["time_s"], 987)
        self.assertEqual(summary["highest_observed_pedals"]["time_s"], 1859)
        self.assertEqual(summary["highest_observed_pedals"]["pedal_w"], 411)
        sustained = summary["erg_after_5s_by_target"]["330"]
        self.assertEqual(sustained["samples"], 258)
        self.assertAlmostEqual(sustained["bias_w"], -10.95, places=2)
        predicted, simple = reference_predictions(data, PROFILE)
        np.testing.assert_array_equal(np.flatnonzero(np.isnan(data[:, 3])), np.arange(155, 165))
        for signal in (predicted, simple):
            np.testing.assert_array_equal(np.flatnonzero(np.isnan(signal)), np.arange(155, 170))
        score = metrics(data[:, 1], predicted)
        self.assertEqual(score["samples"], 2248)
        self.assertLess(score["mae_w"], 6.5)
        self.assertLess(score["mae_w"], .75*metrics(data[:, 1], simple)["mae_w"])
        self.assertLess(abs(score["bias_w"]), 1)
        # No Assioma watts, controller outputs, commands, targets or logged
        # heat may initialize the model or patch holes in either brake curve.
        data[:, [1, 4, 5, 6, 7, 8, 9]] = 999
        np.testing.assert_allclose(reference_predictions(data, PROFILE), [predicted, simple])

    def test_sparse_export_preserves_grid_and_missing_positions(self):
        table = load_ptab(TABLE)
        self.assertEqual(travel_max(table)[0], 29271)
        self.assertEqual(table["watts"], list(range(0, 900, 30)))
        self.assertEqual(table["positions"][0][:6], [None, 9380, 10220, None, None, 14920])
        self.assertEqual(sum(x is not None for row in table["positions"] for x in row), 99)
        cfg = BikeConfig(**profile_from_ptab(TABLE, PROFILE)["bike"])
        self.assertAlmostEqual(equilibrium(cfg, 12480, 80), 150)
        self.assertLess(equilibrium(cfg, 8300, 80), 30)
        self.assertGreater(equilibrium(cfg, 8300, 80), 20)
        for rpm in (60, 82, 100, 109):
            curve = [equilibrium(cfg, p, rpm) for p in range(0, 29271, 50)]
            self.assertTrue(np.all(np.diff(curve) >= -1e-9))
        with tempfile.TemporaryDirectory() as folder:
            broken = Path(folder)/"mixed.ptab"
            broken.write_text(TABLE.read_text().replace("60RPM,", "60RPM,,"), encoding="utf-8")
            with self.assertRaises(ValueError):
                load_ptab(broken)


class TestPedalModel(unittest.TestCase):
    def test_crank_work_changes_sign_and_does_not_heat_the_brake(self):
        cfg = BikeConfig(crank_inertia_kg_m2=10, heat_coefficient_per_c=.002, lag_s=0, delay_s=0, noise_w=0)
        crank = Bike(cfg, 14000, 80)
        brake = Bike(replace(cfg, crank_inertia_kg_m2=0), 14000, 80)
        work = []
        for t, rpm in enumerate((90, 90, 80), 1):
            for bike in (crank, brake):
                bike.advance(t, 1, 0, rpm)
            work.append(crank.delayed_power-brake.delayed_power)
            self.assertEqual(crank.heat, brake.heat)
        energy = .5*10*((90*np.pi/30)**2-(80*np.pi/30)**2)
        np.testing.assert_allclose(work, [energy, 0, -energy])
        self.assertLess(brake.delayed_power, Bike(cfg, 14000, 80).delayed_power)
        for key in ("crank_inertia_kg_m2", "inertia_lag_s", "heat_coefficient_per_c"):
            with self.assertRaises(ValueError):
                replace(cfg, **{key: -1})

    def test_live_bike_and_vectorized_prediction_agree_through_surge_and_recovery(self):
        data = load_table_reference(REFERENCE)[0][2670:2750].copy()
        data[:, 0] -= data[0, 0]
        cfg = BikeConfig(**PROFILE["bike"])
        expected = predict_reference(data, cfg, measured_start=False)
        bike = Bike(cfg, data[0, 3], data[0, 2])
        samples = [bike.delayed_power]
        for tick in range(1, 10*(len(data)-1)+1):
            t = tick/10
            pos = float(np.interp(t, data[:, 0], data[:, 3]))
            rpm = float(np.interp(t, data[:, 0], data[:, 2]))
            bike.advance(t, .1, float(pos-bike.position), rpm)
            if tick % 10 == 0:
                samples.append(bike.delayed_power)
        np.testing.assert_allclose(samples, expected, atol=1e-6)

    def test_pedal_holdout_beats_separately_refitted_lag_only_model(self):
        data, _ = load_table_reference(REFERENCE)
        summary = ride_metrics(data)
        self.assertEqual(summary["missing_pedal_seconds"], 164)
        self.assertEqual(summary["table_minus_pedals"]["samples"], 3601)
        self.assertAlmostEqual(summary["table_minus_pedals"]["bias_w"], -2.0545, places=3)
        self.assertEqual(summary["erg_first_5s_of_220w_steps"]["samples"], 146)
        self.assertEqual(summary["erg_after_5s"]["samples"], 3139)
        self.assertEqual(summary["largest_gap"]["time_s"], 2693)
        high = summary["erg_after_5s_by_target"]["355"]
        self.assertEqual((high["efforts"], high["efforts_reading_low"]), (15, 15))
        self.assertAlmostEqual(high["bias_w"], -10.99, places=2)
        self.assertEqual(high["stable_motion"]["samples"], 224)
        self.assertAlmostEqual(high["stable_motion"]["bias_w"], -10.64, places=2)
        holdout = data[:, 0] >= PROFILE["identification"]["training_end_s"]
        pred, baseline = [predict_reference(data, BikeConfig(**PROFILE[key]), measured_start=False)
                          for key in ("bike", "lag_only_bike")]
        check = metrics(data[holdout, 1], pred[holdout])
        self.assertEqual(check["samples"], 1243)
        self.assertLess(check["mae_w"], 7)
        self.assertLess(check["rmse_w"], 11)
        self.assertLess(check["mae_w"], .75*metrics(data[holdout, 1], baseline[holdout])["mae_w"])
        # Even impossible targets, table output, and holdout watts must not
        # alter the fit. Recompute, rather than trusting a saved grade.
        data[:, 4:] = 9999
        data[holdout, 1] = 9999
        refit = fit_pedals(data, 29271)
        actual = predict_reference(data, BikeConfig(**refit["bike"]), measured_start=False)
        self.assertLess(np.mean(np.abs(actual-pred)), .2)

    def test_heat_and_inertia_each_help_on_other_chronological_splits(self):
        data, _ = load_table_reference(REFERENCE)
        for fraction in (.5, .75):
            with self.subTest(training_fraction=fraction):
                stats = fit_pedals(data, 29271, fraction)["identification"]
                mae = stats["holdout"]["mae_w"]
                self.assertLess(mae, .8*stats["lag_only_holdout"]["mae_w"])
                self.assertLess(mae, stats["lag_and_heat_holdout"]["mae_w"])
                self.assertLess(mae, stats["lag_and_inertia_holdout"]["mae_w"])

    def test_all_355w_efforts_unseen_during_fit(self):
        data, events = load_table_reference(REFERENCE)
        first = events[events[:, 1] == 355, 0][0]
        fit = fit_pedals(data, 29271, first/data[-1, 0])
        # Only two paired training seconds reach 15,000 steps. Fitting
        # another slope to those few steps made all 15 repeats unreliable.
        effort = (data[:, 5] == 355) & np.isfinite(data[:, 1])
        self.assertEqual(effort.sum(), 431)
        self.assertGreater(data[effort, 0].min(), fit["identification"]["training_end_s"])
        for key in ("bike", "lag_only_bike"):
            config = BikeConfig(**fit[key])
            self.assertEqual(config.position_knots[-2:], [15000, 29271])
            pred = predict_reference(data, config, measured_start=False)
            self.assertLess(metrics(data[effort, 1], pred[effort])["mae_w"], 13 if key == "bike" else 18)
            if key == "bike":
                settled = effort & (data[:, 9] >= 5)
                self.assertLess(metrics(data[settled, 1], pred[settled])["mae_w"], 10)


class TestTableController(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.folder = Path(cls.temp.name)
        cls.exe = build(cls.folder/"native", packet_ingress=True, timed_stepper=True)
        cls.component = build(cls.folder/"component", packet_ingress=True)

    def run_355_step(self, name, cadence, dropouts=(), period=.25):
        # Synthetic delays and surges exercise events that a one-second
        # recording can't resolve. Observe at 10 Hz without sending pedal data.
        cfg = replace(BikeConfig(**PROFILE["bike"]), sample_period_s=.1, noise_w=0)
        workout = Workout([Segment(12, 135, 135), Segment(24, 355, 355), Segment(14, 135, 135)])
        return run(workout, cfg, self.exe, self.folder/name, packet_ingress=True, power_table=TABLE,
                   initial_position=12000, sensitivity=3, shift_step=1200, cadence_trace=np.asarray(cadence),
                   cadence_schedule=SensorSchedule(period, dropouts=dropouts))

    def test_csc_dropout_ends_seek_even_while_table_watts_keep_changing(self):
        trace, meta = self.run_355_step("drop", [[0, 85], [12, 85], [14, 98], [19, 98], [40, 85]],
                                      dropouts=((12.5, 16.5),))
        self.assertEqual(meta["sensor_counts"]["cadence"]["dropped"], 16)
        t = trace[:, 0]
        self.assertTrue(trace[(t >= 12) & (t < 13), 8].any())
        stale = trace[(t >= 14) & (t < 16.5)]
        self.assertGreater(np.ptp(stale[:, 13]), 20)
        self.assertFalse(stale[:, 8].any())
        self.assertEqual(np.ptp(stale[:, 6]), 0)
        self.assertLess(trace[(t >= 17) & (t < 19), 6].min(), stale[-1, 6])
        self.assertAlmostEqual(trace[(t >= 21) & (t < 26), 13].mean(), 355, delta=15)

    def test_rising_cadence_lightens_brake_before_reaching_target(self):
        trace, _ = self.run_355_step("surge", [[0, 85], [13.5, 85], [14.5, 105], [21, 105],
                                               [26, 99], [35, 100], [40, 85]])
        effort = trace[(trace[:, 1] == 355) & (trace[:, 0] < 20)]
        early = (effort[1:, 13] < 355) & (effort[1:, 14] > 85) & (effort[1:, 8] > 0)
        self.assertTrue((np.diff(effort[:, 6])[early] < -300).any())
        self.assertLessEqual(effort[:, 13].max(), 375)
        self.assertAlmostEqual(trace[(trace[:, 0] >= 21) & (trace[:, 0] < 26), 13].mean(), 355, delta=15)
        self.assertAlmostEqual(trace[-1, 13], 135, delta=10)

    def test_cadence_surge_releases_high_side_seek_and_reduces_resistance(self):
        for period, rpm in [(1, 105), (.25, 115)]:
            with self.subTest(period=period, rpm=rpm):
                trace, _ = self.run_355_step(f"surge-{period}", [[0, 85], [13.5, 85], [14.5, rpm],
                                             [21, rpm], [26, 99], [35, 100], [40, 85]], period=period)
                # Stop at the first crossing. Pedal inertia can keep reported
                # watts rising after the controller has already released.
                crossings = np.flatnonzero(trace[:, 13] > 375)
                self.assertGreater(len(crossings), 0)
                spike = int(crossings[0])
                self.assertTrue(trace[spike-1, 8])
                self.assertFalse(trace[spike+1, 8])
                self.assertLess(trace[spike+1, 6], trace[spike-1, 4])
                self.assertLess(trace[spike+8, 4], trace[spike-1, 4])
                self.assertAlmostEqual(trace[-1, 13], 135, delta=10)

    def test_steady_cadence_lands_at_the_requested_table_watts(self):
        for rpm in (84, 90, 95, 100):
            with self.subTest(rpm=rpm):
                trace, _ = self.run_355_step(f"steady-{rpm}", [[0, rpm], [50, rpm]], period=1)
                # The command is visible one motor tick after the FTMS step.
                move = trace[(trace[:, 0] > 12) & (trace[:, 0] < 15)]
                first = move[0, 6]
                self.assertGreater(first, move[0, 4])
                arrival = np.flatnonzero(move[:, 4] == first)
                self.assertGreater(len(arrival), 0)
                np.testing.assert_array_equal(move[:arrival[0]+1, 6], first)
                # Test consistency with the table. The independent bike model
                # can still have a different power at this physical position.
                hold = trace[(trace[:, 0] >= 22) & (trace[:, 0] < 35)]
                self.assertLessEqual(np.max(np.abs(hold[:, 13]-355)), 2)
                np.testing.assert_array_equal(hold[:, 9], 355)

    def test_full_csc_only_erg_replay(self):
        data, events = load_table_reference(REFERENCE)
        scores, meta = replay(data, events, PROFILE, TABLE, self.exe, self.folder/"ride")
        self.assertAlmostEqual(scores["duration_s"], 3722.235)
        self.assertEqual(scores["segments"], 92)
        self.assertEqual(meta["power_table"]["supported_cells"], 99)
        self.assertEqual(meta["sensor_counts"]["power"]["delivered"], 0)
        self.assertEqual(meta["packet_ingress_evidence"]["processed"], 14959)
        self.assertEqual(scores["firmware_minus_smarttest"]["samples"], 3722)
        self.assertEqual(scores["modeled_pedals_minus_assioma"]["samples"], 3561)
        self.assertLess(scores["firmware_minus_smarttest"]["mae_w"], 4)
        self.assertLess(scores["firmware_minus_smarttest_first_5s"]["mae_w"], 7.5)
        self.assertLess(scores["modeled_pedals_minus_assioma"]["mae_w"], 10)
        self.assertLess(scores["position_mae_steps"], 150)
        self.assertLess(scores["estimated_flywheel_mae_f"], 1)
        trace = np.loadtxt(self.folder/"ride/trace.csv", delimiter=",", skiprows=1)
        # Without slip the bike and the controller must see the same position
        # at a sample boundary, including during a fast move.
        np.testing.assert_array_equal(trace[:, 4], trace[:, 5])
        self.assertGreater(meta["motor_travel_steps"], np.abs(np.diff(trace[:, 4])).sum())
        self.assertTrue(np.all(trace[:18, 4] == PROFILE["start_position"]))
        self.assertGreater(trace[17, 13], 0)
        self.assertGreater(trace[18, 4], trace[17, 4])
        # Check how the high-power repeats felt at the pedals independently of
        # the firmware estimate. A future controller may reduce the measured gap.
        high = scores["erg_after_5s_by_target"]["355"]
        self.assertEqual(high["samples"], 358)
        self.assertAlmostEqual(high["mean_pedals_w"], 366.27, delta=15)

    def test_one_hz_repeated_rises_at_the_pedals(self):
        data, events = load_table_reference(REFERENCE)
        scores, meta = replay(data, events, PROFILE, TABLE, self.exe, self.folder/"ride-1hz", cadence_period=1)
        self.assertEqual(meta["sensor_counts"]["power"]["delivered"], 0)
        high = scores["modeled_pedal_peaks_first_5s_by_target"]["355"]
        self.assertEqual(high["efforts"], 15)
        # The same ride without the estimator averaged 431 W and peaked at
        # 525 W. Grade the independent pedals, including the transient.
        self.assertLess(high["mean_peak_w"], 400)
        self.assertLess(high["worst_peak_w"], 470)
        self.assertEqual(high["following_5s"]["samples"], 75)
        self.assertLess(high["following_5s"]["mae_w"], 20)
        self.assertAlmostEqual(high["following_5s"]["mean_w"], 355, delta=10)
        self.assertLess(scores["firmware_minus_modeled_pedals_first_5s"]["mae_w"], 23)
        self.assertLess(scores["modeled_pedals_minus_target"]["mae_w"], 12.3)
        self.assertAlmostEqual(scores["erg_after_5s_by_target"]["355"]["mean_pedals_w"], 355, delta=15)

    def test_independent_ride_limits_peaks_without_losing_the_next_five_seconds(self):
        # Retain the original component-model limits for comparisons with
        # historical runs, including the unfavorable quarter-second offset.
        self.check_independent_ride(self.component, "component", {0: (395, 405), .25: (395, 405)})

    def test_independent_ride_with_queued_motor(self):
        # Develop's worst independent pedal peaks at the corresponding
        # offsets. The last two catch the forecast's worst 325 and 315 W
        # efforts over a sweep of all 50 possible 20 ms offsets at 1 Hz.
        self.check_independent_ride(self.exe, "SS2KStepper", {0: (382, 430), .25: (382, 410),
                                                             .30: (382, 420), .68: (380, 429)})

    def check_independent_ride(self, exe, motor, limits):
        data, events = load_table_reference(HOLDOUT, holdout=True)
        for phase, ceilings in limits.items():
            with self.subTest(phase=phase, motor=motor):
                scores, meta = replay(data, events, PROFILE, TABLE, exe, self.folder/f"holdout-{motor}-{phase}",
                                      cadence_period=1, cadence_phase=phase)
                self.assertEqual(meta["initial_position_steps"], 9600)
                self.assertEqual(meta["motor_model"], motor)
                self.assertEqual(meta["sensor_counts"]["power"]["delivered"], 0)
                self.assertEqual(meta["sensor_schedules"]["cadence"]["phase_s"], phase)
                self.assertEqual(scores["segments"], 82)
                self.assertLess(scores["position_mae_steps"], 110)
                self.assertLess(scores["modeled_pedals_minus_target"]["mae_w"], 14)
                # A strategy that simply backs off too far must fail.
                for target, ceiling in zip((315, 325), ceilings):
                    peak = scores["modeled_pedal_peaks_first_5s_by_target"][str(target)]
                    self.assertEqual(peak["efforts"], 10)
                    self.assertLessEqual(peak["peaks_below_target"], 6)
                    self.assertLess(peak["mean_peak_w"], target+25)
                    self.assertLess(peak["worst_peak_w"], ceiling)
                    recovery = peak["following_5s"]
                    self.assertEqual(recovery["samples"], 50)
                    self.assertAlmostEqual(recovery["mean_w"], target, delta=15)
                    self.assertGreater(recovery["min_w"], target-45)
                    self.assertLess(recovery["mae_w"], 17)
                    self.assertEqual(peak["full_efforts"]["efforts"], 10)
                    self.assertAlmostEqual(peak["full_efforts"]["mean_w"], target, delta=15)
                    self.assertGreater(peak["full_efforts"]["lowest_mean_w"], target-25)

    def test_combined_pedals_replay_cadence_test_and_learn(self):
        data, events = load_table_reference(METER_RECORDING, meter=True)
        for phase in (0, .3):
            output = self.folder/f"combined-{phase}"
            scores, meta = replay_meter(data, events, PROFILE, TABLE, self.exe, output, phase=phase, test_window=CADENCE_TEST)
            trace = np.loadtxt(output/"trace.csv", delimiter=",", skiprows=1)
            self.assertEqual(meta["motor_model"], "SS2KStepper")
            self.assertEqual(meta["packet_ingress_evidence"]["processed"], 2529)
            self.assertEqual(meta["sensor_counts"]["cadence"]["acquired"], 0)
            self.assertEqual(trace[0, 7], 99)
            self.assertGreater(meta["power_table"]["supported_cells"], 99)
            table = grade_learning(TABLE, AFTER_TABLE, output, PROFILE["bike"]["max_position"])
            self.assertEqual((table["added"], table["revised"], table["removed"]), (5, 36, 0))
            self.assertEqual(table["paired_revisions"], 36)
            self.assertGreaterEqual(table["reproduced_additions"], 4)
            self.assertLess(table["modeled_mae_steps"], .6*table["initial_mae_steps"])
            lead = trace[:, 0] < 119.534
            self.assertTrue((trace[lead, 4] == 9600).all())
            np.testing.assert_array_equal(trace[:, 2], trace[:, 13])  # Report exactly the delivered meter watts.
            np.testing.assert_array_equal(trace[:, 1], trace[:, 9])
            self.assertFalse(trace[:, 12].any())
            self.assertTrue(trace[:, 8].any())
            self.assertLess(scores["outside_test_after_5s"]["mae_w"], 8)
            rises = scores["rises_100w_outside_test"]
            self.assertEqual({key: group["efforts"] for key, group in rises.items()}, {"315": 7, "325": 10, "330": 1})
            self.assertLess(rises["325"]["worst_peak_w"], 390)
            self.assertLess(rises["325"]["following_5s"]["mae_w"], 22)
            self.assertAlmostEqual(scores["cadence_test"]["peak_w"], 586.5, delta=55)
            self.assertLessEqual(scores["cadence_test"]["first_within_15w_s"], 9)
            if not phase:
                self.assertLess(scores["modeled_minus_recorded_pedals"]["mae_w"], 10)
                self.assertLess(scores["estimated_flywheel_mae_f"], 1)
                self.assertLess(scores["position_mae_steps"], 180)
            else:
                self.assertNotIn("modeled_minus_recorded_pedals", scores)
            with (output/"sensor_packets.csv").open(newline="") as stream:
                packets = list(csv.DictReader(stream))
            self.assertEqual(len(packets), len(trace))
            self.assertTrue(all(row["characteristic"] == "2a63" and row["payload_hex"].startswith("2000")
                                and len(row["payload_hex"]) == 16 for row in packets))

    def test_meter_replay_has_no_access_to_measured_power_or_motion(self):
        data, events = load_table_reference(METER_RECORDING, meter=True)
        original = data[:170].copy()
        changed = original.copy()
        changed[:, [1, 4, 6, 7, 8]] = 999
        changed[1:, 3] = 22000
        for tag, records in (("original", original), ("changed", changed)):
            replay_meter(records, events, PROFILE, TABLE, self.exe, self.folder/tag)
        for filename in ("sensor_packets.csv", "trace.csv", "power_table.json"):
            self.assertEqual((self.folder/"original"/filename).read_bytes(), (self.folder/"changed"/filename).read_bytes())

    def test_combined_meter_noise_is_optional_and_reproducible(self):
        data, events = load_table_reference(METER_RECORDING, meter=True)
        packets = []
        for i, seed in enumerate((None, 27, 27)):
            output = self.folder/f"noise-{i}"
            _, meta = replay_meter(data[:130], events, PROFILE, TABLE, self.exe, output, noise_seed=seed)
            self.assertEqual(meta["noise_w"], 0 if seed is None else PROFILE["bike"]["noise_w"])
            packets.append((output/"sensor_packets.csv").read_bytes())
        self.assertNotEqual(packets[0], packets[1])
        self.assertEqual(packets[1], packets[2])

    def test_combined_meter_freezes_both_fields_at_acquisition_and_drops_both_together(self):
        cfg = replace(BikeConfig(**PROFILE["bike"]), noise_w=0)
        workout = Workout([Segment(9, 135, 135)])
        for name, delay, gaps in (("sent", 0, ()), ("delayed", .4, ((2, 5),))):
            trace, meta = run(workout, cfg, self.exe, self.folder/name, packet_ingress=True, meter_table=TABLE, meter_crank=True,
                              initial_position=11500, cadence_trace=np.array([[0, 78], [9, 109]]), control_start_s=8,
                              power_schedule=SensorSchedule(1, latency_s=delay, dropouts=gaps))
            with (self.folder/name/"sensor_packets.csv").open(newline="") as stream:
                packets = {float(row["acquired_s"]): row["payload_hex"] for row in csv.DictReader(stream)}
            if not delay:
                reference = packets
            else:
                self.assertEqual(meta["sensor_counts"]["power"]["dropped"], 3)
                np.testing.assert_allclose(trace[:, 0], [.4, 1.4, 5.4, 6.4, 7.4, 8.4])
                self.assertEqual(packets, {t: value for t, value in reference.items() if not 2 <= t < 5})
        with self.assertRaisesRegex(ValueError, "no separate cadence"):
            run(workout, cfg, self.exe, self.folder/"invalid", packet_ingress=True, meter_table=TABLE, meter_crank=True,
                cadence_schedule=SensorSchedule(1))

    def test_combined_pedals_steady_and_delayed_acceleration(self):
        # A single RPM of advance can precede a real surge. Ignoring it
        # entirely caused ~500 W peaks with the 600 ms packet offset.
        cfg = replace(BikeConfig(**PROFILE["bike"]), noise_w=0)
        workout = Workout([Segment(90, 135, 135)] + [Segment(35, 355, 355), Segment(35, 135, 135)]*5)
        starts = np.arange(5)*70+90
        surge = [[0, 82]]
        for start, rise in zip(starts, (8, 11, 14, 17, 20)):
            surge.extend([[start-1, 82], [start+1, 83], [start+3, 82+rise], [start+6, 84+rise],
                          [start+12, 82+.75*rise], [start+34.5, 82+.7*rise], [start+41, 82]])
        for label, cadence, upper in (("steady", [[0, 82]], 365), ("delayed", surge, 460)):
            trace, _ = run(workout, cfg, self.exe, self.folder/label, packet_ingress=True, meter_table=TABLE, meter_crank=True,
                           initial_position=11500, sensitivity=3, shift_step=1200, cadence_trace=np.asarray(cadence),
                           power_schedule=SensorSchedule(1, phase_s=.6))
            for start in starts:
                age = trace[:, 0]-start
                early = trace[(age >= 0) & (age < 7), 2]
                self.assertLess(early.max(), upper)
                self.assertLess(np.abs(trace[(age >= 10) & (age < 35), 2]-355).mean(), 9)

    def test_combined_meter_rejects_csc_even_after_reconnect(self):
        with Bridge(self.exe, self.folder/"meter.log", packet_ingress=True, meter_table=TABLE, meter_crank=True, hi=29271) as bridge:
            for reconnect in (False, True):
                if reconnect:
                    bridge.connection(False)
                    bridge.connection(True)
                with self.assertRaisesRegex(RuntimeError, "packet rejected"):
                    bridge.notify(0x2a5b, b"\x02\0\0\0\0")
                bridge.notify(0x2a63, b"\x20\0\xc8\0\1\0\0\x04")
                bridge.tick(bridge.now_ms+20, 0, 0, False)
                self.assertEqual(bridge.firmware_watts, 200)

    def test_meter_lookups_across_five_accelerations(self):
        self.check_meter_lookups(self.component, "component")

    def test_meter_lookups_with_queued_motor(self):
        self.check_meter_lookups(self.exe, "SS2KStepper")

    def check_meter_lookups(self, exe, motor):
        # An independent CPS meter supplies every watt. Let it establish
        # confidence in the saved table before the first increase.
        cfg = replace(BikeConfig(**PROFILE["bike"]), noise_w=0)
        workout = Workout([Segment(90, 135, 135)] + [Segment(35, 355, 355), Segment(35, 135, 135)]*5)
        cadence = [[0, 82]]
        starts = np.arange(5)*70+90
        for start, rise in zip(starts, (8, 11, 14, 17, 20)):
            cadence.extend([[start-.5, 82], [start+1, 82+.4*rise], [start+3, 82+rise], [start+6, 84+rise],
                            [start+12, 82+.75*rise], [start+34.5, 82+.7*rise], [start+41, 82]])
        trace, meta = run(workout, cfg, exe, self.folder/f"meter-{motor}", packet_ingress=True, meter_table=TABLE,
                          initial_position=11500, sensitivity=3, shift_step=1200, cadence_trace=np.asarray(cadence),
                          power_schedule=SensorSchedule(1), cadence_schedule=SensorSchedule(1))
        self.assertEqual(meta["motor_model"], motor)
        self.assertEqual(meta["sensor_counts"]["power"]["delivered"], 440)
        self.assertEqual(meta["packet_ingress_evidence"]["final_power_w"], trace[-1, 14])
        self.assertEqual(trace[0, 7], 99)
        peaks, delivered = [], []
        for start in starts:
            effort = trace[(trace[:, 0] >= start) & (trace[:, 0] < start+35)]
            age = effort[:, 0]-start
            self.assertTrue(effort[age < 5, 8].any())
            np.testing.assert_array_equal(effort[:, 9], 355)
            peaks.append(effort[age < 7, 2].max())
            delivered.append(effort[age < 7, 14].max())
            if motor == "component":
                self.assertLess(np.abs(effort[(age >= 10) & (age < 12), 2]-355).min(), 10)
            else:
                # With braking and reversal, grade the whole recovery and
                # delivered work, including any time spent below target.
                self.assertLess(np.abs(effort[age >= 10, 2]-355).mean(), 7)
                self.assertAlmostEqual(effort[:, 2].mean(), 355, delta=12)
            self.assertLess(np.abs(effort[age >= 12, 2]-355).mean(), 8)
        self.assertLess(np.mean(peaks), 415)
        self.assertLess(max(peaks), 460)
        self.assertLess(max(delivered), 445)

    def test_power_is_an_independent_observer(self):
        config = BikeConfig(**PROFILE["bike"])
        workout = Workout([Segment(30, 135, 135, 85), Segment(30, 355, 355, 100), Segment(30, 135, 135, 85)])
        def simulate(scale):
            cfg = replace(config, watts_at_80rpm=[scale*w for w in config.watts_at_80rpm])
            return run(workout, cfg, self.exe, self.folder/str(scale), packet_ingress=True,
                       power_table=TABLE, initial_position=11500, sensitivity=3)[0]
        normal, biased = simulate(1), simulate(1.5)
        self.assertGreater(np.mean(np.abs(normal[:, 2]-biased[:, 2])), 70)
        np.testing.assert_array_equal(normal[:, 3:], biased[:, 3:])
        self.assertGreater(np.ptp(normal[:, 5]), 2500)
        self.assertTrue(normal[:, 8].any())
        self.assertLess(abs(normal[-1, 13]-135), 10)
        with (self.folder/"1/sensor_packets.csv").open(newline="") as stream:
            self.assertEqual({row["characteristic"] for row in csv.DictReader(stream)}, {"2a5b"})

    def test_invalid_coordinates_and_meter_packets_are_rejected(self):
        def bridge(**kwargs):
            return Bridge(self.exe, self.folder/"guard.log", packet_ingress=True, power_table=TABLE, **kwargs)
        with self.assertRaisesRegex(ValueError, "homed"):
            bridge(homed=False)
        with self.assertRaisesRegex(ValueError, "HMax"):
            bridge(hi=29725)
        with self.assertRaisesRegex(ValueError, "either"):
            bridge(hi=29271, meter_table=TABLE)
        with bridge(hi=29271) as device:
            self.assertEqual(device.power_table()["cells"][:2], [[-32768, 0], [938, 4]])
            for reconnect in (False, True):
                if reconnect:
                    device.connection(False)
                    device.connection(True)
                with self.assertRaisesRegex(RuntimeError, "packet rejected"):
                    device.notify(0x2a63, b"\0\0\xc8\0")
