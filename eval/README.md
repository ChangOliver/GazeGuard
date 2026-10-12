# eval/

Statistical analysis of measured timing data, for the paper's evaluation.

## nonbootstrap.py

Shared by a collaborator on 2026-10-05 and kept **unmodified**. It
implements the statistical inference of:

> F. Marković, G. von der Brüggen, M. Günzel, J.-J. Chen, B. B. Brandenburg.
> *A Distribution-Agnostic and Correlation-Aware Analysis of Periodic Tasks.*
> RTSS 2024. Preprint: https://www.filip.science/uploads/preprints/rtss_24_caa.pdf

### What we use from it

Only **`calculate_pwcet(data, confidence=95, pwcet_exp=5)`**. The rest
(`process_all_csv_files` and `__main__`) is the collaborator's driver for
their own experiment, and we do not use it.

Given a 1-D numpy array of samples (e.g. per-frame hold times), it returns
`(acet_lower, acet_upper, pwcet_lower, pwcet_upper)`: the two ends of a
confidence interval for

- **ACET**, the mean, and
- **pWCET**, the empirical (1 - 10^-k) quantile, with `pwcet_exp` = k.

Both come from nonparametric bootstrapping: B = 1000 resamples with
replacement, then the percentile CI at the given confidence (paper Sec.
VII-A, steps B1-B5 and P1-P3). The paper uses the upper end of the CI as
the estimate. These lower and upper ends are confidence-interval bounds.
They are not the delay upper bound or the separation lower bound of the
gate's own theory.

### Notes before using it

- **Importing the file needs `pandas`**, though `calculate_pwcet` never uses
  it. pandas is not installed on this machine (`pip install --user pandas`).
- **Fix the random seed for reproducible numbers.** It uses `np.random`
  without a seed, so results vary slightly from run to run; call
  `np.random.seed(...)` first.
- **Sample size.** It asserts n >= 10^k. At n = 10^k the (1 - 10^-k)
  quantile is essentially the sample maximum, and bootstrap CIs of extreme
  order statistics are known to be unreliable. Collect well over 10^k.
- **i.i.d. samples.** The method assumes independent, identically
  distributed observations. The paper requires each trial to be a valid
  random experiment, e.g. with a reset between trials. Consecutive frames are
  not independent: content is similar, and the CPU clock state persists,
  which is why the `powersave` slow frames came in clusters. Options: treat
  whole runs as the independent trials, subsample with gaps, or use a block
  bootstrap. This needs deciding before the numbers are cited.
- **The kernel keeps only the last 4096 samples** (`/proc/flip_gate_samples`,
  `N_SAMPLES`). 10^4 frames is ~2.8 min at 60 fps, and 10^5 is ~28 min, so
  long runs need the samples dumped periodically, or a larger buffer.

### How it maps onto flip_gate

The gate's per-frame check is one job per page flip: arrivals are driven by
content, at most one per refresh (sporadic, minimum inter-arrival 16.7 ms at
60 Hz), and jobs never overlap, because a held flip blocks the next. Its
deadline is the verdict deadline (40 ms by default), or one refresh period if
the goal is no dropped frames.

What applies directly is the paper's **statistical inference**: confidence
bounds on the mean and a high quantile of the measured hold, verdict and
copy times, and on the probability of missing the deadline. That probability
is the analogue of the paper's deadline-failure probability (DFP). For the
gate, a miss costs a pause, never a flash (safety is timing-independent).

What does not apply as-is is the paper's **response-time analysis** (CAA). It
assumes periodic tasks under fixed-priority preemptive scheduling on a
uniprocessor or partitioned multiprocessor. The detector instead runs
NTHREADS = 24 threads per frame on 6 cores under Linux's scheduler, alongside
Xorg, the browser and the video decoder.

The paper's central point, that correlated execution times make
independence-based bounds unsound, does apply: the gate's slow frames are
correlated (clock state), so deadline misses cluster rather than occurring
independently.
