"""Read selected measurements from device logs, FIT and Watt-Studio."""

import csv
import re
from pathlib import Path

import numpy as np


def table_recording(holdout=False):
    day = "20261227" if holdout else "20261223"
    return Path(__file__).resolve().parents[2]/"test/data"/f"table_power_{day}.csv"


METER_RECORDING = Path(__file__).resolve().parents[2]/"test/data/meter_power_20261228.csv"


def read_log(path, *, temperature=False):
    status, events = [], []
    for line in Path(path).read_text(encoding="utf-8-sig").splitlines():
        # The logger left-pads uptime with spaces in the first 100 seconds.
        stamp = re.search(r"\[\s*(\d+)\]\[[A-Z]\]", line)
        if not stamp:
            continue
        t = int(stamp[1]) / 1000
        sample = re.search(r"W=(-?\d+) C=(\d+) H=\d+ G=-?\d+ R=(-?\d+) P=(-?\d+)->(-?\d+)", line)
        if sample:
            w, c, r, p, target = map(int, sample.groups())
            row = (t, w, c, p, target, r)
            if temperature:
                ft = re.search(r"\bFT=(-?\d+(?:\.\d+)?)", line)
                row += (float(ft[1]) if ft else np.nan,)
            status.append(row)
        target = re.search(r"ERG Mode Target: (\d+)", line)
        if target:
            events.append((t, int(target[1])))
        elif "Sim Mode Incline" in line:
            events.append((t, 0))
    if len(status) < 30 or not events:
        raise ValueError("Need at least 30 status samples and FTMS target events")
    samples = np.asarray(status, dtype=float)
    if np.any(np.diff(samples[:, 0]) <= 0):
        raise ValueError("Device log timestamps must increase (split logs at reboots)")
    return samples, np.asarray(events, dtype=float)


def read_fit(path):
    import fitdecode

    rows = []
    with fitdecode.FitReader(path) as reader:
        for frame in reader:
            if not isinstance(frame, fitdecode.FitDataMessage) or frame.name != "record":
                continue
            fields = {field.name: field.value for field in frame.fields}
            if any(fields.get(key) is None for key in ("timestamp", "power", "cadence")):
                continue
            rows.append((fields["timestamp"].timestamp(), fields["power"], fields["cadence"], fields.get("target_power") or 0))
    data = np.asarray(rows, dtype=float)
    if len(data) < 30:
        raise ValueError("FIT has fewer than 30 complete power/cadence records")
    data[:, 0] -= data[0, 0]  # Do not retain GPS, HR, identity, or wall-clock timestamps.
    if np.any(np.diff(data[:, 0]) <= 0):
        raise ValueError("FIT record timestamps must increase")
    return data


def _log_coverage(stamps, samples):
    """Keep exact millisecond observations at both edges of a long gap."""
    right = np.clip(np.searchsorted(stamps, samples), 1, len(stamps)-1)
    lo, hi = stamps[right-1], stamps[right]
    return (hi-lo <= 3+1e-9) | (np.abs(lo-samples) < 1e-9) | (np.abs(hi-samples) < 1e-9)


def align(log, fit, *, interpolate=False):
    """Find constant clock offset from shared watts/cadence; refine to 50 ms."""
    base = log[0, 0]
    lt = log[:, 0] - base
    def observation(ft):
        if interpolate:
            return np.column_stack([np.interp(ft, lt, log[:, i]) for i in (1, 2)])
        idx = np.clip(np.searchsorted(lt, ft, side="right")-1, 0, len(log)-1)
        return log[idx, 1:3]

    # At least 80% overlap; reject unrelated activity files below.
    def overlap(ft):
        valid = (ft >= lt[0]) & (ft <= lt[-1])
        if interpolate:
            # A missing log interval should not pull the best match onto
            # another repetition of the workout. Check coverage after fitting.
            valid &= _log_coverage(lt, ft)
        return valid

    def score(offset):
        ft = fit[:, 0] + offset
        valid = overlap(ft)
        if valid.sum() < 0.8 * min(len(log), len(fit)):
            return float("inf")
        error = fit[valid, 1:3] - observation(ft[valid])
        return float(np.mean(np.minimum(error[:, 0]**2, 10000)) + 16*np.mean(np.minimum(error[:, 1]**2, 400)))
    extent = max(60, int(abs(fit[-1, 0] - lt[-1])) + 120)
    coarse = min(range(-extent, extent+1), key=score)
    offset = min(np.arange(coarse-2, coarse+2.001, .05), key=score)
    if not np.isfinite(score(offset)):
        raise ValueError("Insufficient overlap for log alignment")
    ft = fit[:, 0] + offset
    valid = overlap(ft)
    corr = float(np.corrcoef(fit[valid, 1], observation(ft[valid])[:, 0])[0, 1])
    if not np.isfinite(corr) or corr < .85:
        raise ValueError(f"Log alignment unreliable: power correlation {corr:.3f}")
    return base + float(offset), {"fit_start_device_seconds": base+float(offset), "power_correlation": corr,
                                  "overlap_records": int(valid.sum()), "alignment_score": score(offset)}


FIELDS = ["time_s", "power_w", "cadence_rpm", "position_steps", "command_steps", "target_w", "fit_power_w", "fit_cadence_rpm", "fit_target_w"]
TABLE_FIELDS = ["time_s", "pedal_w", "pedal_rpm", "position_steps", "command_steps", "table_w", "table_rpm", "flywheel_f"]
METER_FIELDS = TABLE_FIELDS[:5] + ["smarttest_w", "smarttest_rpm", "flywheel_f"]


def read_watt_studio(path, *, holdout=False, meter=False):
    """One row per second. Never substitute a different power source or zero for missing pedals."""
    with Path(path).open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.reader(stream)
        header = [" ".join(name.split()) for name in next(reader, [])]
        source = "Assioma [ANT+]"
        if meter:
            # Watt-Studio can name the same pedals by ANT+ device number.
            # Require a single pair. Never mix meters or use left/right power.
            sources = {m[1] for name in header if (m := re.fullmatch(
                r"((?:Power #\d+|Assioma) \[ANT\+\]) · (?:Power \(W\)|Cadence \(rpm\))", name))}
            if len(sources) != 1:
                raise ValueError("Expected a unique ANT+ pedal source")
            source = sources.pop()
        channels = ("Seconds", f"{source} · Power (W)", f"{source} · Cadence (rpm)",
                    "SmartTest [DirCon] · Power (W)", "SmartTest [DirCon] · FTMS Cadence (rpm)")
        if any(header.count(name) != 1 for name in channels):
            raise ValueError("Expected unique Assioma and SmartTest power/cadence channels")
        indices = [header.index(name) for name in channels]
        samples = []
        for row in reader:
            if len(row) != len(header):
                raise ValueError(f"Incomplete Watt-Studio row {reader.line_num}")
            samples.append([float(row[i]) if row[i].strip() else np.nan for i in indices])
    data = np.asarray(samples)
    if (len(data) < 2 or data[0, 0] != 0 or not np.all(np.diff(data[:, 0]) == 1) or
            (not (holdout or meter) and not np.all(np.isfinite(data[:, 3:]))) or np.isinf(data).any()):
        raise ValueError("Need continuous one-second timestamps and SmartTest channels")
    return data


def align_table_log(status, shared):
    # Align the same instrument across files. Never time-shift the two power
    # streams relative to each other to improve their agreement.
    complete = np.isfinite(shared).all(axis=1)
    if complete.sum() < .8*len(shared):
        raise ValueError("Insufficient SmartTest power and cadence for clock alignment")
    return align(status, shared[complete], interpolate=True)


def import_table_reference(log_path, csv_path, output, *, holdout=False, meter=False):
    status, events = read_log(log_path, temperature=True)
    ride = read_watt_studio(csv_path, holdout=holdout, meter=meter)
    offset, info = align_table_log(status, ride[:, [0, 3, 4]])
    info["csv_start_device_seconds"] = info.pop("fit_start_device_seconds")
    time = np.round(ride[:, 0]+offset, 3)  # The log clock is in integer milliseconds.
    if time[0] < status[0, 0] or time[-1] > status[-1, 0] or np.any(np.diff(events[:, 0]) < 0):
        raise ValueError("Need full log coverage and ordered FTMS events")
    # Include both interpolation anchors at the edges of the recording.
    first = np.searchsorted(status[:, 0], time[0], side="right")-1
    last = np.searchsorted(status[:, 0], time[-1])
    max_gap = round(float(np.diff(status[first:last+1, 0]).max()), 3)
    if max_gap > 3 and not holdout:
        raise ValueError("Log gap too long for motor position interpolation")
    position, command, heat = [np.interp(time, status[:, 0], status[:, col]) for col in (3, 4, 6)]
    # Do not label motion between widely separated snapshots as observed.
    missing = ~_log_coverage(status[:, 0], time)
    position[missing] = command[missing] = heat[missing] = np.nan
    data = np.column_stack((ride[:, :3], position, command, ride[:, 3:], heat))
    # Preserve missing pedal rows and relative time. Discard HR, addresses,
    # absolute timestamps, free text and unrelated sensors.
    fields = METER_FIELDS if meter else TABLE_FIELDS
    np.savetxt(output, data, fmt="%.9g", delimiter=",", header=",".join(fields), comments="")
    # Several FTMS targets can fall between adjacent one-second measurements.
    events[:, 0] -= offset
    np.savetxt(Path(output).with_suffix(".targets.csv"), events, fmt=["%.3f", "%d"], delimiter=",",
               header="time_s,target_w", comments="")
    info.update(log_samples=len(status), target_writes=int(np.sum(events[:, 1] > 0)), max_log_gap_s=max_gap)
    return info


def load_table_reference(path, *, holdout=False, meter=False):
    """Return one-second measurements with target and age, plus the full command timeline."""
    fields = METER_FIELDS if meter else TABLE_FIELDS
    with Path(path).open(encoding="utf-8-sig") as stream:
        if stream.readline().rstrip() != ",".join(fields):
            raise ValueError("Unexpected table ride columns")
        data = np.genfromtxt(stream, delimiter=",", loose=False)
    required = slice(3, 5) if meter else slice(3, 7)
    if (data.ndim != 2 or len(data) < 2 or data.shape[1] != len(fields) or data[0, 0] != 0 or
            not np.all(np.diff(data[:, 0]) == 1) or (not holdout and not np.all(np.isfinite(data[:, required]))) or
            np.isinf(data).any() or not np.isfinite(data[:, 1]).any() or (data[:, [2, 6]] < 0).any()):
        raise ValueError("Invalid table ride reference")
    if holdout or meter:
        motor = data[np.isfinite(data[:, 3]), 0]
        if (not len(motor) or motor[0] != 0 or motor[-1] != data[-1, 0] or np.diff(motor).max() > 11 or
                not np.isfinite(data[:, [1, 5]]).all(axis=1).any()):
            raise ValueError("Need paired power and motor coverage with at most ten missing seconds")
    # Fill only short, bracketed gaps in the crank input. The independent
    # pedal watt column remains untouched for all fitting and scoring.
    good = np.isfinite(data[:, 2])
    max_missing = 3 if holdout else 2
    if not good[0] or not good[-1] or np.diff(data[good, 0]).max() > max_missing+1:
        raise ValueError(f"Missing crank cadence at boundary or for more than {max_missing} seconds")
    data[~good, 2] = np.interp(data[~good, 0], data[good, 0], data[good, 2])
    with Path(path).with_suffix(".targets.csv").open(encoding="utf-8-sig") as stream:
        if stream.readline().rstrip() != "time_s,target_w":
            raise ValueError("Unexpected FTMS target columns")
        events = np.loadtxt(stream, delimiter=",", ndmin=2)
    if (events.shape[1] != 2 or not np.isfinite(events).all() or np.any(np.diff(events[:, 0]) <= 0)
            or np.any((events[:, 1] < 0) | (events[:, 1] > 32767) | (events[:, 1] % 1 != 0))):
        raise ValueError("Expected ordered, finite FTMS targets")
    idx = np.searchsorted(events[:, 0], data[:, 0], side="right")-1
    target = np.where(idx >= 0, events[idx, 1], 0)
    age = np.where(target > 0, data[:, 0]-events[idx, 0], 0)
    return np.column_stack((data[:, :5], target, data[:, 5:], age)), events


def import_reference(log_path, fit_path, output):
    log, events = read_log(log_path)
    fit = read_fit(fit_path)
    offset, alignment = align(log, fit)
    target_idx = np.searchsorted(events[:, 0], log[:, 0], side="right")-1
    targets = np.where(target_idx >= 0, events[np.maximum(target_idx, 0), 1], 0)
    fit_t = fit[:, 0] + offset
    fi = np.clip(np.searchsorted(fit_t, log[:, 0], side="right")-1, 0, len(fit)-1)
    fitted = fit[fi, 1:4].copy()
    fitted[(log[:, 0] < fit_t[0]) | (log[:, 0] > fit_t[-1])] = np.nan
    data = np.column_stack((log[:, 0]-log[0, 0], log[:, 1:5], targets, fitted))
    Path(output).parent.mkdir(parents=True, exist_ok=True)
    with Path(output).open("w", newline="", encoding="utf-8") as f:
        writer = csv.writer(f)
        writer.writerow(FIELDS)
        writer.writerows([[round(float(v), 3) for v in row] for row in data])
    alignment.update(log_samples=len(log), fit_samples=len(fit), duration_s=float(data[-1, 0]),
                     max_log_gap_s=float(np.diff(log[:, 0]).max()),
                     fit_median_interval_s=float(np.median(np.diff(fit[:, 0]))),
                     log_median_interval_s=float(np.median(np.diff(log[:, 0]))))
    return data, alignment, events - np.array([log[0, 0], 0])


def load_reference(path):
    data = np.genfromtxt(path, delimiter=",", skip_header=1)
    if data.ndim != 2 or data.shape[1] != len(FIELDS) or np.any(np.diff(data[:, 0]) <= 0):
        raise ValueError("Invalid reference CSV")
    return data


def first_erg_section(data):
    """Reconstruct the first continuous ERG window at status-log resolution."""
    from .workout import Workout, Segment
    active = np.flatnonzero(data[:, 5] > 0)
    if not len(active): raise ValueError("Reference contains no ERG target")
    first = int(active[0])
    last = next((i for i in range(first, len(data)) if data[i, 5] == 0), len(data)-1)
    section = data[first:last].copy()
    start = section[0, 0]; section[:, 0] -= start
    duration = float(data[last, 0]-start)
    changes = np.r_[0, np.flatnonzero(np.diff(section[:, 5]) != 0)+1, len(section)]
    segments = [Segment(float((section[b, 0] if b < len(section) else duration)-section[a, 0]), section[a, 5], section[a, 5])
                for a, b in zip(changes, changes[1:])]
    return section, Workout(segments)
