"""Evaluate the 1 Hz pedal estimator against the December Assioma recordings."""

import argparse
import json
from pathlib import Path
import subprocess

import numpy as np

from .bikes import firmware_snapshot, load_ptab, travel_max
from .bridge import ROOT
from .calibrate import metrics
from .reference import METER_RECORDING, align_table_log, load_table_reference, read_log, table_recording


HERE = Path(__file__).resolve().parent
REFERENCE = table_recording()
TABLE = HERE/"profiles/tables/peloton_20261223.ptab"
FIELDS = "relative_ms,position_steps,cadence_rpm,resistance_level,reported_w"


def device_samples(log, data):
    """Keep the original device snapshots. No interpolation of model inputs."""
    status, _ = read_log(log)
    offset, _ = align_table_log(status, data[:, [0, 6, 7]])
    stamp = np.rint((status[:, 0]-offset)*1000)
    keep = (stamp >= -1000) & (stamp <= data[-1, 0]*1000)
    return np.column_stack((stamp, status[:, [3, 2, 5, 1]]))[keep].astype(np.int64)


def load_device(path):
    with Path(path).open(encoding="utf-8-sig") as stream:
        if stream.readline().strip() != FIELDS:
            raise ValueError("Unexpected device snapshot columns")
        values = np.loadtxt(stream, delimiter=",", ndmin=2)
    if (values.shape[1] != 5 or len(values) < 2 or not np.isfinite(values).all() or
            np.any(values != np.rint(values)) or np.any(np.diff(values[:, 0]) <= 0) or
            np.any((values[:, 3] < 0) | (values[:, 3] > 100))):
        raise ValueError("Invalid device snapshots")
    return values.astype(np.int64)


def build(output):
    output.mkdir(parents=True, exist_ok=True)
    exe = output.resolve()/"pedal_replay.exe"
    subprocess.run(["g++", "-O2", "-std=c++17", "-DPLATFORMIO_ENV_NATIVE", "-Iinclude",
                    "-Ilib/ArduinoCompat/include", "-Ilib/SS2K/include", str(HERE/"pedal_replay.cpp"),
                    "src/PowerTable_Helpers.cpp", "-o", str(exe)], cwd=ROOT, check=True)
    return exe


def predict(exe, table_path, device):
    """Only the table, elapsed time, resistance and cadence cross into C++."""
    shape = subprocess.check_output([str(exe), "--grid"], text=True)
    *grid, weight, max_age = map(int, shape.split())
    keys = ("rows", "columns", "cadence_min", "cadence_increment", "watt_increment", "position_divisor")
    maximum, _ = travel_max(load_ptab(table_path))
    table = firmware_snapshot(table_path, dict(zip(keys, grid)), maximum, weight)
    cells = " ".join(str(position) for position, _ in table["cells"])
    elapsed = device[:, 0]-device[0, 0]

    def run(positions):
        rows = (f"{ms} {x} {rpm}" for ms, x, rpm in zip(elapsed, positions, device[:, 2]))
        result = subprocess.run([str(exe)], input=cells+"\n"+"\n".join(rows)+"\n",
                                text=True, capture_output=True, check=True)
        return np.fromstring(result.stdout, dtype=np.int64, sep=" ").reshape(len(device), 3)

    # This ride's FTMS level is truncated position percent. The bin midpoint
    # cannot recover lost precision. It is not a map for arbitrary bike levels.
    midpoint = np.minimum(maximum, np.rint((device[:, 3]+.5)*maximum/100)).astype(int)
    return np.column_stack((run(device[:, 1]), run(midpoint)[:, 2])), max_age


def compare(data, device, predictions, max_age, *, holdout=False):
    """Score the last available device outputs on the unchanged recording clock."""
    tick = np.rint(data[:, 0]*1000).astype(np.int64)
    index = np.searchsorted(device[:, 0], tick, side="right")-1
    started = index >= 0
    index = index.clip(min=0)
    age = tick-device[index, 0]
    observed = np.column_stack((device[:, 4], predictions))[index]
    fresh = started & (age <= max_age)
    paired = fresh & np.isfinite(data[:, 1]) & (observed >= 0).all(axis=1)
    target, seconds = data[:, 5], data[:, 9]
    split = None if holdout else .65*data[-1, 0]
    windows = {"whole_ride": paired}
    if holdout:
        windows["erg_first_5s"] = paired & (target > 0) & (seconds < 5)
        windows["erg_after_5s"] = paired & (target > 0) & (seconds >= 5)
    else:
        held = paired & (data[:, 0] >= split)
        windows.update(last_35_percent=held, last_35_percent_first_5s=held & (target > 0) & (seconds < 5),
                       last_35_percent_after_5s=held & (target > 0) & (seconds >= 5))
    for watts in np.unique(target[target > 0]):
        use = paired & (target == watts)
        if use.sum() >= 100:
            windows[f"all_{int(watts)}w_first_5s"] = use & (seconds < 5)
            windows[f"all_{int(watts)}w_after_5s"] = use & (seconds >= 5)
    names = ("reported", "unsmoothed", "brake_lag_only", "predicted", "predicted_from_level")
    scores = {key: {name: metrics(data[use, 1], observed[use, i]) for i, name in enumerate(names)}
              for key, use in windows.items()}
    trace = np.column_stack((data[:, 0], age, paired.astype(int), data[:, 1], observed))
    trace[~started, 1] = np.nan
    trace[~fresh, 4:] = np.nan
    return dict(training_end_s=split, snapshots=len(device), max_age_ms=max_age,
                missing_pedals=int(np.isnan(data[:, 1]).sum()),
                missing_device_with_pedals=int((np.isfinite(data[:, 1]) & ~fresh).sum()), scores=scores), trace


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--holdout", action="store_true", help="score the independent December 27 recording in full")
    source.add_argument("--meter", action="store_true", help="score the December 28 pedal ride, where reported watts are measured")
    parser.add_argument("--table", type=Path, default=TABLE, help="evaluate a fixed table on the recorded positions")
    parser.add_argument("--reference", type=Path, help="override the recording and adjacent snapshot file")
    parser.add_argument("--log", type=Path, help="re-extract the device snapshots from the matching log")
    parser.add_argument("--output", type=Path, default=ROOT/"test/output/predicted_pedals")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    reference = args.reference or (METER_RECORDING if args.meter else table_recording(args.holdout))
    data, _ = load_table_reference(reference, holdout=args.holdout, meter=args.meter)
    device_path = reference.with_suffix(".device.csv")
    if args.log:
        device_path = args.output/"snapshots.csv"
        np.savetxt(device_path, device_samples(args.log, data), fmt="%d", delimiter=",", header=FIELDS, comments="")
    device = load_device(device_path)
    report, trace = compare(data, device, *predict(build(args.output), args.table, device), holdout=args.holdout or args.meter)
    report.update(table=args.table.name, reported_source="measured pedals" if args.meter else "pTab4Pwr")
    payload = json.dumps(report, indent=2, allow_nan=False)
    (args.output/"validation.json").write_text(payload+"\n", encoding="utf-8")
    fields = "time_s,snapshot_age_ms,scored,pedal_w,reported_w,unsmoothed_w,lag_only_w,predicted_w,from_level_w"
    np.savetxt(args.output/"trace.csv", trace, fmt="%.9g", delimiter=",", header=fields, comments="")
    print(payload)


if __name__ == "__main__":
    main()
