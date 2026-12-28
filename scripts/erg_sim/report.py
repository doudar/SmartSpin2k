"""Portable JSON/Markdown results and static matplotlib figures."""

import json
from pathlib import Path


def _metric(value, unit="W", decimals=1):
    return "n/a" if value is None else f"{value:.{decimals}f}{' ' if unit else ''}{unit}"


def _score_lines(score):
    lines = [f"Maximum absolute error: **{_metric(score['max_absolute_error_w'])}**. "
             f"95th percentile: **{_metric(score['p95_absolute_error_w'])}**. "
             f"Mean absolute error: **{_metric(score['mae_w'])}**.", "",
             "| Strictly over | Samples | Episodes | Seconds | Time | Longest episode |",
             "|---|---:|---:|---:|---:|---:|"]
    for threshold, values in score["deviations_over_w"].items():
        percent = "n/a" if values['percent_time'] is None else f"{values['percent_time']:.2f}%"
        lines.append(f"| {threshold} W | {values['samples']} | {values['episodes']} | {values['seconds']:.1f} | {percent} | {values['longest_episode_s']:.1f} s |")
    return lines


def save_run(output, trace, report, metadata):
    output = Path(output)
    (output/"score.json").write_text(json.dumps({"run": metadata, "score": report}, indent=2), encoding="utf-8")
    text = ["# ERG simulator result", "", f"Workout: {metadata.get('workout', 'reference replay')}", "",
            f"FTP: {metadata.get('ftp_w', 'n/a')} W; duration: {report['duration_s']/60:.1f} min; seed: {metadata['seed']}.", ""]
    tracking = report.get("after_interval_grace")
    if tracking is not None:
        text += [f"## Tracking after a {tracking['grace_s']:g}-second settling allowance", "",
                 f"The headline errors and table count reports **at least {tracking['grace_s']:g} seconds after each interval starts**, "
                 "including workout start and ramp starts. Ramp watt updates do not restart this allowance.", "",
                 f"Scored: **{tracking['samples']} reports / {tracking['scored_seconds']:.1f} seconds**; "
                 f"excluded: {tracking['excluded_samples']} reports / {tracking['excluded_seconds']:.1f} seconds. "
                 "Time percentages use the scored duration. Excluded gaps split episodes; held samples stop at the next interval.", ""]
        if not tracking["samples"]:
            text += ["No reports remain after the settling allowance; tracking error metrics are unavailable.", ""]
        text += _score_lines(tracking)
        text += ["", "## Full workout — no settling allowance", "",
                 "These comparison metrics include every report and remain the basis for the existing regression limits.", ""]
    text += _score_lines(report)
    if "travel" in report:
        tr = report["travel"]
        steps = lambda value: "never" if value is None else f"{value:.0f} steps"
        seconds = lambda value: "never" if value is None else f"{value:.0f} s"
        text += ["", "## Travel and endstops", "",
                 f"Homing: **{metadata.get('homing', 'homed')}**; physical start {metadata.get('initial_position_steps')} steps, "
                 f"firmware start {metadata.get('firmware_start_steps')} steps; min/max watts {metadata.get('min_watts')}/{metadata.get('max_watts')}.", "",
                 f"- Time against minimum / maximum stop: {tr['seconds_at_min_stop']:.0f} s / {tr['seconds_at_max_stop']:.0f} s",
                 f"- Lost pulses (firmware counted, bike did not move): max {tr['lost_pulses_max_abs']:.0f}, final {tr['lost_pulses_final']:.0f}",
                 f"- Largest command beyond a physical stop: {tr['max_command_beyond_stop_steps']:.0f} steps"]
        if "first_min_limit_s" in tr:
            text += [f"- Watt-derived min limit first set: {seconds(tr['first_min_limit_s'])}; final (physical axis): {steps(tr['final_min_limit_physical'])}",
                     f"- Watt-derived max limit first set: {seconds(tr['first_max_limit_s'])}; final (physical axis): {steps(tr['final_max_limit_physical'])}"]
    table_power = "firmware_estimate" in report
    table_note = "The firmware starts with an empty power table and learns during the ride. "
    if table_power:
        table_note = f"The firmware used the unchanged table from {metadata['initial_table']}. "
        text += ["", "## Table power", "",
                 "The primary scores compare simulated pedals with requested watts. Only cadence packets reached the firmware. "
                 f"Its own table estimate tracked the target with a full-workout MAE of **{_metric(report['firmware_estimate']['mae_w'])}**. "
                 "Both series are in trace.csv."]
    elif metadata.get("feedback") == "power meter with CPS and CSC":
        table_note = f"The firmware starts with {metadata['initial_table']} and learns from measured power. "
        text += ["", "## Power meter", "",
                 "Scores use the 1 Hz power packets delivered to the firmware. The trace also includes continuous simulated power at each motor tick."]
    text += ["", "Counts are one per sensor report, not per firmware tick. Episodes group adjacent reports; durations use sample-and-hold. "
             "The plots retain the complete power and error traces. The JSON also contains signed peaks, RMS error, "
             "steady tracking, and time to stay within 20 W for five seconds after each large transition.", "",
             table_note + "Cadence variability and assumed mechanical limits are configurable. This is a software simulation."]
    if "power_table" in metadata:
        table = metadata["power_table"]
        text += ["", f"Final table: **{table['supported_cells']}/{table['total_cells']} supported cells**. "
                 "[Table graph](power_table.png) · [PTAB snapshot](learned.ptab) · [CSV](power_table.csv).",
                 "", f"Cadence source: {metadata['cadence_source']}. Plan fingerprint: `{metadata.get('cadence_plan_sha256') or 'n/a'}`."]
    (output/"report.md").write_text('\n'.join(text)+'\n', encoding="utf-8")


def plot_run(output, trace, title="Random Attacks — production ERG + simulated bike", *, workout=None, ftp=305, score=None, travel=None):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    import numpy as np
    from matplotlib.collections import PolyCollection
    from matplotlib.patches import FancyBboxPatch
    from matplotlib.lines import Line2D

    # Workout overview: segment silhouette behind independently scaled power
    # and cadence. Color is determined by FTP-relative intensity, including ramps.
    background, panel, text = "#101b26", "#192735", "#dbe8f0"
    fig = plt.figure(figsize=(16, 7.5), facecolor=background)
    fig.suptitle(title, x=.065, y=.965, ha="left", color=text, fontsize=17, fontweight="bold")
    duration = workout.duration if workout is not None else trace[-1, 0]+1
    tracking = score.get("after_interval_grace") if score else None
    displayed_score = tracking if tracking is not None else score
    error_suffix = f" ({tracking['grace_s']:g}s+)" if tracking is not None else ""
    summary = [("DURATION", f"{int(duration)//60}:{int(duration)%60:02d}"), ("FTP", f"{ftp:g} W"),
               ("AVG POWER", f"{np.mean(trace[:, 2]):.0f} W"), ("AVG CADENCE", f"{np.mean(trace[:, 3]):.0f} RPM"),
               ("95% ABS ERROR"+error_suffix, _metric(displayed_score['p95_absolute_error_w'], decimals=0) if displayed_score else "—"),
               ("MAX ABS ERROR"+error_suffix, _metric(displayed_score['max_absolute_error_w'], decimals=0) if displayed_score else "—")]
    for i, (label, value) in enumerate(summary):
        x = .065+i*.147
        fig.add_artist(FancyBboxPatch((x, .805), .136, .105, boxstyle="round,pad=.008,rounding_size=.009",
                                      transform=fig.transFigure, facecolor=panel, edgecolor="#304253", linewidth=.8))
        fig.text(x+.011, .88, label, color="#91a6b7", fontsize=8, weight="bold")
        fig.text(x+.011, .837, value, color="#78e3ed" if i == 2 else "#55e39b" if i == 3 else text, fontsize=20, weight="bold")
    ax = fig.add_axes((.065, .13, .88, .59), facecolor=panel)
    colors = ["#536c88", "#297eb8", "#299b72", "#beaa35", "#d88432", "#c24e51"]
    def zone(watts):
        return colors[int(np.searchsorted([.55, .75, .9, 1.05, 1.2], watts/ftp))]
    vertices, facecolors = [], []
    if workout is not None:
        start = 0.0
        for segment in workout.segments:
            count = max(1, int(segment.duration_s/3)) if segment.start_w != segment.end_w else 1
            edges = np.linspace(start, start+segment.duration_s, count+1)
            watts = np.linspace(segment.start_w, segment.end_w, count+1)
            for a, b, wa, wb in zip(edges, edges[1:], watts, watts[1:]):
                vertices.append([(a/60, 0), (a/60, wa), (b/60, wb), (b/60, 0)])
                facecolors.append(zone((wa+wb)/2))
            start += segment.duration_s
        duration = workout.duration
    else:
        duration = trace[-1, 0]+1
        for a, b in zip(trace, np.vstack((trace[1:], trace[-1:]+np.array([1]+[0]*9)))):
            vertices.append([(a[0]/60, 0), (a[0]/60, a[1]), (b[0]/60, a[1]), (b[0]/60, 0)])
            facecolors.append(zone(a[1]))
    ax.add_collection(PolyCollection(vertices, facecolors=facecolors, edgecolors="none", alpha=.58))
    t = trace[:, 0]/60
    ax.step(t, trace[:, 1], where="post", color="#c4d6e1", alpha=.65, linewidth=.7)
    ax.plot(t, trace[:, 2], color="#78e3ed", linewidth=1.0, label="Power · W")
    ax.set(xlim=(0, duration/60), ylim=(0, max(trace[:, 1].max(), trace[:, 2].max())*1.13), xlabel="Elapsed time (min)", ylabel="Power (W)")
    ax2 = ax.twinx()
    ax2.plot(t, trace[:, 3], color="#55e39b", linewidth=1.0, alpha=.95, label="Cadence · RPM")
    cadence_path = Path(output)/"cadence.csv"
    if cadence_path.exists():
        callouts = np.genfromtxt(cadence_path, delimiter=",", skip_header=1)
        if callouts.ndim == 2:
            ax2.plot(callouts[:, 0]/60, callouts[:, 2], color="#bdffd9", linestyle="--", linewidth=.8, alpha=.7)
    ax2.set(ylim=(0, max(160, trace[:, 3].max()*1.2)), ylabel="Cadence (RPM)")
    for axis in (ax, ax2):
        axis.tick_params(colors="#9eb4c5", labelsize=9)
        axis.xaxis.label.set_color(text); axis.yaxis.label.set_color(text)
        for spine in axis.spines.values(): spine.set_color("#344857")
    ax2.yaxis.label.set_color("#55e39b")
    ax.grid(axis="y", color="#70818e", alpha=.22, linewidth=.8)
    legend = ax.legend(handles=[Line2D([0], [0], color="#78e3ed", label="Power · W"),
                                Line2D([0], [0], color="#55e39b", label="Cadence · RPM"),
                                *([Line2D([0], [0], color="#bdffd9", linestyle="--", label="Cadence callout")] if cadence_path.exists() else []),
                                Line2D([0], [0], color="#c4d6e1", label="ERG segments · FTP zones")],
                       loc="lower center", bbox_to_anchor=(.5, 1.025), ncol=4, frameon=False, fontsize=10)
    for label in legend.get_texts(): label.set_color(text)
    rider_label = "fixed interval cadence" if cadence_path.exists() else "recorded or stochastic cadence"
    score_note = f"  /  error scores exclude first {tracking['grace_s']:g}s of each interval" if tracking is not None else ""
    signal = "simulated pedals, CSC-only feedback" if score and "firmware_estimate" in score else "raw 1 Hz feedback"
    fig.text(.065, .038, f"Production SmartSpin2k ERG  /  fitted bike + {rider_label}  /  {signal}"+score_note, color="#8da5b7", fontsize=9)
    fig.savefig(Path(output)/"response.png", dpi=160, facecolor=background)
    fig.savefig(Path(output)/"response.svg", facecolor=background)
    plt.close(fig)

    # Separate detail view for debugging changes that are hard to see at scale.
    show_travel = travel is not None and trace.shape[1] > 11
    fig, axes = plt.subplots(4 if show_travel else 3, 1, figsize=(15, 12 if show_travel else 9), sharex=True, constrained_layout=True)
    t = trace[:, 0]/60
    axes[0].plot(t, trace[:, 1], color="#222222", label="Workout target", linewidth=1.5)
    axes[0].plot(t, trace[:, 2], color="#187cba", label="Simulated reported power", linewidth=.8)
    if score and "firmware_estimate" in score:
        axes[0].plot(t, trace[:, 13], color="#bd5928", label="Firmware table power", linewidth=.8)
    axes[0].set(ylabel="Power (W)", title=title); axes[0].legend()
    axes[1].plot(t, trace[:, 2]-trace[:, 1], color="#b64a31", linewidth=.7)
    for band in (20, -20): axes[1].axhline(band, color="gray", linestyle="--", linewidth=.6)
    axes[1].set(ylabel="Error (W)", title="Full error trace — includes interval settling")
    axes[2].plot(t, trace[:, 3], color="#2b8756", linewidth=.8)
    axes[2].set(ylabel="Cadence (RPM)", xlabel="Simulation time (min)")
    if show_travel:
        # Everything on the bike's physical axis: firmware values shifted by the
        # current (counter - physical) offset, which grows when pulses are lost.
        lo, hi = travel
        offset = trace[:, 5]-trace[:, 4]
        span = hi-lo
        view = lambda values: np.where(np.abs(values) < 2e8, np.clip(values-offset, lo-span, hi+span), np.nan)
        axes[3].plot(t, trace[:, 4], color="#187cba", linewidth=.9, label="Physical position")
        axes[3].plot(t, view(trace[:, 6]), color="#ac8537", linewidth=.6, alpha=.8, label="Commanded (physical equivalent)")
        axes[3].plot(t, view(trace[:, 10]), color="#2b8756", linewidth=1, linestyle="--", label="Firmware min limit")
        axes[3].plot(t, view(trace[:, 11]), color="#b64a31", linewidth=1, linestyle="--", label="Firmware max limit")
        for stop in (lo, hi): axes[3].axhline(stop, color="black", linewidth=.8)
        axes[3].set(ylabel="Steps", xlabel="Simulation time (min)", ylim=(lo-.25*span, hi+.25*span),
                    title="Travel — black lines are physical stops; limits are absent until learned from min/max watts")
        axes[3].legend(loc="upper right", fontsize=8)
        axes[2].set(xlabel=None)
    for ax in axes: ax.grid(alpha=.2)
    fig.savefig(Path(output)/"diagnostics.png", dpi=140)
    plt.close(fig)
    if (Path(output)/"learned.ptab").exists():
        from .power_table import plot_table
        plot_table(output, None if score and "firmware_estimate" in score else trace)


def plot_reference(output, data, prediction, baseline, split):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    fig, axes = plt.subplots(2, 1, figsize=(15, 7), constrained_layout=True)
    for ax in axes:
        ax.plot(data[:, 0]/60, data[:, 1], color="#222222", label="Device log", linewidth=.8)
        ax.plot(data[:, 0]/60, prediction, color="#187cba", label="Fitted delayed bike", linewidth=.8)
        ax.axvline(split/60, color="#b64a31", linestyle="--", label="Held-out portion starts")
        ax.set(ylabel="Power (W)", xlabel="Time (min)"); ax.grid(alpha=.2)
    axes[0].set(title="Recorded motor/cadence → predicted bike power; chronological holdout")
    axes[0].legend()
    axes[1].plot(data[:, 0]/60, baseline, color="#ac8537", linewidth=.6, alpha=.6, label="Independently fitted zero-lag baseline")
    axes[1].set(xlim=(10, 17), title="Motor response detail"); axes[1].legend()
    fig.savefig(Path(output)/"fit.png", dpi=140); plt.close(fig)


def plot_table_ride(output, data, prediction, baseline, split):
    """Show the same pedal samples against the device and both fitted models."""
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    import numpy as np

    t, pedal, smart = data[:, 0], data[:, 1], data[:, 6]
    valid = (t >= (split or 0)) & np.isfinite(pedal) & np.isfinite(smart) & (data[:, 2] >= 40)
    peak = int(np.argmax(np.where(valid, np.abs(smart-pedal), -1)))
    start, end = max(0, peak-15), min(len(t)-1, peak+45)
    window = slice(start, end+1)
    ink, blue, orange, green = "#182f43", "#156dae", "#bf541c", "#037968"
    fig = plt.figure(figsize=(14, 7.6), layout="constrained")
    grid = fig.add_gridspec(2, 2, height_ratios=[1.15, 1])
    full, measured, model = [fig.add_subplot(cell) for cell in (grid[0, :], grid[1, 0], grid[1, 1])]
    full.plot(t/60, pedal, color=ink, lw=.8, label="Assioma pedals")
    full.plot(t/60, smart, color=blue, lw=1, label="SmartTest table power")
    if split is not None:
        full.axvline(split/60, color=green, ls="--", label="Start of model holdout")
    full.axvspan(t[start]/60, t[end]/60, color=orange, alpha=.13, label="Detail below")
    full.set(xlabel="Ride time (min)", xlim=(0, t[-1]/60))
    full.set_title("SmartTest and Assioma  /  One-second readings", loc="left", color=ink, fontweight="bold", pad=12)
    x = t[window]-t[start]
    for ax in (measured, model):
        ax.plot(x, pedal[window], color=ink, lw=1.7, marker=".", label="Assioma")
        ax.set(xlabel=f"Seconds from {start//60}:{start%60:02d}", xlim=(0, x[-1]))
    measured.plot(x, smart[window], lw=2, color=blue, label="SmartTest")
    measured.step(x, data[window, 5], where="post", color=orange, ls="--", label="ERG target")
    measured.set_title(f"Largest held-out meter gap  /  {smart[peak]-pedal[peak]:+.0f} W at {peak//60}:{peak%60:02d}",
                       loc="left", color=ink, fontweight="bold", pad=12)
    model.plot(x, baseline[window], color=orange, lw=1.5, ls="--", label="Lag only")
    model.plot(x, prediction[window], color=green, lw=2, label="Heat and crank inertia")
    model.set_title("Predicted pedals  /  Recorded motor position and cadence", loc="left", color=ink, fontweight="bold", pad=12)
    for ax in (full, measured, model):
        ax.set_ylim(0, np.nanmax([pedal, prediction, smart, baseline])*1.22)
        ax.set_ylabel("Power (W)")
        ax.grid(axis="y", alpha=.2)
        ax.spines[["right", "top"]].set_visible(False)
        ax.legend(loc="upper left", ncol=len(ax.lines)+1, frameon=False, fontsize=9)
    fig.savefig(Path(output)/"table_ride.png", dpi=150)
    plt.close(fig)
