"""Independent pedal calibration and CSC-only replay of a table-powered ride."""

import json

import numpy as np

from .bikes import load_ptab, travel_max
from .bridge import build
from .calibrate import fit_pedals, metrics, predict_reference, stable_motion
from .model import BikeConfig
from .reference import import_table_reference, load_table_reference, table_recording
from .runner import run
from .sampling import SensorSchedule
from .workout import Segment, Workout


def by_target(data, pedals, table):
    """Keep the same available seconds for comparisons of recorded and replayed power."""
    target = data[:, 5]
    eligible = (target > 0) & (data[:, 9] >= 5) & np.isfinite(data[:, 1]) & np.isfinite(data[:, 6])
    stable = stable_motion(data)
    interval = np.cumsum(np.r_[True, np.diff(target) != 0])
    scores = {}
    for watts in np.unique(target[eligible]):
        use = eligible & (target == watts)
        if use.sum() < 100:
            continue
        still = use & stable
        groups = np.unique(interval[use])
        bias = [np.mean((table-pedals)[use & (interval == i)]) for i in groups]
        scores[str(int(watts))] = dict(metrics(pedals[use], table[use]),
                                       mean_pedals_w=float(pedals[use].mean()), mean_table_w=float(table[use].mean()),
                                       efforts=len(groups), efforts_reading_low=int(np.sum(np.asarray(bias) < 0)),
                                       stable_motion=metrics(pedals[still], table[still]))
    return scores


def ride_metrics(data):
    """Compare simultaneous readings. Target tracking and meter agreement differ."""
    pedal, target, smart, age = data[:, 1], data[:, 5], data[:, 6], data[:, 9]
    paired = np.isfinite(pedal) & np.isfinite(smart)
    erg = target > 0
    settled = erg & (age >= 5) & paired
    starts = np.flatnonzero(np.r_[True, np.diff(target) != 0])
    change = np.repeat(np.diff(target[starts], prepend=0), np.diff(np.r_[starts, len(target)]))
    large_steps = erg & (age < 5) & (target-change > 0) & (np.abs(change) == 220)
    peak = int(np.nanargmax(np.abs(smart-pedal)))
    highest = int(np.nanargmax(pedal))

    def compare(mask):
        return metrics(pedal[mask], smart[mask])

    return {
        "recorded_seconds": len(data), "missing_pedal_seconds": int(np.isnan(pedal).sum()),
        "missing_table_seconds": int(np.isnan(smart).sum()), "missing_motor_seconds": int(np.isnan(data[:, 3]).sum()),
        "paired_mean_w": {"pedals": float(pedal[paired].mean()), "table": float(smart[paired].mean())},
        "table_minus_pedals": compare(paired),
        "largest_gap": {"time_s": int(data[peak, 0]), "table_w": float(smart[peak]), "pedal_w": float(pedal[peak]),
                        "target_w": float(target[peak]), "target_age_s": float(age[peak])},
        "highest_observed_pedals": {"time_s": int(data[highest, 0]), "pedal_w": float(pedal[highest]),
                                    "table_w": float(smart[highest]) if paired[highest] else None,
                                    "target_w": float(target[highest]), "target_age_s": float(age[highest]),
                                    "cadence_rpm": float(data[highest, 2])},
        "erg_first_5s": compare(erg & (age < 5)),
        "erg_first_5s_of_220w_steps": compare(large_steps),
        "erg_after_5s": compare(settled),
        "erg_after_5s_by_target": by_target(data, pedal, smart),
        "table_minus_target_after_5s": metrics(target[settled], smart[settled]),
        "pedals_minus_target_after_5s": metrics(target[settled], pedal[settled]),
    }


def recorded_workout(events, duration):
    """Preserve the log's FTMS timing, including targets shorter than one second."""
    active = np.flatnonzero((events[:, 1] > 0) & (events[:, 0] >= 0) & (events[:, 0] < duration))
    if not len(active):
        raise ValueError("No recorded ERG section")
    first = active[0]
    start = float(events[first, 0])
    end = next((t for t, w in events[first:] if w == 0 or t >= duration), duration)
    stop = min(float(end), duration)
    targets = events[(events[:, 0] >= start) & (events[:, 0] < stop)]
    segments = [Segment(start, 0, 0)] if start else []
    for (time, watts), until in zip(targets, np.r_[targets[1:, 0], stop]):
        segments.append(Segment(float(until-time), int(watts), int(watts)))
    return Workout(segments), start


def rise_peaks(trace, events, *, min_rise=1, exclude=None):
    """Grade the initial peak, the following dip and the entire effort at the pedals."""
    groups = {}
    for i in range(1, len(events)):
        start, target = events[i]
        end = events[i+1, 0] if i+1 < len(events) else np.inf
        if events[i-1, 1] <= 0 or target-events[i-1, 1] < min_rise or end < start+5:
            continue
        if exclude is not None and exclude[0] <= start < exclude[1]:
            continue
        left, right, stop = np.searchsorted(trace[:, 0], [start, start+5, start+10])
        window = trace[left:right]
        if len(window) != 5 or not np.all(window[:, 1] == target):
            continue
        peaks, recovery, means = groups.setdefault(str(int(target)), ([], [], []))
        peaks.append(window[np.argmax(window[:, 2])])
        if end >= start+10 and stop-right == 5 and np.all(trace[right:stop, 1] == target):
            recovery.extend(trace[right:stop, 2])
        # Weight each complete effort once, including the approach to target.
        # A truncated last interval has no known endpoint.
        if np.isfinite(end):
            effort = trace[left:np.searchsorted(trace[:, 0], end)]
            # A 1 Hz packet can have a fractional offset from the recorder clock.
            if len(effort) == np.ceil(end-window[0, 0]) and np.all(effort[:, 1] == target):
                means.append(effort[:, 2].mean())
    scores = {}
    for target, (peaks, recovery, means) in groups.items():
        worst = max(peaks, key=lambda row: row[2])
        scores[target] = {"efforts": len(peaks), "mean_peak_w": float(np.mean([row[2] for row in peaks])),
                          "peaks_below_target": sum(int(row[2] < int(target)) for row in peaks),
                          "worst_peak_w": float(worst[2]), "time_s": float(worst[0]), "firmware_at_peak_w": float(worst[13]),
                          "cadence_at_peak_rpm": float(worst[3]), "firmware_cadence_at_peak_rpm": float(worst[14])}
        if recovery:
            scores[target]["following_5s"] = {"samples": len(recovery), "mean_w": float(np.mean(recovery)),
                                               "min_w": float(min(recovery)), "mae_w": float(np.mean(np.abs(np.asarray(recovery)-int(target))))}
        if means:
            scores[target]["full_efforts"] = {"efforts": len(means), "mean_w": float(np.mean(means)), "lowest_mean_w": float(min(means))}
    return scores


def replay(data, events, profile, table, exe, output, *, sensitivity=3, cadence_period=.25, cadence_phase=0):
    """Drive firmware with logged targets and synthetic crank events, including the pedaling lead-in."""
    workout, start = recorded_workout(events, len(data))
    config = BikeConfig(**profile["bike"])
    config.noise_w = 0  # Compare predicted response, without drawing an extra meter noise trace.
    trace, metadata = run(workout, config, exe, output, packet_ingress=True, power_table=table,
                          cadence_trace=data[:, [0, 2]], cadence_schedule=SensorSchedule(cadence_period, phase_s=cadence_phase),
                          control_start_s=start, initial_position=round(data[0, 3]), sensitivity=sensitivity, shift_step=1200)
    section = data[(data[:, 0] >= start) & (data[:, 0] < workout.duration)]
    trace = trace[trace[:, 0] >= start]
    if not np.array_equal(section[:, [0, 5]], trace[:, :2]) or not len(section):
        raise ValueError("Replay times and targets must match the recorded one-second reports")

    def mean_absolute_error(simulated, recorded):
        errors = np.abs(simulated-recorded)
        valid = errors[np.isfinite(errors)]
        return float(valid.mean()) if len(valid) else None

    changing = section[:, 9] < 5
    scores = {"duration_s": round(workout.duration-start, 3), "start_s": start,
              "segments": len(workout.segments)-int(start > 0),
              "firmware_minus_smarttest": metrics(section[:, 6], trace[:, 13]),
              "firmware_minus_smarttest_first_5s": metrics(section[changing, 6], trace[changing, 13]),
              "firmware_minus_modeled_pedals": metrics(trace[:, 2], trace[:, 13]),
              "firmware_minus_modeled_pedals_first_5s": metrics(trace[changing, 2], trace[changing, 13]),
              "modeled_pedal_peaks_first_5s_by_target": rise_peaks(trace, events),
              "modeled_pedals_minus_assioma": metrics(section[:, 1], trace[:, 2]),
              "firmware_minus_target": metrics(trace[:, 1], trace[:, 13]),
              "modeled_pedals_minus_target": metrics(trace[:, 1], trace[:, 2]),
              "erg_after_5s_by_target": by_target(section, trace[:, 2], trace[:, 13]),
              "position_mae_steps": mean_absolute_error(trace[:, 4], section[:, 3]),
              "estimated_flywheel_mae_f": mean_absolute_error(trace[:, 15], section[:, 8])}
    return scores, metadata


def reference_predictions(data, profile):
    """Keep heat continuous through brief log outages without grading invented motor motion."""
    motor = np.isfinite(data[:, 3])
    if not motor.all():
        data = data.copy()
        data[~motor, 3] = np.interp(data[~motor, 0], data[motor, 0], data[motor, 3])
    # Exclude the outage and five seconds for the brake delay and lag to clear.
    exclude = np.convolve(~motor, np.ones(6), mode="full")[:len(data)] > 0
    pred, baseline = [predict_reference(data, BikeConfig(**profile[key]), measured_start=False)
                      for key in ("bike", "lag_only_bike")]
    pred[exclude] = baseline[exclude] = np.nan
    return pred, baseline


def validate_ride(args):
    reference = args.reference or table_recording(args.holdout)
    alignment = None
    if args.log:
        reference = args.output/"reference.csv"
        alignment = import_table_reference(args.log, args.csv, reference, holdout=args.holdout)
    data, events = load_table_reference(reference, holdout=args.holdout)
    if not args.holdout and (args.refit or args.log):
        maximum, _ = travel_max(load_ptab(args.table))
        profile = fit_pedals(data, maximum)
        if alignment:
            profile["alignment"] = alignment
        (args.output/"profile.json").write_text(json.dumps(profile, indent=2, allow_nan=False)+"\n", encoding="utf-8")
    else:
        profile = json.loads(args.profile.read_text(encoding="utf-8"))

    split = None if args.holdout else profile["identification"]["training_end_s"]
    holdout = (data[:, 0] >= (split or 0)) & (data[:, 2] >= 40)
    pred, baseline = reference_predictions(data, profile)
    scores, metadata = replay(data, events, profile, args.table, build(args.output/"native", packet_ingress=True, timed_stepper=True),
                              args.output, sensitivity=args.sensitivity, cadence_period=args.cadence_period, cadence_phase=args.cadence_phase)
    report = {"recording": ride_metrics(data), "alignment": alignment if args.holdout else profile.get("alignment"),
              "independent_ride": args.holdout,
              "training_end_s": split,
              "plant_holdout": metrics(data[holdout, 1], pred[holdout]),
              "lag_only_holdout": metrics(data[holdout, 1], baseline[holdout]),
              "controller_replay": scores, "simulation": metadata}
    (args.output/"validation.json").write_text(json.dumps(report, indent=2, allow_nan=False)+"\n", encoding="utf-8")
    if not args.no_plot:
        from .report import plot_table_ride
        plot_table_ride(args.output, data, pred, baseline, split)
    return report
