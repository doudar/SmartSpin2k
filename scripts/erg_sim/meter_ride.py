"""Validate the frozen bike and replay a pedal-controlled ride with a learning table."""

import json

import numpy as np

from .bikes import firmware_snapshot
from .bridge import build
from .calibrate import metrics
from .model import BikeConfig
from .pedals import FIELDS, TABLE, device_samples, load_device
from .reference import METER_RECORDING, import_table_reference, load_table_reference
from .runner import run
from .sampling import SensorSchedule
from .table_ride import recorded_workout, reference_predictions, rise_peaks


# December 28 only. Include the low-cadence lead-in, sprint and high-cadence
# recovery (315 W repetitions 6–8). These bounds never enter the controller.
CADENCE_TEST = (1028.390, 1208.331)
AFTER_TABLE = TABLE.with_name("peloton_20261228.ptab")


def grade_learning(before, after, output, maximum):
    """Compare the finished controller grid to the export, in logical motor steps."""
    grid = json.loads((output/"power_table.json").read_text(encoding="utf-8"))
    initial, final = [np.asarray(firmware_snapshot(path, grid, maximum, 1)["cells"])[:, 0] for path in (before, after)]
    modeled, readings = np.asarray(grid["cells"]).T
    existed, observed = initial != -32768, final != -32768
    supported = (modeled != -32768) & (readings >= 2)
    revised = existed & observed & (initial != final)
    added = ~existed & observed
    paired = revised & supported
    score = dict(initial_cells=int(existed.sum()), final_cells=int(observed.sum()), added=int(added.sum()),
                 revised=int(revised.sum()), removed=int((existed & ~observed).sum()),
                 reproduced_additions=int((added & supported).sum()), extra_cells=int((supported & ~observed).sum()),
                 paired_revisions=int(paired.sum()))
    if paired.any():
        for key, values in (("initial", initial), ("modeled", modeled)):
            error = (values[paired]-final[paired])*grid["position_divisor"]
            score[key+"_mae_steps"] = float(np.abs(error).mean())
    return score


def peak_response(time, watts, cadence, events):
    """First report within 15 W after the peak, without crossing a target change."""
    if not np.isfinite(watts).any():
        return None
    peak = np.nanargmax(watts)
    index = np.searchsorted(events[:, 0], time[peak], side="right")-1
    target = events[index, 1]
    end = events[index+1, 0] if index+1 < len(events) else np.inf
    hits = np.flatnonzero((time > time[peak]) & (time < end) & (np.abs(watts-target) <= 15))
    return dict(time_s=float(time[peak]), target_w=int(target), peak_w=float(watts[peak]),
                rpm=float(cadence[peak]), first_within_15w_s=float(time[hits[0]]-time[peak]) if len(hits) else None)


def grade_meter(time, watts, cadence, events, test_window=None):
    """Use each stream's own sample times. Preserve gaps and the full workout score."""
    index = np.searchsorted(events[:, 0], time, side="right")-1
    target = np.where(index >= 0, events[index, 1], 0)
    active = target > 0
    settled = active & (time-events[index, 0] >= 5)
    test = np.zeros(len(time), dtype=bool)
    if test_window is not None:
        test = active & (time >= test_window[0]) & (time < test_window[1])

    def score(mask):
        return metrics(target[mask], watts[mask])

    by_target = {str(int(w)): score(settled & (target == w)) for w in np.unique(target[settled])
                 if np.count_nonzero(settled & (target == w)) >= 100}
    return dict(erg=score(active), first_5s=score(active & ~settled), after_5s=score(settled),
                after_5s_by_target=by_target, outside_test_after_5s=score(settled & ~test),
                cadence_test=peak_response(time[test], watts[test], cadence[test], events))


def replay_meter(data, events, profile, table, exe, output, *, phase=0, sensitivity=3, test_window=None, noise_seed=None):
    """Only the original table, initial coordinate, cadence and FTMS commands drive this replay."""
    if not 0 <= phase < 1:
        raise ValueError("Pedal packet phase must be in [0, 1) seconds")
    workout, start = recorded_workout(events, len(data))
    config = BikeConfig(**profile["bike"])
    if noise_seed is None:
        config.noise_w = 0
    trace, metadata = run(workout, config, exe, output, packet_ingress=True, meter_table=table, meter_crank=True,
                          control_start_s=start, initial_position=round(data[0, 3]), sensitivity=sensitivity, shift_step=1200,
                          seed=27 if noise_seed is None else noise_seed,
                          cadence_trace=data[:, [0, 2]], power_schedule=SensorSchedule(1, phase_s=phase))
    section = trace[trace[:, 0] >= start]
    if not len(section):
        raise ValueError("Replay needs at least one ERG pedal sample")
    scores = grade_meter(section[:, 0], section[:, 2], section[:, 14], events, test_window)
    scores["rises_100w_outside_test"] = rise_peaks(section, events, min_rise=100, exclude=test_window)
    scores["firmware_minus_cps"] = metrics(section[:, 2], section[:, 13])
    # Away from phase zero, grade against the FTMS timeline only. A shifted
    # packet cannot be paired with a whole-second recorder bin exactly.
    if phase == 0:
        observed = data[(data[:, 0] >= start) & (data[:, 0] < workout.duration)]
        if not np.array_equal(observed[:, [0, 5]], section[:, :2]):
            raise ValueError("Replay times and targets must match the meter recording")
        scores["modeled_minus_recorded_pedals"] = metrics(observed[:, 1], section[:, 2])
        scores["position_mae_steps"] = float(np.mean(np.abs(section[:, 4]-observed[:, 3])))
        heat_error = np.abs(section[:, 15]-observed[:, 8])
        if np.isfinite(heat_error).any():
            scores["estimated_flywheel_mae_f"] = float(np.nanmean(heat_error))
    return scores, metadata


def validate_meter_ride(args):
    alignment = None
    reference = METER_RECORDING
    if args.log:
        reference = args.output/"reference.csv"
        alignment = import_table_reference(args.log, args.csv, reference, meter=True)
    data, events = load_table_reference(reference, meter=True)
    snapshots = reference.with_suffix(".device.csv")
    if args.log:
        np.savetxt(snapshots, device_samples(args.log, data), fmt="%d", delimiter=",", header=FIELDS, comments="")
    device = load_device(snapshots)
    test = args.cadence_test or (CADENCE_TEST if not args.log else None)
    after = args.after_table or (AFTER_TABLE if not args.log and args.table == TABLE else None)
    profile = json.loads(args.profile.read_text(encoding="utf-8"))
    prediction, baseline = reference_predictions(data, profile)
    pedaling = data[:, 2] >= 40
    active = data[:, 5] > 0
    recording = grade_meter(data[:, 0], data[:, 1], data[:, 2], events, test)
    recording["smarttest_minus_ant"] = metrics(data[active, 1], data[active, 6])
    recording["device_cadence_test"] = grade_meter(device[:, 0]/1000, device[:, 4], device[:, 2], events, test)["cadence_test"]
    report = dict(recording=recording, alignment=alignment, cadence_test_s=test,
                  plant_holdout=metrics(data[pedaling, 1], prediction[pedaling]),
                  lag_only_holdout=metrics(data[pedaling, 1], baseline[pedaling]), replays=[])
    exe = build(args.output/"native", source_root=args.firmware_root, packet_ingress=True, timed_stepper=True)
    for i, phase in enumerate(args.phases):
        folder = args.output/f"replay_{i}"
        scores, metadata = replay_meter(data, events, profile, args.table, exe, folder, phase=phase,
                                        sensitivity=args.sensitivity, test_window=test, noise_seed=args.noise_seed)
        if after:
            scores["table_learning"] = grade_learning(args.table, after, folder, profile["bike"]["max_position"])
        report["replays"].append(dict(phase_s=phase, folder=folder.name, scores=scores, simulation=metadata))
    (args.output/"validation.json").write_text(json.dumps(report, indent=2, allow_nan=False)+"\n", encoding="utf-8")
    return report
