"""Identify an effective bike transfer function, with chronological holdout."""

from dataclasses import asdict
import numpy as np

from .model import BikeConfig, CRANK_ENERGY, HEAT_MODES, ROOM_TO_REFERENCE_C


def metrics(actual, predicted):
    valid = np.isfinite(actual) & np.isfinite(predicted)
    a, p = np.asarray(actual)[valid], np.asarray(predicted)[valid]
    if not len(a):
        return {"samples": 0}
    e = p-a
    return {"samples": len(a), "mae_w": float(np.mean(np.abs(e))), "rmse_w": float(np.sqrt(np.mean(e*e))),
            "bias_w": float(np.mean(e)), "p95_absolute_error_w": float(np.percentile(np.abs(e), 95)),
            "within_20w_fraction": float(np.mean(np.abs(e) <= 20))}


def predict_reference(data, config, dt=.1, *, measured_start=True):
    """Vectorized replay of the knot model for fitting, without sensor noise."""
    from scipy.signal import lfilter
    grid = np.arange(0, data[-1, 0]+dt, dt)
    position = np.interp(grid, data[:, 0], data[:, 3])
    cadence = np.interp(grid, data[:, 0], data[:, 2])
    static = np.interp(position, config.position_knots, config.watts_at_80rpm) * (cadence/80)**config.cadence_exponent

    def smooth(values, tau, initial=0):
        rho = np.exp(-dt/tau) if tau > 0 else 0
        return lfilter([1-rho], [1, -rho], values, zi=[rho*initial])[0]

    if config.heat_coefficient_per_c:
        # The first sample sets the initial state. At tick i, Bike uses
        # heat accumulated through i-1 before integrating the new load.
        rise = sum(scale*smooth(static[1:], 1/rate) for scale, rate in HEAT_MODES)
        delta = ROOM_TO_REFERENCE_C + np.r_[0, 0, rise[:-1]]
        static /= np.clip(1+config.heat_coefficient_per_c*delta, 1/1.10, 1/.85)
    start = data[0, 1] if measured_start else static[0]
    filtered = smooth(static, config.lag_s, start)
    prediction = np.interp(data[:, 0]-config.delay_s, grid, filtered, left=start)
    if config.crank_inertia_kg_m2:
        energy = CRANK_ENERGY*config.crank_inertia_kg_m2*cadence**2
        inertia = smooth(np.diff(energy, prepend=energy[0])/dt, config.inertia_lag_s)
        prediction += np.interp(data[:, 0], grid, inertia)
    return np.maximum(0, prediction)


def stable_motion(data):
    """Small changes from the preceding sample in both position and cadence."""
    return np.r_[False, (np.abs(np.diff(data[:, 3])) < 30) & (np.abs(np.diff(data[:, 2])) <= 1)]


def stationary_variation(data, prediction, training):
    """Estimate residual variation from adjacent, stationary training reports only."""
    stationary = training & stable_motion(data)
    errors = data[:, 1]-prediction
    stable = errors[stationary]
    if not len(stable):
        raise ValueError("No stationary training samples")
    sigma = float(1.4826*np.median(np.abs(stable-np.median(stable))))
    pairs = stationary[:-1] & stationary[1:]
    rho = float(np.corrcoef(errors[:-1][pairs], errors[1:][pairs])[0, 1]) if pairs.sum() >= 20 and sigma else 0
    correlation_s = float(-np.median(np.diff(data[:, 0]))/np.log(np.clip(rho, .01, .98))) if rho > 0 else 0
    return sigma, correlation_s, {"samples": len(stable), "robust_sigma_w": sigma, "lag_one_correlation": rho,
                                  "note": "Effective variation, including model error; not isolated meter noise."}


def fit_bike(data, train_fraction=.65):
    from scipy.optimize import least_squares

    if not .3 <= train_fraction <= .8:
        raise ValueError("Training fraction must leave a substantial holdout (0.3 to 0.8)")
    split = data[-1, 0]*train_fraction
    # Remove stops and observations directly following missing log intervals.
    last_gap = -100.0
    eligible = np.ones(len(data), dtype=bool)
    for i in range(1, len(data)):
        if data[i, 0]-data[i-1, 0] > 3:
            last_gap = data[i, 0]
        eligible[i] = data[i, 0]-last_gap > 10
    eligible &= (data[:, 2] >= 40) & (data[:, 1] > 0)
    training = eligible & (data[:, 0] < split)
    validation = eligible & ~training
    if training.sum() < 100 or validation.sum() < 100:
        raise ValueError("Need at least 100 pedaling samples in training and holdout")
    knots = [0, 6000, 8000, 10000, 12000, 14000, 16000, 18000, 20000, 24482]
    initial = np.array([8, 25, 50, 80, 100, 130, 160, 200, 400, 1.5, 1.5, 1.5])

    def config(x):
        return BikeConfig(position_knots=knots, watts_at_80rpm=[0, *np.cumsum(x[:9]).tolist()],
                          cadence_exponent=float(x[9]), delay_s=float(x[10]), lag_s=float(x[11]), noise_w=0)

    def residual(x):
        return (predict_reference(data, config(x))-data[:, 1])[training]

    result = least_squares(residual, initial, bounds=([0]*9+[.5, 0, .05], [2000]*9+[3, 8, 8]),
                           loss="soft_l1", f_scale=12, max_nfev=160, diff_step=.001)
    fitted = config(result.x)
    prediction = predict_reference(data, fitted)
    # Effective stationary variation includes model mismatch and rider/sensor
    # noise; do not label it as a calibrated meter accuracy specification.
    fitted.noise_w, fitted.noise_correlation_s, variation = stationary_variation(data, prediction, training)
    # Zero-lag model is independently refitted, not just the fitted model with lag removed.
    def static_residual(x):
        cfg = config(np.r_[x, 0, .05]); cfg.lag_s = 0
        return (predict_reference(data, cfg)-data[:, 1])[training]
    baseline = least_squares(static_residual, result.x[:10], bounds=([0]*9+[.5], [2000]*9+[3]),
                             loss="soft_l1", f_scale=12, max_nfev=100)
    baseline_cfg = config(np.r_[baseline.x, 0, .05]); baseline_cfg.lag_s = 0
    no_lag = predict_reference(data, baseline_cfg)
    changes = np.r_[False, np.abs(np.diff(data[:, 4])) >= 100]
    last_move, transient = -100, np.zeros(len(data), dtype=bool)
    for i in range(len(data)):
        if changes[i]: last_move = data[i, 0]
        transient[i] = data[i, 0]-last_move < 10
    report = {"training_end_s": float(split), "training_fraction": train_fraction,
              "optimizer_success": bool(result.success), "optimizer_message": result.message,
              "training": metrics(data[training, 1], prediction[training]),
              "holdout": metrics(data[validation, 1], prediction[validation]),
              "holdout_after_motor_changes": metrics(data[validation & transient, 1], prediction[validation & transient]),
              "zero_lag_holdout": metrics(data[validation, 1], no_lag[validation]),
              "fit_power_holdout": metrics(data[validation, 6], prediction[validation]),
              "training_position_range": [float(data[training, 3].min()), float(data[training, 3].max())],
              "training_cadence_range": [float(data[training, 2].min()), float(data[training, 2].max())],
              "stationary_variation": variation,
              "limitations": ["Chronological holdout is from the same ride, not an independent ride.",
                              "One-second logs cannot identify subsecond motor travel or uniquely separate meter and bike lag.",
                              "Rider load response, backlash and endstop torque are configurable assumptions, not calibrated measurements.",
                              "Unobserved positions/cadences are extrapolation; physical bounds are assumed."]}
    return {"bike": asdict(fitted), "identification": report}, prediction, no_lag


def fit_pedals(data, maximum, train_fraction=.65):
    """Fit the Peloton brake and crank response to Assioma, never to table watts.

    Only elapsed time, pedal watts, crank cadence and actual motor position
    enter identification. Each model uses the same knots and objective.
    """
    from scipy.optimize import least_squares

    if not .3 <= train_fraction <= .8:
        raise ValueError("Training fraction must leave a substantial holdout (0.3 to 0.8)")
    data = data[:, :4]
    split = data[-1, 0]*train_fraction
    valid = np.isfinite(data[:, 1]) & (data[:, 2] >= 40)
    training = valid & (data[:, 0] < split)
    holdout = valid & ~training
    if min(training.sum(), holdout.sum()) < 100:
        raise ValueError("Need 100 paired pedaling samples on each side of the split")
    prefix = data[data[:, 0] < split]
    mask = training[:len(prefix)]
    positions = prefix[mask, 3]
    knots = [0, 9000, 10500, 12000, 13000, 14000]
    if positions.min() > knots[2] or positions.max() < knots[-1] or positions.max() > maximum:
        raise ValueError("Training ride does not cover the Peloton brake curve")
    # An isolated excursion just above a knot gives almost no information
    # about the next slope. Fit each high end interval only when at least
    # ten paired seconds reach its midpoint. Otherwise extend the last slope.
    for end in (15000, 16000):
        if end >= maximum or np.count_nonzero(positions >= (knots[-1]+end)/2) < 10:
            break
        knots.append(end)
    count = len(knots)-1
    if maximum <= knots[-1]:
        raise ValueError("Calibrated maximum must exceed the last fitted brake position")

    def config(params):
        # Positive watt increments give a monotone surface. Beyond the last
        # fitted knot continue the final slope, without fitting the holdout.
        curve = np.cumsum(params[:count]).tolist()
        ceiling = curve[-1]+(maximum-knots[-1])*params[count-1]/(knots[-1]-knots[-2])
        exponent, delay, lag, heat, inertia, inertia_lag = params[count:]
        return BikeConfig(position_knots=[*knots, maximum], watts_at_80rpm=[0, *curve, ceiling], max_position=maximum,
                          cadence_exponent=exponent, delay_s=delay, lag_s=lag, noise_w=0,
                          heat_coefficient_per_c=heat, crank_inertia_kg_m2=inertia, inertia_lag_s=inertia_lag)

    def fit(*, heat=True, inertia=True):
        # Refit the brake curve and lag for every comparison. Removing a term
        # from an already-fitted model would give the simpler models a handicap.
        free = [True]*(count+3)+[heat, inertia, inertia]

        def configured(values):
            params = np.zeros(len(free))
            params[free] = values
            return config(params)

        def residual(values):
            pred = predict_reference(prefix, configured(values), measured_start=False)
            return pred[mask]-prefix[mask, 1]

        initial = np.array([40, 40, 45, 40, 40, 50, 60][:count]+[1.7, 1, .5, .003, 8, .6])
        lower = np.array([0]*count+[.5, 0, .05, 0, 0, .05])
        upper = np.array([500]*count+[3, 5, 5, .01, 40, 4])
        result = least_squares(residual, initial[free], bounds=(lower[free], upper[free]),
                               loss="soft_l1", f_scale=12, diff_step=.0005, x_scale="jac")
        if not result.success:
            raise RuntimeError(result.message)
        cfg = configured(result.x)
        return cfg, predict_reference(data, cfg, measured_start=False)

    fitted, prediction = fit()
    baseline, simple = fit(heat=False, inertia=False)
    _, with_heat = fit(inertia=False)
    _, with_inertia = fit(heat=False)
    fitted.noise_w, fitted.noise_correlation_s, variation = stationary_variation(data, prediction, training)
    report = {"training_end_s": split, "training_fraction": train_fraction,
              "training": metrics(data[training, 1], prediction[training]),
              "holdout": metrics(data[holdout, 1], prediction[holdout]),
              "lag_only_holdout": metrics(data[holdout, 1], simple[holdout]),
              "lag_and_heat_holdout": metrics(data[holdout, 1], with_heat[holdout]),
              "lag_and_inertia_holdout": metrics(data[holdout, 1], with_inertia[holdout]),
              "training_position_range": [data[training, 3].min(), data[training, 3].max()],
              "training_cadence_range": [data[training, 2].min(), data[training, 2].max()],
              "stationary_variation": variation}
    return {"bike": asdict(fitted), "start_position": int(round(data[0, 3])), "identification": report,
            "lag_only_bike": asdict(baseline)}
