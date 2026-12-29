> This host simulator runs production controller code. The table ride and paired comparisons also exercise packet ingestion. See [ride testing](../../docs/ride-testing.md) for radio, hardware and scheduling limits.

# ERG rider/bike simulator

Runs the actual SmartSpin2k ERG controller against a Python bike, with simulated
time driving **all** controller timestamps, motor travel, cadence changes, power
filtering, transport delay, and sensor reports. No device connection is needed.

## Run the supplied workout

### Run with native tests in VS Code

In the **pioarduino** extension's Project Tasks, choose the **native** environment's
**Test** task (`pio test -e native`). The native environment in `platformio.ini`
contains just this hook:

```ini
extra_scripts = post:scripts/erg_sim/native_hook.py
```

After a successful native build, the hook runs the Python simulator checks,
including the complete Random_Attacks workout at FTP 305 W and the saved-table ride. This also runs when
the binary is already up to date. A simulator failure fails the build/test command;
if it succeeds, the normal native Test action proceeds to the C++ Unity tests.
The hook prints the output folder, `test/output/erg_regression/`; open `response.png`,
`power_table.png`, and `report.md` there in VS Code's Explorer. It uses accelerated
time and requires no bike. Clean/IDE indexing do not run it. `pio test --without-building`
bypasses build hooks. Firmware builds are unaffected. pioarduino retains the `pio`
command and `.platformio` directory names.

This is a local hook: it skips GitHub Actions and requires no workflow changes.
Generic Python test discovery skips the optional simulator suite when its
dependencies are absent; the local native hook instead fails with setup guidance.

Install the dependencies once in **the same Python environment as pioarduino**.
For the default Windows IDE installation, from PowerShell at the repository root:

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\python.exe" -m pip install -r scripts/erg_sim/requirements.txt
```

`g++` must also be on VS Code's PATH (restart VS Code after changing PATH). A
missing dependency fails the native build with setup instructions.

### Run directly

Python 3.11+ and `g++` on PATH are required. From the repository root:

```sh
python -m pip install -r scripts/erg_sim/requirements.txt
python -m scripts.erg_sim run --ftp 305
python -B -m unittest discover -s test -p "test_erg_simulator*.py"
```

The default is the supplied `workouts/Random_Attacks.zwo`, FTP **305 W**, seed 27,
the fixed interval cadence plan beside the workout, and the fitted bike from
`profiles/ride_20260927.json`. The whole 4,525-second workout (75:25) runs
in roughly 8 seconds on the development machine, plus compilation/plotting.

```sh
# Run against wall time; 20 means twenty simulated seconds per real second.
python -m scripts.erg_sim run --speed 1
python -m scripts.erg_sim run --speed 20

# Tune controller sensitivity or stress the assumed lag; use separate outputs.
python -m scripts.erg_sim run --sensitivity 3 --output test/output/erg_sensitivity3
python -m scripts.erg_sim run --lag-scale 2 --seed 28 --output test/output/erg_doublelag

# Optional original stochastic rider for less controlled stress tests.
python -m scripts.erg_sim run --rider-mode stochastic --cadence 90 --variation 4
```

`--speed 0` runs as fast as possible. Pacing changes only wall time, never physics
or firmware time. The default IO interval is 20 ms; `--tick-ms` can divide 1,000
between 1 and 100 ms. Both feedback and controller clocks keep running during
held sensor reports. Repeated equal watts still constitute fresh reports.

The runner rebuilds its native executable on every invocation so edits to
`src/ERG_Mode.cpp`, its settings/helpers, power-table learning, or motor dispatch
are actually tested. It does not build ESP32 firmware or alter controller code.

## Replay the December 23 Peloton table ride

```sh
python -m scripts.erg_sim table-ride
python -m scripts.erg_sim table-ride --refit --output test/output/table_refit
python -m scripts.erg_sim table-ride --log ride.txt --csv recording.csv --table bike.ptab --output test/output/table_import
```

The first command uses the saved profile, numeric samples in
`test/data/table_power_20261223.csv` and subsecond FTMS events in the adjacent
`.targets.csv` file. Open `test/output/table_ride/validation.json`
and `table_ride.png` for the [ride analysis](../../docs/validation/table-power-2026-12-23.md).
The second command refits the pedal model and three simpler models from the fixture.
The third imports a Watt-Studio recording and a matching device log, writes
`reference.csv` and `reference.targets.csv` and refits.
Use `--reference` and `--profile` together when replaying a different saved fit.

The importer matches SmartTest power and FTMS cadence against the device status
log. It leaves Assioma and SmartTest on the same recording clock. It preserves
missing watts and interpolates only one or two bracketed missing cadence reports.
The report separates meter agreement, predicted pedal power at recorded motor
positions, and the controller replay. The five-second split describes these
recorded ERG targets. The standard workout grade still uses its own three-second
allowance.

The replay starts homed with the supplied sparse table. It holds position while
the rider pedals before the first FTMS target. It sends the logged targets and
synthetic CSC crank events from the recorded cadence. Only the controller
moves the simulated motor. Simulated pedal power is scored independently and
never sent to firmware. The default CSC rate is an assumption. Use
`--cadence-period 0.5` or `--cadence-period 1` to try 2 Hz or 1 Hz.
The `controller_replay` section reports the error between firmware and
modeled pedals. `modeled_pedal_peaks_first_5s_by_target` groups upward
steps with a full five-second window. Each entry includes the mean and
worst independent pedal peaks and what firmware saw at the worst peak.
For steps lasting at least ten seconds, `following_5s` records the mean,
minimum and mean absolute error during seconds five through ten. This
helps catch a lower peak that leaves a rider below target for too long.
`full_efforts` gives each complete effort equal weight, including the initial
approach to target. `lowest_mean_w` is the lowest of those effort averages.

Saved-table replays and workouts with either table option use the production
`SS2KStepper` planner and logical step conversion. The host replaces the RTOS
and pulse peripheral. It services the queue every 4 ms. A shorter target
issued at speed still takes time to brake and can require a reversal. Each
20 ms replay tick samples both positions, processes the firmware inputs and
then applies that interval's pulses to the bike. `motor_travel_steps` counts
travel in both directions in logical units, including movement between reports.
The `motor_model` field identifies the planner in use. Empty-table comparisons
retain the earlier `component` model and report no pulse total. Neither model
measures physical slip, radio timing or task scheduling on a device.

### Test the December 27 ride without refitting

```sh
python -m scripts.erg_sim table-ride --holdout --cadence-period 1 --output test/output/table_ride_20261227
python -m scripts.erg_sim table-ride --holdout --cadence-period 1 --cadence-phase 0.30 --output test/output/table_ride_300ms
python -m scripts.erg_sim.pedals --holdout --output test/output/pedals_20261227
```

Both tools accept `--holdout` to score the [independent recording](../../docs/validation/table-power-2026-12-27.md)
in full. They use the same sparse table. The bike model stays fixed at the
December 23 fit. The replay starts at the new ride's first motor position.
`--cadence-phase` shifts the first simulated CSC packet in seconds. The
simulator rounds acquisition forward to the next tick, so 0.25 s runs at
0.26 s. At 1 Hz, offsets of 0.00 through 0.98 in steps of 0.02 cover every
distinct tick. They leave the recording, target times and rider cadence unchanged.

To test another recording, supply `--holdout --log ride.txt --csv recording.csv`
to `table-ride`. This writes a numeric reference and targets without fitting.
For the separate estimator test, supply `--holdout --reference path/to/reference.csv`
and either `--log ride.txt` or the adjacent `reference.device.csv`.
The default fit still requires continuous SmartTest channels. Holdout mode
aligns complete SmartTest pairs, preserves missing watts, and allows up to
three missing crank samples between observations. It leaves motor and heat
blank across log intervals longer than three seconds. Both bike models
exclude these gaps and the following five seconds from scoring at recorded positions.
It needs observed start and end positions and accepts at most ten consecutive
missing motor seconds.

### Replay the December 28 ride with power meter pedals

```sh
python -m scripts.erg_sim meter-ride
python -m scripts.erg_sim meter-ride --phases 0 .1 .2 .3 .4 .5 .6 .7 .8 .9 --output test/output/meter_phases
python -m scripts.erg_sim meter-ride --noise-seed 27 --output test/output/meter_noise
```

The [measured pedal ride](../../docs/validation/meter-power-2026-12-28.md)
uses one Cycling Power Measurement per second. Each packet carries watts,
cumulative crank revolutions and last crank event time. A delayed packet
retains all three fields. The separate CSC channel stays off. Cadence in
`trace.csv` is the rider input, while `firmware_cadence_rpm` comes from the
production crank decoder. Compare delivered `power_w` with `firmware_power_w`.
Only delivery ticks produce rows. The `cadence` packet count refers to CSC.

The bike profile and starting table come from December 23. The controller
learns from the simulated meter, starting with the pedaling lead-in.
The December 28 export scores the final table only. The default replay
disables meter noise. Supply `--noise-seed` to use the profile's correlated
noise. Each `--phases` value shifts the first CPS packet by that many seconds,
rounded forward to a 20 ms tick. The default is zero. Only this phase compares
individual samples directly to the recorder's whole seconds.
Use `--firmware-root path/to/checkout` to compile a different controller
against the same virtual motor, packet adapter and bike. The report groups
the first five seconds, next five seconds and full effort for rises of at
least 100 W outside the cadence test. Keep each revision's output separate.

Find `validation.json` and the `replay_0`, `replay_1`, … directories under
`test/output/meter_ride/` or the chosen output directory. To import a matching
Watt-Studio recording, pass `--log ride.txt --csv ride.csv --table before.ptab`.
Optionally supply `--after-table after.ptab` and `--cadence-test START END` in
elapsed seconds. The importer accepts a single Assioma or numbered Power
ANT+ pair and SmartTest DirCon channels. It preserves missing watts and
fills at most two bracketed seconds of crank cadence. The import writes
`reference.csv`, `reference.targets.csv` and `reference.device.csv`.

For a fixed-table estimate at the recorded motor positions, use
`python -m scripts.erg_sim.pedals --meter`. In this recording the `reported`
series is measured power. Use `--table scripts/erg_sim/profiles/tables/peloton_20261228.ptab`
with any of the three estimator recordings to assess the learned grid.

### Run other workouts with the saved table

```sh
python -m scripts.erg_sim run --profile scripts/erg_sim/profiles/peloton_20261223.json --power-table scripts/erg_sim/profiles/tables/peloton_20261223.ptab --sensitivity 3 --output test/output/table_random_attacks
python -m scripts.erg_sim run --profile scripts/erg_sim/profiles/peloton_20261223.json --meter-table scripts/erg_sim/profiles/tables/peloton_20261223.ptab --sensitivity 3 --output test/output/meter_random_attacks
```

`--power-table` requires a homed profile with matching travel and grid.
The file is a companion-app CSV export. Each position retains its original
watt column, including exports with 38 labels over uniform 30-value rows.
Empty positions remain unknown. Each filled cell receives the firmware's
row-import weight because the CSV omits confidence counts. The final RAM
snapshot must match this input. In `trace.csv`, `power_w` is the simulated
pedal reading and `firmware_power_w` is the table estimate. Both are graded.
Use `import-ptab` below only to derive a bike curve from a table. Doing that
with the same table used for feedback would make the validation circular.

`--meter-table` loads the same grid with pTab4Pwr disabled. The simulated
power meter supplies watts over CPS and cadence arrives over CSC. ERG can
learn from those readings and uses the forecast only for table lookups.
The CLI grades the delivered 1 Hz watts. The full trace keeps the continuous
bike output in `power_w` and the most recent packet in
`latest_delivered_sensor_power_w`. Both options require homed travel.

### Test the 1 Hz pedal estimator

Run `python -m scripts.erg_sim.pedals` to score the firmware's C++ estimator
on the device's own cadence and live brake position. This replays the original
device snapshots without a simulated rider or motor. Use `--log ride.txt` to
regenerate `snapshots.csv` from the matching December device log. Output goes
to `test/output/predicted_pedals/` and includes `trace.csv` and `validation.json`.
See the [results and assumptions](../../docs/validation/table-power-2026-12-23.md#can-the-esp32-estimate-pedal-power-at-1-hz).

With pTab4Pwr, the estimate drives both reported power and ERG feedback.
The predictor consumes the unsmoothed table lookup and timestamped cadence.
Live brake position updates the estimate between cadence reports without
counting an acceleration twice. The standalone replay has one brake sample
per snapshot. In firmware the brake filter uses elapsed motor sample time.
Source, table and homing changes clear prediction history. A connected FTMS
bike, active Peloton serial power or manual simulation bypasses prediction.
Wired resistance can still protect the motor when standalone pedals provide
power. The existing heat model and table learning never use predicted watts.

## Other bikes, unhomed sessions, and travel limits

Many riders never calibrate. Unhomed firmware gets none of the table-driven ERG
paths (seeks, cadence compensation, table corrections and trust all require
`homed`), never loads or saves its table, boots at the Unlimited start-gear
coordinate (`8 x shiftStep`) wherever the knob physically is, and has no travel
limits (+/-200,000,000 steps) until `setStepperMinMax()` derives them from the
learned table at `minWatts`/`maxWatts` (90 RPM). The simulator models this:

```sh
python -m scripts.erg_sim run --profile scripts/erg_sim/profiles/bowflex_c6.json --homing unhomed --start-position min
python -m scripts.erg_sim run --workout scripts/erg_sim/workouts/Edge_Cases.json --homing unhomed --floor-watts 40
python -m scripts.erg_sim matrix --jobs 8                     # every profile x homed/unhomed x starts x floors
python -m scripts.erg_sim matrix --workout scripts/erg_sim/workouts/Edge_Cases.json --plot
```

- `--homing unhomed` runs the production unhomed path. `--start-position` sets the
  physical start (`profile`, `min`, `max`, `mid` or steps); unhomed firmware still
  boots at `8 x --shift-step` unless `--firmware-position` is given.
- `--min-watts`/`--max-watts` are the user brake-watt settings (firmware defaults
  50/1000). They only affect unhomed sessions, where they bound travel.
- Pulses past a physical stop are lost by the bike but still counted by the
  firmware, as with a skipping motor. `trace.csv` adds `min_step`, `max_step` and
  exact `lost_pulses`; the report, the score's `travel` key and the fourth
  diagnostics panel show stop contact, lost pulses and when limits were learned,
  all on the physical axis.
- `--floor-watts` sets minimum-resistance power at 80 RPM (scaled by cadence^1.5).
  Learned tables extrapolate 0 W at the minimum stop, which no real bike makes; a
  floor makes low targets unreachable, which is what drives the knob into a stop.
- `workouts/Edge_Cases.json` combines targets below the floor, 650 W efforts at
  60 RPM, and a pedaling stop. Random Attacks never asks for unreachable power.

**Bike profiles from power tables.** `bowflex_c6`, `peloton` and `yesoul_gm1` are
imported from learned table CSV exports in `profiles/tables/`:

```sh
python -m scripts.erg_sim import-ptab scripts/erg_sim/profiles/tables/bowflex_c6.ptab --name bowflex_c6
```

Rows are inverted into a watts(position, cadence) surface. Stored positions are
multiplied by `TABLE_DIVISOR`; the physical maximum is the `HMax` metadata, except
that an `HMax` equal to the stored clamp value is read as stored units (the Yesoul
export: 4,375 -> 43,750 steps). Clamp tails (positions creeping less than a quarter
of the row's median column spacing) are dropped and the last credible slope
continues. Rows are bounded against the 80 RPM row with cadence exponents 1–2.5,
because extrapolated high-watt cells can otherwise claim 4x power for 25% more
RPM. Dynamics (lag, delay, noise) come from the fitted ride profile. The CSV has
no reading weights, so measured and extrapolated cells are indistinguishable:
these profiles are plausible bike shapes for robustness comparisons, not
identified plants. All three tables were learned with a power meter. The Bowflex
and Peloton rides cover nearly the full resistance range; the Yesoul ride stops
well short of maximum resistance, so its high-resistance region and maximum-stop
behavior come from firmware extrapolation and are the least reliable. The Peloton
profile models a Peloton without resistance
feedback (power meter or cadence sensor only), which uses StallGuard calibration
when homed and min/max-watt limits when not. Peloton setups with a Grupetto or
aux-serial resistance feed take the separate FTMS-homing and resistance-limit paths
instead, which this simulator does not model.

## Output and grading

CLI output goes to `test/output/erg_sim/`. The unittest always runs the complete
ZWO and writes `test/output/erg_regression/`:

- `response.png` / `response.svg`: dark workout chart with FTP-zone segment
  fills, cyan power, green cadence, dashed cadence callouts, separate W/RPM axes,
  and summary scores.
- `power_table.png` / `power_table.svg`: power versus motor-position curves,
  colored by cadence row, with table growth underneath. Dots show stored entries;
  lines join each row's entries without extrapolating outside its learned range.
  Missing entries remain missing in the exported data.
- `learned.ptab`: final controller RAM table exported in the firmware's binary
  format: LE int32 version/quality, one-byte homed flag, row-major int16 position
  and int8 reading weight. Positions retain `TABLE_DIVISOR` scaling. This simulator
  has no FTMS calibration trailer. The table comes from production learning
  or a supplied saved-table export. This exports the
  final snapshot even though LittleFS persistence is stubbed.
- `power_table.json` / `power_table.csv`: table dimensions, coordinates and raw
  entries, including empty cells. Reading weight 1 is inferred/low confidence;
  2+ is a supported entry. The graph is decoded from `learned.ptab`.
- `cadence_plan.json` / `cadence.csv`: resolved interval callouts and actual
  cadence. The plan fingerprint is included in the score metadata.
- `diagnostics.png`: power/target, signed error, and cadence in separate panels.
- `report.md` and `score.json`: quantitative grades and execution metadata.
- `trace.csv`: sensor-report samples, requested/effective target, physical and
  commanded positions, learned table cells, and seek state.
- `firmware.log`: real controller and learning diagnostics.

Grades include maximum absolute error, separate overshoot/undershoot, mean
absolute error, RMS error, bias, time-weighted 95th/99th percentiles, and strict
deviations **over 10, 20, 30, 50, and 100 W**. Each threshold reports:

- Number of sensor samples over the threshold (normally one per second).
- Number of distinct contiguous episodes.
- Total duration, percentage of scored time, and longest episode.

The report's headline grades and chart score cards allow **3 seconds to settle at
the start of each interval**, including workout start and ramp starts. Reports
at exactly interval start + 3 seconds count. The allowance follows workout
segment boundaries, so individual ramp watt updates do not restart it. Max,
MAE, percentiles and every threshold column use the same eligible reports.
Held durations stop at the next interval, excluded gaps split episodes, and
percentages use scored time. Coverage and excluded samples/seconds are explicit;
workouts with no eligible reports show unavailable metrics instead of zero error.

A second full-workout section retains every report, including transitions.
`score.json` keeps these unfiltered metrics at the original `score` keys and
adds the headline metrics under `score.after_interval_grace`. Existing regression
limits continue checking the unfiltered score. The power/error curves retain all
samples. This reporting allowance does not change the controller or simulation.

Requested workout watts are the reference even if firmware clamps the target. An additional
steady score covers constant segments after their first 15 seconds. For each
target jump of at least 20 W, the report measures time until power remains within
20 W for five seconds; `null` means it did not settle before the next segment.
Large instantaneous errors at target jumps are expected with delayed feedback.

The regression uses explicit broad budgets (max 300 W, p95 45 W, MAE 18 W and
threshold duration budgets). These detect deterioration; they are **not** a
claim that the current ERG tuning is optimal. Improvements remain passing. Use
multiple seeds and lag scales before selecting new tuning.

## The thin connection

The Python bike receives only **signed emitted motor steps**. The native bridge
receives only **power/cadence reports and normalized opposing motor load**, plus
the simulation clock and the workout's normal target commands. It never receives
the bike's resistance curve, true physical position, or predicted target position.
Additional positions/counters flow out for diagnostics, not control.

The native adapter compiles complete production `ERG_Mode.cpp`, production
`PowerTable::processPowerValue/newEntry`, `PowerBuffer`, `PTHelpers`, travel-limit
logic, `SS2K::moveStepper`, and `_findEndStop`/StallGuard baseline logic. Only the
peripherals, persistence, network services, and pulse generation are substituted.
Pulse generation uses `STEPPER_ACCELERATION` (16,000 logical steps/s²), configured speed, and a 1 ms
integrator. The motor counter counts pulses even at a physical endstop, so the
firmware must detect load rather than read a hidden position sensor.

The standard workout starts homed with assumed bounds 0–24,482 steps and an empty
power table. Production learning runs throughout. Separate endstop tests execute
the production search in both directions; this is not a test of full `goHome`,
thermal protection, FTMS calibration, BLE delivery, or ESP32 scheduling.
The SG adapter maps dimensionless load to a synthetic SG result; it is not a
calibrated torque-in-Nm or TMC electrical model. Filesystem writes are stubbed.

The default September bike uses the following model.

1. Motor pulses move the physical resistance position, with optional backlash
   and physical stops.
2. A monotonic position curve gives watts at 80 RPM; cadence scales it by a fitted
   exponent (1.761 for this ride). Workout target watts never enter this equation.
3. A first-order response (0.775 s) and transport delay (1.117 s) represent the
   combined bike/power-estimator lag. Reports arrive at 1 Hz.
4. Correlated stationary variation uses an 8.10 W robust scale and 1.51 s
   correlation time estimated from the training portion. It includes model error
   and rider effects; it is not an isolated power-meter noise measurement.

## Repeatable cadence scenario

The default `planned` rider uses `workouts/Random_Attacks.cadence.json`. All 40
expanded intervals have explicit cadence callouts. The original 22 intervals retain
their powers, durations, and callouts; two blocks add 810 seconds of small steps:

- Warmup gradually builds from 60 to 90 RPM.
- Three fast-pedaling drills target 110 RPM, with recovery callouts around 85–95 RPM.
- Tempo/recovery callouts are around 80–90 RPM; attacks target 95–105 RPM.
- Building intervals increase cadence gradually, usually by 5–10 RPM over several
  minutes. Cooldown falls from 85 to 60 RPM.
- Within a constant callout, smooth drift is only 2.4 RPM peak to peak over two
  minutes. Sag and gradual callout changes are added separately.
- Intervals with nonzero `sag_rpm` begin sagging after 45 seconds, lose the configured
  RPM over 45 seconds, then regain the target over 10 seconds. The current plan
  includes values up to 10 RPM; validation accepts 0–30 RPM. A 35-second hold follows
  before the next sag. These are explicit scenario assumptions, not new fitted
  physiological measurements.
- After the first hard attack, nine 45-second holds use a 200 W base at 90 RPM:
  200, 210, 200, 230, 200, 220, 200, 240, 200 W at FTP 305.
- Before cooldown, nine 45-second holds use a 300 W base at 85 RPM:
  300, 260, 300, 280, 300, 270, 300, 290, 300 W at FTP 305.
- These add sixteen transitions: four each of magnitude 10, 20, 30, and 40 W,
  including both directions. Cadence callouts stay constant within each block,
  with the existing smooth drift and no added sag, so cadence changes do not mask
  the small target changes. ZWO powers scale with FTP; the stated watt differences
  apply at FTP 305. Each block begins with a separate 45-second baseline hold.

The small-step expansion changes the scenario baseline. Compare controller
settings on the same expanded workout and cadence fingerprint; its lower overall
MAE cannot be treated as an improvement over the shorter original workout.
The standard transition grade uses a 20 W minimum jump and a +/-20 W window,
so it does not score the 10 W steps. For small-step tuning, also inspect first-ten-
second MAE and time within +/-10 W for five consecutive reports, including all
sixteen added steps. Keep the existing overall grading limits unchanged.

The September 28 independent ride supported retaining the current delayed power
response model. Its roughly one-second status logs do not expose fresh-sample
timestamps well enough to distinguish new equal readings from held readings or
identify transport jitter separately from power-estimator lag. No new delay,
dropout, backlash, or noise parameters were fitted from that ride. The observed
app reconnect/SIM-mode switch is outside the bike physics model. Use the existing
`--lag-scale` and `--seed` options for robustness comparisons.

Cadence transitions begin when the interval changes and are limited to 1.5 RPM/s
up and 2 RPM/s down, with a smooth arrival. Every callout, drift, and sag depends
only on workout time. **Actual ERG response cannot change this cadence trace**,
so controller comparisons receive identical rider inputs. Seeds still control
the bike's stationary power variation. The regression verifies cadence invariance
across ERG sensitivities and wall-clock speed multipliers.

Edit the sidecar to change callouts; its canonical fingerprint is saved with each
run. A newline-normalized workout hash and segment-duration checks prevent
silently applying these callouts to a different workout. Compare scores only
under matching cadence plans, FTP, bike parameters and seeds. Switching from the
old stochastic rider to this plan establishes a **new scenario baseline**, not
evidence that firmware improved.

Other workouts honor structured cadence recommendations, otherwise a modest
intensity-based cadence schedule is generated. Descriptive text is not executed.
`--rider-mode stochastic` retains the original fitted cadence distribution
(89 RPM median, 7.94 RPM variation), seeded wander, fatigue and load-driven droop.
`--cadence` and `--variation` apply only to that stochastic mode. Reference
validation continues using recorded cadence rather than either synthetic rider.

## September reference fitting and reproduction

```sh
python -m scripts.erg_sim fit --log "ride-log.txt" --fit "activity.fit"
python -m scripts.erg_sim validate
```

The importer reads status and FTMS targets from the supplied log and decodes FIT
records with `fitdecode`. It aligns the clocks using shared power/cadence. Both
files in this recording are approximately **1 Hz**: 3,899 log samples and 3,955
FIT samples. Alignment power correlation is 0.997. The committed derived CSV
contains relative seconds, power, cadence, positions and targets only; it excludes
GPS, HR, identity, and wall-clock timestamps. Original file hashes are in the
profile. The original FIT/log stay outside tracked source.

Fit parameters use only the first 65% chronologically; the last 35% remains
held out. The effective power response is fitted without using workout targets.
The held-out mean absolute prediction error is **11.21 W**, p95 **31.28 W**, RMS
**15.95 W**. An independently fitted zero-lag model has RMS **23.31 W**. `fit.png`
overlays observed and predicted power with the training boundary marked.

`validate` additionally closes the loop on the first uninterrupted recorded ERG
section (about 33.6 minutes), feeding its recorded cadence and reconstructed
targets into the simulator. All power is then generated by the bike, and all
motor decisions come from current production C++. `validation.json` scores
power reproduction and position difference; `comparison.png` overlays both.
This tests a different claim from replaying recorded positions through the plant.

The original firmware commit, saved power table, and complete settings snapshot
are unavailable, so exact historical commands cannot be guaranteed. One ride is
also insufficient to uniquely identify sensor delay versus flywheel dynamics,
backlash, temperature effects, or arbitrary rider behavior. The model's measured
training envelope is about 6,292–18,881 steps and 56–114 RPM; behavior beyond it
is extrapolation. An independent ride is the next useful validation, rather than
adjusting the model until the entire supplied recording appears perfect.

Supported inputs are FTP-relative `.zwo` blocks (`Warmup`, `Cooldown`, `Ramp`,
`SteadyState`, `IntervalsT`), absolute-watt `.erg` time/power points, or JSON:

```json
{"segments": [
  {"duration_s": 60, "watts": 155, "cadence_rpm": 90},
  {"duration_s": 30, "watts": 335},
  {"duration_s": 60, "watts": 170, "end_watts": 100}
]}
```

ZWO powers are converted to the nearest integer watt. ERG timestamps are minutes
and adjacent points interpolate linearly; duplicate timestamps encode steps.
Unsupported blocks such as free ride fail explicitly rather than inventing an
ERG target. The supplied workout is retained unchanged with its original author
metadata.
