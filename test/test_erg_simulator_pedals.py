"""Causal 1 Hz cadence, live brake response and ERG lookup projection."""

from pathlib import Path
import subprocess
import tempfile
import unittest

try:
    import numpy as np
except ModuleNotFoundError as exc:
    raise unittest.SkipTest("Install scripts/erg_sim/requirements.txt for the pedal replay") from exc

from scripts.erg_sim import pedals
from scripts.erg_sim.bridge import ROOT
from scripts.erg_sim.reference import METER_RECORDING, load_table_reference, table_recording


class TestPredictedPedals(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.folder = Path(tmp.name)
        cls.exe = pedals.build(cls.folder)
        cls.data, _ = load_table_reference(pedals.REFERENCE)
        cls.device = pedals.load_device(pedals.REFERENCE.with_suffix(".device.csv"))
        cls.pred, cls.age = pedals.predict(cls.exe, pedals.TABLE, cls.device)

    def test_energy_sign_timing_noise_and_limits(self):
        source = r"""
#include <cassert>
#include "PredictedPedals.h"
using Estimate = PredictedPedals<4000, 1500>;
static_assert(sizeof(Estimate) == 12);

int main() {
  Estimate up, down;
  assert(up.update(0, 0, 80, 200) == 200);
  assert(down.update(0, 0, 90, 200) == 200);
  // 80 to 90 RPM in 1 s at J = 6 gives 55.93 W before the 3/8 filter.
  assert(up.update(1000, 1000, 90, 200) == 221);
  assert(down.update(1000, 1000, 80, 200) == 179);
  assert(up.brakeTarget(355, 30) == 325);
  assert(up.brakeTarget(80, 30) == 70);
  assert(down.brakeTarget(355, 30) == 355);  // never add brake during a slowdown
  for (unsigned now = 1001; now < 2000; ++now) {
    assert(up.update(now, 1000, 90, 200) == 221);
    assert(up.update(now, 1000, 90, 280) == 251); // live resistance still changes the estimate
  }
  assert(up.update(2000, 2000, 90, 200) == 213);
  for (unsigned t = 3000; t <= 30000; t += 1000) up.update(t, t, 90, 200);
  assert(up.update(31000, 31000, 90, 200) == 200);
  assert(up.brakeTarget(355, 30) == 355);
  for (unsigned i = 32; i < 1032; ++i) {
    int w = up.update(i*1000, i*1000, i%2 ? 91 : 89, 200);
    assert(w >= 197 && w <= 203);
  }
  Estimate jitter;
  assert(jitter.update(0, 0, 80, 200) == 200);
  assert(jitter.update(1200, 1200, 90, 200) == 217); // use the real period
  assert(jitter.update(2200, 2200, 190, 200) <= 249); // capped even on a bad jump

  Estimate meter;
  meter.observeCadence(0, 0, 80);
  meter.observeCadence(1000, 1000, 82);
  // +2 RPM/s projects to 86 RPM at 2s, with 4 W of inertia at this cadence.
  assert(meter.brakeTarget(200, 30) == 187);
  meter.observeCadence(1400, 1000, 82);
  assert(meter.brakeTarget(200, 30) == 187);
  meter.observeCadence(2501, 1000, 82);
  assert(!meter.active() && meter.brakeTarget(200, 30) == 200);
  meter.observeCadence(3000, 3000, 100);
  meter.observeCadence(4000, 4000, 101);
  assert(meter.brakeTarget(200, 30) == 200); // lone rounding tick

  Estimate live;
  assert(live.update(0, 0, 80, 200, 350) == 200);
  assert(live.update(350, 0, 80, 280, 350) == 230);
  assert(live.update(700, 0, 80, 280, 350) == 244);
  assert(live.brakeTarget(200, 30) == 200);

  Estimate stopped;
  assert(stopped.update(0, 0, 90, 200) == 200);
  assert(stopped.update(1000, 1000, 0, 200) == 0);
  assert(stopped.update(2000, 2000, 95, 300) == 300);
  assert(stopped.update(3501, 2000, 95, 300) == Estimate::Unavailable);
  assert(stopped.update(3800, 3800, 70, 100) == 100);
  assert(stopped.update(5900, 5900, 110, 360) == 360); // missed report
  assert(stopped.update(6000, 6000, 100, 0) == Estimate::Unavailable);
  assert(stopped.update(6100, 6100, 100, -1) == Estimate::Unavailable);
  assert(stopped.update(6200, 6200, 255, 300) == Estimate::Unavailable);
  assert(stopped.update(6300, 6300, 90, 4001) == Estimate::Unavailable);
  assert(stopped.update(6400, 6400, 90, 300) == 300);
  stopped.reset();
  assert(stopped.update(7400, 7400, 60, 125) == 125);
  Estimate wrapping;
  assert(wrapping.update(UINT32_MAX-999, UINT32_MAX-999, 80, 200) == 200);
  assert(wrapping.update(0, 0, 90, 200) == 221);
  assert(wrapping.brakeTarget(355, 30) == 325);
  assert(wrapping.update(1501, 0, 90, 200) == Estimate::Unavailable);
  assert(wrapping.update(2000, 2000, 40, 4000) == 4000);
  assert(wrapping.update(3000, 3000, 200, 4000) == 4000);
  wrapping.reset();
  assert(wrapping.update(4000, 4000, 200, 1) == 1);
  assert(wrapping.update(5000, 5000, 40, 1) == 0);
}
"""
        exe = self.folder/"test_estimator.exe"
        subprocess.run(["g++", "-std=c++17", "-Os", "-Wall", "-Wextra", "-Werror", "-Iinclude",
                        "-x", "c++", "-", "-o", str(exe)], input=source, text=True, cwd=ROOT, check=True)
        subprocess.run([str(exe)], check=True)

    def test_alignment_never_uses_a_future_or_expired_reading(self):
        data = self.data[:5].copy()
        data[:, 1] = 180
        device = np.array([[100, 12000, 80, 40, 180], [2001, 14000, 90, 48, 280]])
        pred = np.array([[180]*4, [280]*4])
        _, trace = pedals.compare(data, device, pred, self.age)
        np.testing.assert_array_equal(trace[:, 2], [0, 1, 0, 1, 0])
        np.testing.assert_allclose(trace[:, 7], [np.nan, 180, np.nan, 280, np.nan])

    def test_inputs_exclude_measured_watts_and_future_motion(self):
        # Shorten the trace and replace logged device watts. The output prefix
        # is identical. Replacing the 0-100 level only affects its own comparison.
        data = self.device[:100].copy()
        data[:, 4] = 999
        data[:, 3] = 45
        pred, _ = pedals.predict(self.exe, pedals.TABLE, data)
        np.testing.assert_array_equal(pred[:, :3], self.pred[:100, :3])
        self.assertGreater(np.abs(pred[:, 3]-self.pred[:100, 3]).max(), 30)

    def test_unchanged_estimator_on_independent_device_samples(self):
        path = table_recording(True)
        data, _ = load_table_reference(path, holdout=True)
        device = pedals.load_device(path.with_suffix(".device.csv"))
        pred, age = pedals.predict(self.exe, pedals.TABLE, device)
        report, trace = pedals.compare(data, device, pred, age, holdout=True)
        self.assertIsNone(report["training_end_s"])
        self.assertEqual(report["snapshots"], 2533)
        self.assertEqual(report["missing_device_with_pedals"], 5)
        self.assertTrue(np.isnan(trace[156:165, 4:]).all())
        scores = report["scores"]
        whole = scores["whole_ride"]
        self.assertEqual(whole["predicted"]["samples"], 2243)
        self.assertLess(whole["predicted"]["mae_w"], whole["reported"]["mae_w"])
        self.assertLess(whole["predicted"]["p95_absolute_error_w"], whole["reported"]["p95_absolute_error_w"])
        for target in (315, 325):
            rising = scores[f"all_{target}w_first_5s"]
            self.assertGreater(rising["predicted"]["samples"], 40)
            self.assertLess(rising["predicted"]["mae_w"], .85*rising["reported"]["mae_w"])
            self.assertLess(rising["predicted"]["mae_w"], rising["brake_lag_only"]["mae_w"])
        self.assertEqual(scores["all_330w_after_5s"]["predicted"]["samples"], 258)

    def test_learned_table_transfers_to_earlier_rides(self):
        # Fixed position/cadence replays. The new table is an outcome of the
        # meter ride, so only the two earlier rides check transfer.
        learned = pedals.TABLE.with_name("peloton_20261228.ptab")
        for path, expected in ((table_recording(), 3600), (table_recording(True), 2243), (METER_RECORDING, 2399)):
            data, _ = load_table_reference(path, holdout=path == table_recording(True), meter=path == METER_RECORDING)
            device = pedals.load_device(path.with_suffix(".device.csv"))
            before, after = [pedals.compare(data, device, *pedals.predict(self.exe, table, device), holdout=True)
                             for table in (pedals.TABLE, learned)]
            np.testing.assert_array_equal(before[1][:, 2], after[1][:, 2])  # Exactly the same graded samples.
            old, new = [item[0]["scores"] for item in (before, after)]
            self.assertEqual(new["whole_ride"]["predicted"]["samples"], expected)
            self.assertLess(new["whole_ride"]["predicted"]["mae_w"], old["whole_ride"]["predicted"]["mae_w"])
            if path == table_recording(True):
                self.assertLess(new["all_330w_after_5s"]["predicted"]["mae_w"], 8)
            if path == METER_RECORDING:
                # Measured power is a comparator only. It must not drive the estimator.
                device[:, 4] = 999
                changed = pedals.predict(self.exe, learned, device)[0]
                rows = after[1]
                valid = rows[:, 2] == 1
                index = np.searchsorted(device[:, 0], rows[valid, 0]*1000, side="right")-1
                np.testing.assert_array_equal(changed[index, 2], rows[valid, 7])

    def test_device_only_replay_against_assioma(self):
        report, _ = pedals.compare(self.data, self.device, self.pred, self.age)
        self.assertEqual(report["snapshots"], 3732)
        self.assertEqual(report["missing_pedals"], 164)
        self.assertEqual(report["missing_device_with_pedals"], 1)
        scores = report["scores"]
        self.assertEqual(scores["whole_ride"]["predicted"]["samples"], 3600)
        check = scores["last_35_percent"]
        self.assertEqual(check["predicted"]["samples"], 1243)
        self.assertLess(check["predicted"]["mae_w"], .95*check["reported"]["mae_w"])
        self.assertLess(check["predicted"]["mae_w"], check["brake_lag_only"]["mae_w"])
        self.assertLess(check["predicted"]["mae_w"], check["predicted_from_level"]["mae_w"])
        self.assertLess(check["predicted"]["p95_absolute_error_w"], check["reported"]["p95_absolute_error_w"])
        transition = scores["last_35_percent_first_5s"]
        self.assertEqual(transition["predicted"]["samples"], 134)
        self.assertLess(transition["predicted"]["mae_w"], .85*transition["reported"]["mae_w"])
        steady = scores["last_35_percent_after_5s"]
        self.assertLess(steady["predicted"]["mae_w"], steady["reported"]["mae_w"])
