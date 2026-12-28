# December 27 Peloton ride with the December 23 power table

The [December 23 bike model](../../scripts/erg_sim/profiles/peloton_20261223.json)
predicted the second ride's Assioma readings to **5.69 W mean absolute
error** at the recorded motor positions. The simpler model with only a brake
curve and lag scored 8.95 W on the same 2,248 samples. Neither model was
refitted. This tests a different workout on the same bike and table.

## What the rider recorded

The bike ran develop with pTab4Pwr. SmartTest reported table power, and
Assioma recorded pedal power independently. All 444 device status summaries
showed a cadence sensor and no connected power meter. The ride included ten
30-second efforts each at 315 W and 325 W, then five minutes at 330 W.

| Paired seconds | Samples | SmartTest minus Assioma | Mean absolute error |
| --- | ---: | ---: | ---: |
| Entire recording | 2,249 | −2.00 W | 10.67 W |
| First 5 s at each ERG target | 357 | −7.25 W | 24.73 W |
| ERG after 5 s | 1,772 | −1.02 W | 8.15 W |

The **highest pedal reading** was 411 W at **30:59**, 3.76 seconds into
the last 150 → 325 W rise. SmartTest read 316.5 W. Assioma cadence rose
from 90 to 100.3 RPM in four seconds. The frozen bike model predicted
379 W there. It still missed 32 W of this peak.

The **largest disagreement** came on a drop at **16:27**, 1.74 seconds
after the 315 → 150 W command. SmartTest read 189 W and Assioma still
read 318 W. Both reported 98 RPM. The two device snapshots bracketing
that second both show 11,469 steps. Assioma fell to 205 W and then 119 W
over the next two seconds. The data cannot separate mechanical response
from report timing at this resolution.

### Sustained power

These are means over paired seconds after the first five seconds of each
target. The temperature is the firmware's flywheel estimate.

| Target | Samples | SmartTest | Assioma | Mean RPM | Estimated °F |
| --- | ---: | ---: | ---: | ---: | ---: |
| 150 W | 599 | 147.28 W | 145.62 W | 87.9 | 119.7 |
| 315 W | 229 | 316.42 W | 315.41 W | 95.4 | 117.3 |
| 325 W | 224 | 324.55 W | 331.36 W | 94.2 | 127.1 |
| 330 W | 258 | 329.52 W | 340.47 W | 98.0 | 139.3 |

SmartTest averaged low in eight of the ten 325 W efforts. On the 330 W hold,
the difference grew from −5.68 W in seconds 5–150 to −16.31 W in the last
150 seconds. A steady cadence and position filter (at most 1 RPM and under
30 steps of change in the last second) still gave −10.96 W across 215 pairs.

As a sensitivity check, rescale each settled SmartTest reading by
`(1 + 0.004 × ΔT) / (1 + 0.00184127 × ΔT)`, where ΔT is the logged estimate
relative to 110 °F, in Celsius. Holding motion and estimated heat fixed,
this substitution lowered 330 W mean absolute error from 12.50 to 7.65 W.
It raised error at 150 and 315 W and at 135, 240 and 300 W on December 23.
The table, cadence and heat all vary with effort. These rides do not support
a global change to thermal compensation.

## What the microcontroller can estimate

The [snapshot replay](../../scripts/erg_sim/pedals.py) gives the C++ estimator
only the table, elapsed time, motor position and device cadence. It scores
the last available device report at each Assioma second, up to 1.5 seconds
old. This uses a different clock from Watt-Studio's one-second aggregates.
All columns in a row use the same available observations.

| Window | Samples | Logged watts MAE | Brake lag only | Predicted pedals |
| --- | ---: | ---: | ---: | ---: |
| Entire recording | 2,243 | 10.09 W | 9.97 W | 9.57 W |
| First 5 s at each target | 357 | 20.81 W | 18.82 W | 18.28 W |
| First 5 s at 315 W | 46 | 35.25 W | 27.79 W | 25.12 W |
| First 5 s at 325 W | 48 | 35.41 W | 31.37 W | 26.62 W |
| ERG after 5 s | 1,776 | 8.30 W | 8.51 W | 8.12 W |

At 30:59 the last device reading was 313 W and the snapshot estimator
gave 337 W. This replay holds motor motion fixed. Live firmware can also
observe motor movement between cadence packets.

## What changes if the controller moves the motor

The [replay](../../scripts/erg_sim/README.md#test-the-december-27-ride-without-refitting)
compares develop (`bc16c88f`) and the pedal forecast (`c74b29e2`). Both
start at 9,600 steps with the [same sparse table](../../scripts/erg_sim/profiles/tables/peloton_20261223.ptab),
sensitivity 3 and no added meter noise. Firmware receives FTMS targets and
synthetic CSC packets from the same crank trace. The simulated bike computes
pedal power separately as the motor moves. The rider's cadence is fixed
across runs, so this cannot predict how a rider would react to a lighter load.

All entries below are **simulated watts**, develop → forecast, at 1 Hz
with the first packet at zero. Each column covers ten rising efforts.

| Pedal measurement | 315 W target | 325 W target |
| --- | ---: | ---: |
| Mean peak in first 5 s | 353.4 → 325.5 | 374.9 → 326.6 |
| Highest peak in first 5 s | 381 → 358 | 429 → 357 |
| Mean in seconds 5–10 | 331.2 → 303.7 | 337.8 → 318.0 |
| Full 30 s mean | 312.0 → 301.6 | 327.6 → 317.9 |

Across the ERG section, mean absolute error against target fell from
14.34 to 13.52 W. The tradeoff is lower work during the short efforts.
Two 315 W efforts and five 325 W efforts stayed below target throughout
the first five seconds. Motor travel sampled once per second rose 4.7%.
Tests cover the peak, recovery and whole effort together.

The packet phase matters. With simulated 1 Hz packets starting at 0, 250,
500 and 750 ms, the worst 325 W peaks were 429, 404, 420 and 429 W on
develop and 357, 399, 386 and 397 W with the forecast. Mean peaks fell
at both targets at every phase. The recording does not identify the actual
packet phase. A ride on the new firmware is needed to verify the change.

## Data and timing

The [one-second samples](../../test/data/table_power_20261227.csv),
[FTMS events](../../test/data/table_power_20261227.targets.csv) and
[device snapshots](../../test/data/table_power_20261227.device.csv) contain
relative times and numeric channels only. The import aligned SmartTest power
and FTMS cadence to the same device's log (2,536 shared observations, power
correlation 0.99959). It did not shift Assioma to optimize agreement.

Of 2,565 seconds, 308 lacked pedal watts and 13 lacked SmartTest watts.
The 191 missing crank samples were bracketed by observations at most four
seconds apart. No missing watts were filled. A 10.08-second gap left motor
position unknown at seconds 155–164. The bike model bridges position only to
carry its state through the gap, excluding those ten seconds and five more
from both prediction scores. Its heat state starts at 72 °F while the first
logged estimate was 78.3 °F. The snapshot replay uses the original log
timestamps and the estimator's freshness and validity checks.
