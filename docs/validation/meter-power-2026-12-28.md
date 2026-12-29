# December 28 Peloton ride with power meter pedals

The rider repeated the [December 27 workout](table-power-2026-12-27.md)
with the pedals paired directly to SmartSpin2k running `48b2ab8a`. The rider
rated both the ride and the deliberate low-to-high cadence test as good.
Measured pedal watts drove ERG and reporting. Prediction affected the
resistance lookup. The controller loaded the saved table after homing and
continued learning.

## Recorded power

The independent ANT+ recording and the SmartSpin2k DirCon recording sample
the **same pedals**. Their timing and averaging differ. Across 2,265 paired
ERG seconds, SmartSpin2k averaged 0.05 W higher, with a 5.48 W mean absolute
difference. This checks the reporting path. It cannot establish the meter's
absolute accuracy.

The following means use available ANT+ samples at least five seconds after
each target write. Both days include ten 30-second efforts at 315 W, ten
at 325 W and a five-minute hold at 330 W.

| Target | Dec 27 table control | Dec 28 pedal control | Dec 28 samples | Dec 28 mean RPM |
| --- | ---: | ---: | ---: | ---: |
| 150 W | 145.62 W | 152.10 W | 623 | 87.6 |
| 315 W | 315.41 W | 310.84 W | 239 | 97.1 |
| 325 W | 331.36 W | 321.05 W | 234 | 82.2 |
| 330 W | 340.47 W | 329.37 W | 275 | 97.5 |

Cadence on the 330 W hold averaged 98.0 RPM the previous day. The new
hold averaged 328.56 W from seconds 5–150 and 330.21 W over the final
150 seconds. Cadence during the 325 W efforts fell from 94.2 to 82.2 RPM
between rides. The changed rider input, firmware and power source limit
what a day-to-day comparison can attribute to the forecast.

## The cadence test

For separate scoring, the test spans 315 W efforts 6–8 and their recoveries,
from 1,028.390 to 1,208.331 seconds. These are analysis boundaries. The
controller receives the entire section. The highest power occurred while
accelerating. The highest cadence, 141 RPM in the log, came about a minute later.

| Time from the seventh 315 W command | Observation |
| ---: | --- |
| 0.00 s | The target rose from 150 to 315 W at 77 RPM. The motor started at 13,042 steps. |
| 0.80 s | Still at 77 RPM, the controller increased the requested position to 16,664. |
| 1.83 s | At 81 RPM it reduced the command to 15,304. |
| 2.85 s | Power crossed the high-side limit. The controller ended the table seek and requested about 13,613 steps. |
| 3.13 s | The status sample showed 702 W at 107 RPM. The motor was already back at 14,882 steps. |
| 9.19 s | The first status sample back within 15 W of target showed 327 W at 120 RPM. |

The 6.06 s return time measures the first crossing. Power fluctuated afterward.
The recorder's highest one-second ANT+ reading was **586.5 W at 18:12**.
It reached the same band eight seconds later. Comparing a single device
sample to a one-second average would exaggerate the model error.

A different interval at 24:08 showed the cost of braking early. A change
from 88 to 89 RPM and back moved the requested position from 14,858 to
14,015 and back. Cadence subsequently fell to 68 RPM. The first ANT+
sample within 15 W of the 325 W target arrived 14.6 s into the effort.
Suppressing the reserve on a lone RPM tick improved a synthetic jitter case
but increased the worst peak from 429 to 499 W in five delayed accelerations
to 355 W with a 600 ms packet offset. The firmware retains the earlier rule.

## Validating the model

At the recorded motor positions, the [December 23 bike model](../../scripts/erg_sim/profiles/peloton_20261223.json)
scored **6.87 W mean absolute error** on 2,396 samples at 40 RPM or above.
The separately fitted lag-only model scored 11.39 W. Both fits stayed
fixed. The full model predicted 551.6 W in the 586.5 W recorder bin.

For closed-loop testing the bike starts at 9,600 steps. The rider follows
the recorded crank cadence. FTMS commands start at 119.534 s and ERG ends
at 2,528.470 s. The simulated meter sends one CPS packet per second with
watts and crank events together. The bridge uses the production sensor
decoder, table learning, ERG and SS2KStepper planner. Sensitivity 3,
3,500 steps/s and a 20 ms tick are simulation assumptions. The log does
not resolve every notification, motor pulse or rider reaction.

| Mean absolute error from target | Real ANT+ | Replay, no added noise | Replay, fitted noise |
| --- | ---: | ---: | ---: |
| All ERG samples | 16.60 W | 14.09 W | 15.02 W |
| At least 5 s after each target | 9.50 W | 7.30 W | 8.39 W |
| Same, outside cadence test | 9.08 W | 6.69 W | 7.85 W |

The simulation columns show medians over ten packet offsets from 0.0 to
0.9 s. The noise column uses the profile's 4.30 W correlated noise with
seeds 2, 10, 27, 33 and 52 at each offset. Real-world variation remains
larger even with noise. The noiseless runs peaked at 556–622 W in the
cadence test and first returned within 15 W after 3–9 s. All 25,285 CPS
packets were processed. Firmware watts matched delivered watts throughout.

With zero offset and no added noise, modeled pedal watts differed from
the recording by 8.49 W on average in absolute terms over 2,266 ERG pairs.
Motor position differed by 127 logical steps and the firmware's flywheel
estimate by 0.26 °F on average. Both temperatures are computed estimates.

## What the forecast changed

Both `develop` (`bc16c88f`) and this PR ran the same cadence and workout at
all 50 distinct 20 ms offsets of a 1 Hz packet, with meter noise disabled.
The **simulated sprint peak fell at every offset**, from 626.32 to 581.60 W
on average. The maximum fell from 668 to 622 W. The first return within
15 W averaged 4.74 s with either controller.

For the 18 rises of at least 100 W outside the cadence test, each pair below
shows develop → PR in watts. Peaks cover the first five seconds. Each row
weights efforts equally, including the initial climb in the full mean.

| Target | Efforts per run | Mean peak | Worst peak | Mean in seconds 5–10 | Full mean |
| --- | ---: | ---: | ---: | ---: | ---: |
| 315 W | 7 | 332.9 → 321.0 | 361 → 361 | 312.8 → 309.1 | 303.9 → 301.9 |
| 325 W | 10 | 332.6 → 320.2 | 385 → 388 | 318.8 → 314.2 | 312.8 → 310.0 |
| 330 W | 1 | 396.8 → 345.3 | 416 → 361 | 324.3 → 310.6 | 329.3 → 328.6 |

Mean opening peaks fell in all three groups. The largest individual 325 W
peak rose by 3 W. Across these rises, seconds 5–10 averaged 9.40 W below
target with prediction and 4.60 W below on develop. Over the entire ERG
section, mean absolute target error rose from 13.45 to 13.88 W and motor
travel rose 1.35%. The rider's actual response to different resistance
commands is unknown. These comparisons hold cadence fixed between controllers.

Two follow-up experiments let the meter restore brake load while cadence
rose or limited the additional trend correction after a table seek. On
the ten noiseless packet timings, the best whole-ride improvement from
either approach was about 0.05 W of mean absolute target error. Neither
change is in the firmware.

## What the table learned

The [post-ride export](../../scripts/erg_sim/profiles/tables/peloton_20261228.ptab)
matches the last rounded fit for each of 43 cells in 424 logged updates.
Of the original 99 cells, 36 changed and all survived. Five were added at
60 RPM (90 and 120 W), 70 RPM (330 W) and 75 RPM (300 and 330 W).
No fit was logged between the start of the sprint and the end of the
following high-cadence effort.

Each simulation starts from the [earlier export](../../scripts/erg_sim/profiles/tables/peloton_20261223.ptab).
The export omits reading counts, so each populated cell receives the
firmware's import weight. The ten noiseless runs reproduced four or five
of the five newly populated cells and added one to three others. Across
the 36 revised cells, mean absolute distance to the final export fell from
108.06 steps before the ride to 35.83–46.67 steps after simulation.

The following separate check runs the C++ pedal estimator at the original
device snapshots while holding each export fixed. It grades precisely the
same available seconds for both tables. The first two rides test whether
learning transferred. December 28 contributed to the later grid.

| Snapshot replay | Paired seconds | Earlier table MAE | Later table MAE |
| --- | ---: | ---: | ---: |
| December 23 | 3,600 | 8.49 W | 8.06 W |
| December 27 | 2,243 | 9.57 W | 8.39 W |
| December 28 | 2,399 | 11.08 W | 9.67 W |
| December 27, 330 W after 5 s | 258 | 11.83 W | 7.11 W |

Repeating the [fixed-motion heat sensitivity check](table-power-2026-12-27.md)
on the estimated watts at 330 W reduced December 27 error from 11.83 to
7.65 W with the earlier table. With the later table the same substitution
raised it from 7.11 to 10.81 W. This approximation holds motion and heat
fixed and cannot isolate a physical coefficient. The firmware's thermal
correction stays unchanged.

## Reproduction

See the [simulator commands](../../scripts/erg_sim/README.md#replay-the-december-28-ride-with-power-meter-pedals).
To compare controllers, pass `--phases` the offsets 0.00, 0.02, …, 0.98
as space-separated numbers. Run once against this branch and again with
`--firmware-root path/to/bc16c88f` and a different `--output`. Compare
`rises_100w_outside_test` and `cadence_test` for each corresponding replay.

For the snapshot comparison run `python -m scripts.erg_sim.pedals` with
no recording flag, `--holdout` or `--meter`. Repeat each with
`--table scripts/erg_sim/profiles/tables/peloton_20261228.ptab` and separate
output directories. Read `scores.whole_ride.predicted` in each report.

Clock alignment uses only the shared SmartSpin2k channels (2,555 pairs,
0.99834 power correlation, recorder start at device uptime 60.843 s).
The 2,595 one-second rows retain 168 missing ANT+ watts, 65 missing crank
values, one missing DirCon watt and 40 missing DirCon cadence readings.
Only short bracketed crank gaps are filled on load. The longest gap between
device snapshots in the recording was 2.407 s. Separate files preserve
device snapshots and the FTMS timeline, including all 82 positive targets.
