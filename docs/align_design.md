# CPU alignment

The guard polls about every 330 ms and sums user + system CPU for owned identities.
The old `sampled_cpu_ns` used Mach ticks for first observations and later deltas.
Convert to nanoseconds. Sampling can miss short-lived processes and late CPU use.
FINISH already records peak aggregate footprint and peak RSS.

- **A, report use.** Sample the guard-published roster and launcher twice in
  `queue`. Divide CPU-time deltas by elapsed wall time. This adds a 250 ms wait
  to the query and works with existing guards without changing the state format.
  Fast process turnover and delayed discovery can undercount. Show unmeasured
  jobs explicitly, and count the parent scope once for nested reservations.
  At FINISH report declared, sampled mean and peak cores. On normal runs of
  at least one second, flag declarations at least half a core above both rates.
- **B, charge observed use.** After a settling window, charging
  `min(declared, measured)` frees headroom only while the workload stays quiet.
  A later ramp can oversubscribe live grants before the next poll. Recharging
  cannot recover capacity already granted. Identical declarations can receive
  different decisions under OS scheduling jitter. Preserving exclusive/timing
  behavior still requires draining every live reservation, including idle ones.
  The scheduler cannot enforce the reduced CPU budget under the current rules.
- **C, relabel only.** Calling the current totals reserved fixes the wording
  but leaves no way to compare the running jobs with macmon.

Use A and label the reservation total. Keep admission based on declarations.
