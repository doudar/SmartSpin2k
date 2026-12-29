"""python -m scripts.erg_sim {fit,run,validate,table-ride,meter-ride,import-ptab,matrix} --help"""

import argparse
from dataclasses import asdict, replace
import json
import hashlib
from pathlib import Path

import numpy as np

from .bridge import ROOT, build
from .calibrate import fit_bike, metrics, predict_reference
from .model import BikeConfig, RiderConfig
from .reference import first_erg_section, import_reference, load_reference
from .report import plot_reference, plot_run, save_run
from .runner import run
from .scoring import grade, travel_summary
from .workout import Workout

HERE = Path(__file__).resolve().parent


def write_json(path, data):
    Path(path).write_text(json.dumps(data, indent=2)+'\n', encoding="utf-8")


def add_setup_arguments(parser):
    parser.add_argument("--min-watts", type=int, default=50, help="user minimum brake watts (firmware default 50)")
    parser.add_argument("--max-watts", type=int, default=1000, help="user maximum brake watts (firmware default 1000)")
    parser.add_argument("--shift-step", type=int, default=1000)


def setup(args):
    values = dict(min_watts=args.min_watts, max_watts=args.max_watts, shift_step=args.shift_step)
    if isinstance(getattr(args, "homing", None), str):
        values["homed"] = args.homing == "homed"
    return values


def resolve_start(spec, profile, cfg):
    if spec == "profile": return profile.get("start_position", 7433)
    if spec == "min": return cfg.min_position
    if spec == "max": return cfg.max_position
    if spec == "mid": return (cfg.min_position+cfg.max_position)/2
    return int(spec)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    fit = sub.add_parser("fit", help="align FIT/log, fit only the first 65%, evaluate the held-out remainder")
    fit.add_argument("--log", required=True, type=Path)
    fit.add_argument("--fit", required=True, type=Path)
    fit.add_argument("--train-fraction", default=.65, type=float)
    fit.add_argument("--output", type=Path, default=ROOT/"test/output/erg_fit")
    fit.add_argument("--no-plot", action="store_true")
    sim = sub.add_parser("run", help="run an ERG workout through production C++ with simulated bike feedback")
    sim.add_argument("--workout", type=Path, default=HERE/"workouts/Random_Attacks.zwo")
    sim.add_argument("--profile", type=Path, default=HERE/"profiles/ride_20260927.json")
    sim.add_argument("--ftp", type=float, default=305)
    sim.add_argument("--seed", type=int, default=27)
    sim.add_argument("--speed", type=float, default=0, help="0: unlimited; 1: real time; 20: 20x real time")
    sim.add_argument("--tick-ms", type=int, default=20)
    sim.add_argument("--sensitivity", type=float, default=5)
    sim.add_argument("--rider-mode", choices=("planned", "stochastic"), default="planned",
                     help="fixed interval callouts for comparisons, or the original stochastic stress rider")
    sim.add_argument("--cadence", type=float, default=None)
    sim.add_argument("--variation", type=float, default=None)
    sim.add_argument("--lag-scale", type=float, default=1, help="scale both fitted delay and lag for robustness testing")
    sim.add_argument("--output", type=Path, default=ROOT/"test/output/erg_sim")
    sim.add_argument("--no-plot", action="store_true")
    add_setup_arguments(sim)
    sim.add_argument("--homing", choices=("homed", "unhomed"), default="homed",
                     help="homed: saved 0..max travel; unhomed: never calibrated, limits learned from min/max watts")
    sim.add_argument("--start-position", default="profile",
                     help="physical start: steps, 'profile' (profile start_position or 7433), 'min', 'max', or 'mid'")
    sim.add_argument("--firmware-position", type=int, default=None,
                     help="unhomed boot coordinate; default is the Unlimited start gear, 8 x shift step")
    sim.add_argument("--exe", type=Path, default=None, help="reuse an already built native bridge")
    tables = sim.add_mutually_exclusive_group()
    tables.add_argument("--power-table", type=Path, help="enable pTab4Pwr with a matching learned CSV export and CSC-only packets")
    tables.add_argument("--meter-table", type=Path, help="load a saved table for ERG lookups and use power-meter and cadence packets")
    sim.add_argument("--floor-watts", type=float, default=None,
                     help="bike power at minimum resistance and 80 RPM (scales with cadence^1.5); default: profile value or 0")
    imp = sub.add_parser("import-ptab", help="convert a learned power-table CSV export into a bike profile")
    imp.add_argument("table", type=Path)
    imp.add_argument("--name", required=True, help="profile name, e.g. bowflex_c6")
    imp.add_argument("--hmax", type=int, default=None, help="override physical maximum (full-scale steps)")
    imp.add_argument("--base-profile", type=Path, default=HERE/"profiles/ride_20260927.json",
                     help="source of lag, delay, noise and rider parameters")
    imp.add_argument("--output", type=Path, default=HERE/"profiles")
    matrix = sub.add_parser("matrix", help="run bikes x homed/unhomed x physical start positions and summarize")
    matrix.add_argument("--profiles", type=Path, nargs="+", default=None, help="default: every profile in profiles/")
    matrix.add_argument("--workout", type=Path, default=HERE/"workouts/Random_Attacks.zwo")
    matrix.add_argument("--ftp", type=float, default=305)
    matrix.add_argument("--seeds", type=int, nargs="+", default=[27])
    matrix.add_argument("--sensitivity", type=float, default=5)
    matrix.add_argument("--starts", nargs="+", default=["profile", "min", "max"],
                        help="unhomed physical starts; homed runs always use the profile start")
    matrix.add_argument("--homing", nargs="+", choices=("homed", "unhomed"), default=["homed", "unhomed"])
    matrix.add_argument("--floors", type=float, nargs="+", default=[0, 40],
                        help="minimum-resistance power at 80 RPM to test; 0 keeps the table's 0 W minimum stop")
    matrix.add_argument("--jobs", type=int, default=4)
    matrix.add_argument("--plot", action="store_true", help="write charts for every run (slower)")
    matrix.add_argument("--output", type=Path, default=ROOT/"test/output/erg_matrix")
    add_setup_arguments(matrix)
    validate = sub.add_parser("validate", help="evaluate stored fit and close the loop on the first continuous recorded ERG interval")
    validate.add_argument("--reference", type=Path, default=ROOT/"test/data/erg_reference_20260927.csv")
    validate.add_argument("--profile", type=Path, default=HERE/"profiles/ride_20260927.json")
    validate.add_argument("--output", type=Path, default=ROOT/"test/output/erg_validation")
    validate.add_argument("--no-plot", action="store_true")
    ride = sub.add_parser("table-ride", help="compare table power to Assioma and replay the recorded ERG section")
    ride.add_argument("--log", type=Path, help="device log paired with --csv to import")
    ride.add_argument("--csv", type=Path, help="Watt-Studio recording paired with --log")
    ride.add_argument("--table", type=Path, default=HERE/"profiles/tables/peloton_20261223.ptab")
    ride.add_argument("--profile", type=Path, default=HERE/"profiles/peloton_20261223.json")
    ride.add_argument("--reference", type=Path, help="override the default December recording")
    fit_mode = ride.add_mutually_exclusive_group()
    fit_mode.add_argument("--refit", action="store_true", help="refit from the sanitized reference")
    fit_mode.add_argument("--holdout", action="store_true",
                          help="evaluate all of an independent recording without refitting (default ride: December 27)")
    ride.add_argument("--sensitivity", type=float, default=3)
    ride.add_argument("--cadence-period", type=float, default=.25, help="simulated CSC notification period in seconds")
    ride.add_argument("--cadence-phase", type=float, default=0, help="time of first simulated CSC packet in seconds")
    ride.add_argument("--output", type=Path, default=ROOT/"test/output/table_ride")
    ride.add_argument("--no-plot", action="store_true")
    meter = sub.add_parser("meter-ride", help="replay the pedal-controlled December 28 ride with combined CPS crank and power")
    meter.add_argument("--log", type=Path, help="device log paired with --csv to import another meter ride")
    meter.add_argument("--csv", type=Path, help="Watt-Studio recording paired with --log")
    meter.add_argument("--table", type=Path, default=HERE/"profiles/tables/peloton_20261223.ptab", help="pre-ride power table")
    meter.add_argument("--after-table", type=Path, help="post-ride export for scoring the final learned grid only")
    meter.add_argument("--profile", type=Path, default=HERE/"profiles/peloton_20261223.json")
    meter.add_argument("--firmware-root", type=Path, help="compile a comparison checkout with the same host adapter and motor")
    meter.add_argument("--sensitivity", type=float, default=3)
    meter.add_argument("--phases", type=float, nargs="+", default=[0], help="first CPS packet offsets in seconds, each in [0, 1)")
    meter.add_argument("--noise-seed", type=int, help="enable the profile's correlated pedal noise with a repeatable seed")
    meter.add_argument("--cadence-test", type=float, nargs=2, metavar=("START", "END"), help="separately score a cadence test (seconds)")
    meter.add_argument("--output", type=Path, default=ROOT/"test/output/meter_ride")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    if args.command in ("table-ride", "meter-ride"):
        if bool(args.log) != bool(args.csv):
            parser.error("Supply both --log and --csv, or neither")
        if args.command == "meter-ride":
            from .meter_ride import validate_meter_ride
            if any(not 0 <= phase < 1 for phase in args.phases):
                parser.error("Each CPS phase must be in [0, 1) seconds")
            if args.cadence_test and not 0 <= args.cadence_test[0] < args.cadence_test[1] < np.inf:
                parser.error("Cadence test needs finite, increasing start and end times")
            print(json.dumps(validate_meter_ride(args), indent=2))
        else:
            from .table_ride import validate_ride
            print(json.dumps(validate_ride(args), indent=2))
    elif args.command == "fit":
        data, alignment, events = import_reference(args.log, args.fit, args.output/"ride.csv")
        profile, prediction, baseline = fit_bike(data, args.train_fraction)
        profile["alignment"] = alignment
        # Identify baseline cadence statistics only from the training portion.
        cad = data[(data[:, 0] < profile["identification"]["training_end_s"]) & (data[:, 2] >= 40), 2]
        cadence_rho = float(np.corrcoef(cad[:-1], cad[1:])[0, 1])
        rider = RiderConfig(preferred_cadence=float(np.median(cad)), variation_rpm=float(np.std(cad)),
                             correlation_s=float(-np.median(np.diff(data[:, 0]))/np.log(np.clip(cadence_rho, .01, .999))))
        profile["rider"] = asdict(rider)
        profile["rider_identification"] = {"training_cadence_median_rpm": float(np.median(cad)),
                                             "training_cadence_std_rpm": float(np.std(cad)),
                                             "lag_one_correlation": cadence_rho,
                                             "note": "Cadence distribution and autocorrelation estimated from training data. Intentional changes are mixed with wander; load response and fatigue remain assumptions."}
        profile["sources"] = {"log_sha256": hashlib.sha256(args.log.read_bytes()).hexdigest(),
                              "fit_sha256": hashlib.sha256(args.fit.read_bytes()).hexdigest()}
        write_json(args.output/"profile.json", profile)
        write_json(args.output/"target_events.json", events.tolist())
        if not args.no_plot: plot_reference(args.output, data, prediction, baseline, profile["identification"]["training_end_s"])
        print(json.dumps(profile, indent=2))
    elif args.command == "run":
        profile = json.loads(args.profile.read_text(encoding="utf-8"))
        cfg = BikeConfig(**profile["bike"])
        if args.floor_watts is not None: cfg = replace(cfg, floor_watts_at_80rpm=args.floor_watts)
        if not np.isfinite(args.lag_scale) or args.lag_scale < 0: parser.error("lag-scale must be finite and nonnegative")
        cfg.delay_s *= args.lag_scale; cfg.lag_s *= args.lag_scale
        rider = RiderConfig(**profile.get("rider", {}))
        if args.rider_mode == "planned" and (args.cadence is not None or args.variation is not None):
            parser.error("Use --rider-mode stochastic with --cadence/--variation, or edit the workout cadence sidecar")
        if args.cadence is not None: rider.preferred_cadence = args.cadence
        if args.variation is not None: rider.variation_rpm = args.variation
        rider.__post_init__()
        workout = Workout.load(args.workout, args.ftp)
        packets = args.power_table is not None or args.meter_table is not None
        exe = args.exe or build(args.output/"native", packet_ingress=packets, timed_stepper=packets)
        start = resolve_start(args.start_position, profile, cfg)
        trace, metadata = run(workout, cfg, exe, args.output, seed=args.seed, speed=args.speed, tick_ms=args.tick_ms,
                              sensitivity=args.sensitivity, rider_config=rider, rider_mode=args.rider_mode,
                              initial_position=start, firmware_position=args.firmware_position, packet_ingress=packets,
                              power_table=args.power_table, meter_table=args.meter_table, **setup(args))
        metadata.update(workout=args.workout.name, ftp_w=args.ftp, profile=str(args.profile), bike=asdict(cfg))
        reports = trace
        if args.meter_table is not None:
            # Packet mode retains every integration tick for diagnostics.
            # The CLI uses the default 1 Hz meter with no transport delay.
            reports = trace[::1000//args.tick_ms].copy()
            reports[:, 2] = reports[:, 14]
            metadata["power_evaluation_signal"] = "1 Hz delivered CPS watts (latest_delivered_sensor_power_w)"
        scores = grade(reports, workout.duration, workout)
        if args.power_table is not None:
            scores["firmware_estimate"] = grade(trace[:, [0, 1, 13]], workout.duration, workout)
        scores["travel"] = travel_summary(trace, workout.duration, cfg.min_position, cfg.max_position)
        save_run(args.output, reports, scores, metadata)
        if not args.no_plot:
            plot_run(args.output, reports, f"{args.workout.stem} — {profile.get('name', args.profile.stem)}, {metadata['homing']}, FTP {args.ftp:g} W, seed {args.seed}",
                     workout=workout, ftp=args.ftp, score=scores, travel=(cfg.min_position, cfg.max_position))
        print((args.output/"report.md").read_text(encoding="utf-8"))
        print(f"Simulated {workout.duration:.0f}s in {metadata['wall_seconds']:.2f}s. Results: {args.output}")
    elif args.command == "import-ptab":
        from .bikes import profile_from_ptab
        base = json.loads(args.base_profile.read_text(encoding="utf-8"))
        profile = profile_from_ptab(args.table, base, hmax=args.hmax, name=args.name)
        args.output.mkdir(parents=True, exist_ok=True)
        write_json(args.output/f"{args.name}.json", profile)
        print(json.dumps({k: profile[k] for k in ("name", "start_position", "source", "physical_watts_at_travel_limits")}, indent=2))
    elif args.command == "matrix":
        from .matrix import run_matrix
        profiles = args.profiles or sorted((HERE/"profiles").glob("*.json"))
        run_matrix(profiles, args, setup(args))
    else:
        data = load_reference(args.reference)
        profile = json.loads(args.profile.read_text(encoding="utf-8"))
        cfg = BikeConfig(**profile["bike"])
        pred = predict_reference(data, cfg)
        holdout = (data[:, 0] >= profile["identification"]["training_end_s"]) & (data[:, 2] >= 40) & (data[:, 1] > 0)
        report = {"plant_holdout": metrics(data[holdout, 1], pred[holdout])}
        section, workout = first_erg_section(data)
        duration = workout.duration
        exe = build(args.output/"native")
        trace, metadata = run(workout, cfg, exe, args.output, cadence_trace=section[:, [0, 2]],
                              initial_position=round(section[0, 3]), initial_power=round(section[0, 1]))
        actual_power = np.interp(trace[:, 0], section[:, 0], section[:, 1])
        actual_pos = np.interp(trace[:, 0], section[:, 0], section[:, 3])
        report["closed_loop_power_vs_recording"] = metrics(actual_power, trace[:, 2])
        report["closed_loop_position_mae_steps"] = float(np.mean(np.abs(trace[:, 4]-actual_pos)))
        report["closed_loop_duration_s"] = duration
        report["limitations"] = ["Original table, firmware commit and settings snapshot are unavailable; native starts with an empty table.",
                                  "Targets reconstructed at one-second log resolution; cadence is replayed, power is generated by the bike.",
                                  "Plant fit and closed-loop reproduction are separate validations; neither promises exact historical commands."]
        write_json(args.output/"validation.json", report)
        save_run(args.output, trace, grade(trace, duration, workout), metadata)
        if not args.no_plot:
            plot_run(args.output, trace, "Recorded workout/cadence → current production ERG + fitted bike", workout=workout,
                     score=grade(trace, duration, workout))
            import matplotlib.pyplot as plt
            fig, ax = plt.subplots(2, 1, figsize=(15, 7), sharex=True, constrained_layout=True)
            ax[0].plot(trace[:, 0]/60, actual_power, label="Recorded power", linewidth=.8)
            ax[0].plot(trace[:, 0]/60, trace[:, 2], label="Closed-loop power", linewidth=.8)
            ax[0].set(ylabel="Power (W)"); ax[0].legend()
            ax[1].plot(trace[:, 0]/60, actual_pos, label="Recorded position", linewidth=.8)
            ax[1].plot(trace[:, 0]/60, trace[:, 4], label="Closed-loop position", linewidth=.8)
            ax[1].set(ylabel="Steps", xlabel="Time (min)"); ax[1].legend()
            fig.savefig(args.output/"comparison.png", dpi=140); plt.close(fig)
        print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
