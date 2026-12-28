# Peloton table power against Assioma pedals

SmartTest averaged **205.76 W** and the pedals **207.82 W** across 3,601 paired
seconds. The mean difference was **−2.05 W (−0.99%)**. Most of the ride was close.
The two exceptions were the first seconds of large changes and the 355 W repeats.

## Where the readings differed

Differences below are SmartTest minus Assioma. Mean absolute error (MAE) counts
both directions. Each available second has equal weight.

| Recorded window | Pairs | Mean difference | MAE | Within 20 W |
|---|---:|---:|---:|---:|
| Full recording | 3,601 | −2.05 W | 8.88 W | 91.6% |
| First 5 s at each ERG target | 422 | −9.39 W | 23.61 W | 64.7% |
| First 5 s of the 30 changes between 135 and 355 W | 146 | −23.25 W | 42.79 W | 32.2% |
| ERG after the first 5 s | 3,139 | −1.01 W | 6.92 W | 95.1% |

At **44:53**, 3.5 seconds into a 135 → 355 W change, the pedals showed
463 W and SmartTest 342 W. Cadence had risen from 82 to 105 RPM in four
seconds. Three seconds later the gap was only 2.5 W. In the opposite
direction, SmartTest was 106.5 W above the pedals at 46:51. A single gain
adjustment would miss this pattern.

| Ride time | Assioma RPM | SmartTest RPM | Assioma W | SmartTest W |
|---|---:|---:|---:|---:|
| 44:49 | 82 | 82.5 | 138 | 136 |
| 44:50 | 93 | 83 | 211 | 146 |
| 44:51 | 96.5 | 94 | 267 | 225.5 |
| 44:52 | 104 | 98.5 | 379.5 | 308.5 |
| 44:53 | 105 | 104.5 | 463 | 342 |
| 44:54 | 108.5 | 106 | 412.3 | 346 |
| 44:55 | 109 | 108.5 | 382 | 352 |
| 44:56 | 107.3 | 108 | 360 | 357.5 |

At 44:50 the two cadence reports differed by 10 RPM. By the peak they
agreed within half an RPM. The last one-second change at the pedals was
only 1 RPM. From the second before each 135 → 355 W step to the highest
Assioma cadence in its first five seconds, the four largest rises came
in efforts 9, 10, 12 and 13. These were also the four largest peak
under-readings in those windows. Acceleration, brake movement and the
timing of the reports all matter. This recording cannot separate their
contributions to a single 121 W difference.

The four targets with at least 100 paired seconds after the first five seconds
show where a persistent difference remains.

| Target | Pairs | SmartTest | Assioma | Mean difference | MAE |
|---|---:|---:|---:|---:|---:|
| 135 W | 1,001 | 133.29 W | 134.36 W | −1.06 W | 6.26 W |
| 240 W | 875 | 239.28 W | 240.34 W | −1.06 W | 5.45 W |
| 300 W | 213 | 303.08 W | 303.11 W | −0.03 W | 9.49 W |
| 355 W | 358 | 355.28 W | 366.27 W | −10.99 W | 12.79 W |

SmartTest averaged low on **all 15** of the 355 W efforts. Restricting the
comparison to changes of at most 1 RPM and less than 30 motor steps since
the previous second still gives −10.64 W over 224 pairs. Those efforts all
occurred with a warm flywheel estimate (119–134 °F). In successive groups
of five efforts the average difference grew from −8.0 to −11.7 to −13.3 W,
while average pedal cadence fell from 101.9 to 99.2 to 97.0 RPM.

The near-zero average at 300 W hides a change across the ride. Before the
355 W repeats, SmartTest averaged 2.8 W high at 95.8 RPM and an estimated
120.0 °F (118 pairs). Afterward it averaged 3.5 W low at 96.4 RPM and
134.8 °F (95 pairs). The 240 W readings stayed within 1.3 W on average
in both blocks. Load, cadence, table coverage and heat vary together here.
The ride supports a focused high-power check before changing any firmware
gain or temperature coefficient.

## Device log

- Homing found the minimum twice, seven logical steps apart. Firmware loaded a
  homed version 6 table directly. During the ride the log shows a CSC cadence
  sensor and no connected power meter. No reboot or disconnect was logged.
- Of 80 table seeks, 76 stabilized inside the predicted range and one outside.
  One returned to PID with unavailable feedback at 30:22. The next logged PID
  correction followed 40 ms later. Two returned to PID at the high-side power
  limit at 38:52 and 56:11.
- The firmware's flywheel estimate rose from 74 °F to a peak of 138.6 °F.
  This is a model output. The ride contains no independent disc thermometer.

## Reproducing the comparison

Run `python -m scripts.erg_sim table-ride` from the repository root. The
[simulator instructions](../../scripts/erg_sim/README.md#replay-the-december-23-peloton-table-ride)
cover installation, refitting, raw import and custom workouts. The command
writes `validation.json`, `table_ride.png`, the motor and power trace, packet
capture and final table under `test/output/table_ride/`.

The clock alignment uses SmartTest power and FTMS cadence against the same
device's status log (power correlation 0.9994, longest log interval 2.011 s).
The meter comparison keeps each original Watt-Studio second intact. Of 3,765
rows, 164 lack pedal power. They are excluded from paired scores. The crank
input interpolates 63 missing cadence values across short gaps. Grupetto,
heart rate, identifiers, absolute timestamps and free text are excluded.
The [numeric samples](../../test/data/table_power_20261223.csv) and
[individual FTMS events](../../test/data/table_power_20261223.targets.csv)
are separate so short commands survive the one-second sampling interval.

### Predicting pedal power at recorded motor positions

The [Peloton profile](../../scripts/erg_sim/profiles/peloton_20261223.json)
fits 2,358 pedal readings in the first 65% of the recording. Inputs are time,
motor position and crank cadence. The monotone brake curve uses a fitted
cadence exponent, lag and delay. The optional heat state follows the two
disc and hub decay rates with a 72 °F start and its own fitted coefficient.
Only brake load drives that state. A second term tracks signed changes in
rotational energy at the crank. Pedaling faster costs extra power and slowing
down releases stored energy.

Each comparison refits the brake curve and lag on the same training samples.
The last 35% supplies 1,243 paired observations for evaluation.

| Model | Held-out MAE |
|---|---:|
| Brake curve and lag | 9.66 W |
| Add heat only | 8.41 W |
| Add crank inertia only | 6.56 W |
| Include both | **5.77 W** |

The combined model reduced MAE by **40%** against the lag-only fit. It also
performed best with 50% and 75% chronological training splits. All splits use
one ride. The fitted inertia and heat coefficient describe effective response
on this bike. Positions beyond 9,012–16,363 steps and cadences beyond
66–108 RPM are extrapolations from the primary training range.

For a harder check, I ended training **before the first 355 W effort**.
Only two paired seconds had reached 15,000 steps by then. The fitter adds
a new slope at the high end only when at least ten paired training seconds
reach the midpoint of that interval. Otherwise it extends the previous
slope. Both models use this rule. Across the 431 paired seconds of all
15 unseen efforts, MAE was 10.92 W with heat and inertia and 15.13 W with
lag alone. The combined model's MAE was 26.24 W in the first five seconds
and 7.80 W afterward. Rapid changes remain harder to predict.

### Replaying the original controller

This section and the temperature experiment below record the original
component-model runs. The [forecast comparison](#pedal-estimates-and-erg-lookahead)
uses the production motor planner for both firmware versions.

The host loads the [supplied app export](../../scripts/erg_sim/profiles/tables/peloton_20261223.ptab)
once. It preserves 99 filled and 201 empty cells and uses the recorded
29,271-step maximum. The CSV omits confidence counts, so each filled position
gets the standard firmware row-import weight of four. The controller starts
at 9,012 steps with sensitivity 3 and speed 3,500 steps/s. These are replay
assumptions. The pedal model runs without added random noise.

The first 17.469 seconds establish crank motion. The controller receives all
92 logged targets at 20 ms simulation resolution, plus 14,959 synthetic CSC
notifications at nominal 4 Hz. It receives zero power packets. Only motor
pulses change bike position. The table must stay unchanged.

Across 3,722 seconds of ERG, firmware power reproduced SmartTest with **2.21 W
MAE**, and motor position differed by **44.7 steps** on average. Simulated
pedals reproduced Assioma with **5.77 W MAE** over 3,561 pairs. The replay
overstated the 355 W discrepancy (−14.70 W versus −10.99 W recorded).
Repeating at 2 Hz and 1 Hz gave 2.14 W and 2.35 W firmware MAE. The original
CSC arrival times, radio behavior, task scheduling and electrical motion
remain unmeasured.

The replay did not reproduce every seek exit. It logged one seek timeout
and missed the two high-side exits and the brief feedback loss. Separate
packet tests exercise those responses with an 85 → 105 RPM surge and a
four-second interruption in cadence packets. Those timings are synthetic.

### Can the ESP32 estimate pedal power at 1 Hz?

The [C++ estimator](../../include/PredictedPedals.h) needs the latest
cadence value and its timestamp, plus the existing temperature-corrected
table lookup at the current motor position, before smoothing. The initial
experiment below kept motor positions fixed to the log. The [closed-loop
comparison](#pedal-estimates-and-erg-lookahead) lets ERG move the motor.

Run `python -m scripts.erg_sim.pedals`. The [device snapshots](../../test/data/table_power_20261223.device.csv)
preserve integer RPM, position, resistance level and reported watts at
the original log times. The median interval is 1.007 s. Raw cadence
packet times are unknown. The test uses these timestamps as the available
1 Hz updates. Only elapsed time, position and cadence enter the C++ replay
after loading the supplied table. It reconstructs heat from a 72 °F start.
Assioma cadence, measured watts and target power never enter the estimator.

Each pedal reading is compared to the last available snapshot at or before
that second. An age limit of 1.5 s excludes one additional pair at 5:57.
This explains why the logged baseline below differs from the Watt-Studio
comparison above. At 44:53, for example, the latest snapshot was 866 ms old.
It reported 321 W, the prototype estimated 393 W and the pedals measured
463 W. Watt-Studio recorded 342 W from SmartTest in that second.

The last 35% uses the same chronological split as the simulator. The table
shows mean absolute error against Assioma in watts. The brake-only column
uses the same response filter with the acceleration contribution disabled.

| Window | Pairs | Logged SmartTest | Brake only | Predicted pedals | Using 0–100 level |
|---|---:|---:|---:|---:|---:|
| Whole ride | 3,600 | 9.04 | 8.85 | 8.49 | 9.28 |
| Last 35% | 1,243 | 10.32 | 9.99 | 9.43 | 10.30 |
| First 5 s of ERG steps in last 35% | 134 | 27.52 | 24.20 | 21.93 | 22.19 |
| Later ERG seconds in last 35% | 1,087 | 8.29 | 8.32 | 7.93 | 8.84 |

The prototype reduced first-five-second error on all 15 rises to 355 W
and 13 of 15 returns to 135 W. The remaining average difference after
five seconds at 355 W was −8.50 W. A constant cadence produces no sustained
inertia correction. The 0–100 comparison uses each level's midpoint on
this homed bike. All 645 consecutive snapshots with unchanged position
matched the firmware's truncated percentage. An independent resistance
sensor on another bike would need its own resistance-to-load calibration.

The brake estimate combines 3/8 of the live load with 5/8 of recent
filtered load. Each new cadence measurement contributes the signed change
in rotational energy divided by its elapsed time. A ±100 W input limit
and a 3/8 filter damp spikes. The effective inertia of 6 kg m² and filter
weights approximate fits on the first 65% using the device's integer RPM.
The simulator uses a different cadence stream and timing model. Neither
fit measures a physical flywheel constant. One ride cannot establish
transfer to another bike. A second ride logging packet timestamps and
both estimates alongside real pedals would test that assumption.

The original standalone Xtensa `-Os` probes measured 12 bytes of state, 32 bytes
of stack and 270 / 274 bytes of code and constants on ESP32 / ESP32-S3.
There are no allocations. The estimate of 100–200 cycles per fresh update
excludes the existing table lookup. Hardware timing remains unmeasured.

### Pedal estimates and ERG lookahead

With pTab4Pwr, the firmware now reports estimated pedal watts and uses those
same watts for ERG feedback. A separate power meter supplies its own watts
for both. In either case ERG can reduce the resistance lookup when cadence
is rising. A connected FTMS bike or active Peloton serial power bypasses
the estimator. A wired resistance signal alone does not disable it.

The estimate combines the live brake load with its recent history and the
signed change in rotational energy. The firmware updates brake lag at the
table publication rate. It counts crank acceleration only once per accepted
cadence timestamp and accumulates at least 500 ms between rate calculations.
An expired sample, a stop, a power-source change or a new table origin clears
the history. Only brake work drives the flywheel heat model.

The lookup projects the cadence increase over two seconds, capped at 6 RPM.
It subtracts positive inertia watts and converts the remaining torque back
to equivalent watts at the current cadence. A normal adjustment is limited to
one table column (30 W). For an increase over 88 W with evidence of acceleration,
ERG can leave up to a quarter of the increase for later reports during the
first two seconds. It takes the larger of the two reductions. The combined
limit is 44 W or one eighth of the target, whichever is smaller. Falling
cadence cannot trigger extra resistance through this forecast. The requested
watts, power safety limits, motor travel bounds and overall timeout still apply.

Run `python -m scripts.erg_sim table-ride --cadence-period 1` to test the
1 Hz case. The table below compares the merged baseline (`bc16c88f`) with
the new firmware using the same recorded cadence, target commands, table
and independently simulated pedals. Both runs use the production motor
planner with the [timed host queue](../../scripts/erg_sim/virtual_stepper.py).
Each peak is the highest one-second
pedal report in the first five seconds of a 135 → 355 W step. There are
15 such steps. The last column covers all 3,722 ERG seconds.

| CSC rate | Mean peak, W | Worst peak, W | Pedals vs target MAE, W |
|---|---:|---:|---:|
| 1 Hz | 430.5 → 375.6 | 525 → 445 | 12.67 → 11.53 |
| 2 Hz | 421.6 → 390.9 | 508 → 437 | 12.35 → 11.52 |
| 4 Hz | 418.4 → 387.1 | 480 → 432 | 12.22 → 11.35 |

At 1 Hz, the mean absolute difference between the firmware output and the
simulated pedals fell from 8.97 to 7.90 W overall and from 25.69 to 20.73 W
in the first five seconds of all target changes. The tradeoff is a brief
undershoot. Five to ten seconds into the 355 W efforts, simulated power
averaged 351 W and reached a low of 317 W. Mean absolute error in that
window fell from 25.2 to 12.3 W. Counting every pulse in both directions
shows 6.0% more motor travel at 1 Hz, including reversals between reports.

At **43:53**, cadence had climbed from 84 to 102 RPM in three seconds.
The new firmware saw 99 RPM and reported 323 W at the 445 W simulated
peak. Replaying the exact same motor pulses at 84 RPM from 43:50 produced
318 W at that instant. Faster rotation at the loaded brake contributed
about 82 W and acceleration contributed 44 W. The separately recorded
Assiomas read 454 W at 43:53. The largest recorded meter gap at **44:53**
was a different effort. At that second the baseline and revised simulations
produced 464 W and 395 W respectively. The original pedals read 463 W.

Holding cadence at 90, 95 or 100 RPM before and through that 355 W step
allowed ERG to choose its own position. In each case the motor reached
the first command and table power settled within 1 W of target. The
independent model settled near 371, 370 and 367 W respectively. A correct
position for a given table can still leave a steady calibration error.
The predictor does not change table calibration. The original ride informed
both models. The [December 27 replay](table-power-2026-12-27.md) checks
the same models on a second recording from develop.

The separate meter regression loads the same table and sends 1 Hz power
and cadence packets. Five synthetic 135 → 355 W transitions with increasing
cadence surges reduced the worst continuous simulated crank peak from
478 to 440 W. The largest delivered 1 Hz meter report during the same
seven-second windows fell from 467 to 417 W. The test checks recovery
and verifies that the incoming meter value remains the firmware measurement.

Xtensa `-Os` probes for both release boards put `ErgMode` at 392 bytes
(+16 once at boot), including 12 bytes of predictor state. The BLE client
stays at 440 bytes. There are no per-sample allocations. The observed
compiler stack frames for `runERG` and the seek handler changed by −16 and
+16 bytes respectively. The new helpers use 32-byte frames. Maximum stack
depth on the device remains unmeasured.
Budget roughly 100–300 extra cycles for fresh fixed-point calculations
and tens of cycles for a held sample, excluding locks and table searches.
A changed forecast can trigger an additional checked lookup at the cadence
update rate. CPU timing and motor motion still need measurement on hardware.

### Would changing temperature correction help?

I reran the same controller replay in isolated host builds, changing only
the `0.004f` coefficient in `FlywheelTemperature::powerFactor()`. The pedal
model, saved table, start, commands and cadence stayed fixed. This compares
**simulated pedal power against the requested target** after five seconds,
including all 3,281 simulated samples. Each column shows MAE in watts.

| Controller correction | All targets | 135 W | 240 W | 300 W | 355 W |
|---|---:|---:|---:|---:|---:|
| Current (0.004/°C) | 7.95 | 7.87 | 5.63 | 9.56 | 16.60 |
| Half (0.002/°C) | 7.34 | 8.16 | 5.60 | 9.54 | 11.53 |
| Off | 8.10 | 8.72 | 7.15 | 11.68 | 10.53 |

Half strength improved overall tracking by about 0.6 W in this simulation,
mostly at 355 W. Turning correction off hurt all three lower targets.
The simulator overstates the high-power gap and its fitted response comes
from the same ride. Firmware keeps its existing correction. A useful next
measurement would repeat the same 240 and 355 W efforts near 100 RPM both
early and late in a separate ride with the same table and pedals.
