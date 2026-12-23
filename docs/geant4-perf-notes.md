<!--
SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration

SPDX-License-Identifier: LGPL-3.0-or-later
-->

# Analysis notes (Geant4 integration performance work)

Machine: i5-1334U (2 P-cores + 8 E-cores, 12 threads). Workload:
`gun_mt_bench`, 2000 events, matched g4 concurrency / phlex `-j`.
Protocol: `scripts/bench_baseline.sh`, results keyed by git SHA.

## Timeline

| SHA | Change | g4/j=4 | g4/j=8 | g4/j=12 |
|:---|:---|---:|---:|---:|
| 0f68a24 | pre-existing state | 5.58 s | 4.72 s | 4.19 s |
| a0346db | jemalloc shim | 5.00 s | 4.25 s (median) | 3.57 s |
| 6f0a778 | hit-buffer reserve + unique_ptr | neutral | neutral | neutral |

- The a0346db → 6f0a778 back-to-back comparison initially looked like a
  regression at j=12, but the raw Geant4-only span (which the change
  cannot affect) drifted up equally — thermal drift on this laptop. An
  interleaved A/B (8 pairs, alternating old/new plugin at j=12) shows
  the change neutral within noise (mean paired delta −49 ± 230 ms).
  Kept: it fixes a G4Event leak on exception and removes per-event
  reallocation churn that matters without jemalloc.
- One 105 s outlier appeared in one of ten a0346db j=8 runs; 30
  follow-up runs of the same configuration reproduced nothing (all
  4–5 s). Unexplained; keep watching subsequent benchmark runs.

## Where the per-event "framework overhead" actually is

`mean(simulate span) − mean(ProcessOneEvent span)` grows with thread
count (1.9 → 6.0 ms/event from j=4 to j=12), which looks like scheduling
overhead under saturation — but it is a startup artifact. The first
`simulate` call runs `init_master` (~1–2 s) inside `std::call_once`,
and every other worker's first call blocks on that same `call_once`
for the duration: N threads × ~1 s / 2000 events ≈ the whole effect
(measured 5.99 ms/event at 12 threads; top simulate spans are ~1 s,
exactly one per worker thread).

A steady-state estimate from the reported per-span medians
(`p50_simulate − p50_process`, unaffected by the one-per-worker startup
outliers) is 0.1–0.2 ms/event.
Aegir-side sub-spans are microseconds (build_primaries ~1 µs, flush
~1–2 µs). The integration hot path is already tight.

Consequence: eager G4 master initialisation (before the event loop)
would clean up the startup transient, but geometry/field arrive as
per-event data products, so the module cannot initialise at
registration time — a phlex design question (one-time/run-level
resources vs per-event products), not an aegir bug.

## Reproducibility and worker-kernel churn

Measured with `gun_st_full` (200 events, fixed gun seed):

- `phlex -j 1`: **reproducible** — the validation histograms
  `h_mc_multiplicity`, `h_mc_momentum`, and `h_mc_pdg` are bin-by-bin
  identical across runs (checked by `scripts/compare_histograms.py`).
- `concurrency: 1` with `-j 12`: **not reproducible**, even in runs
  where only a single worker kernel was built (the module now logs the
  kernel count at shutdown). The dominant mechanism is event order: with
  12 events in flight upstream, the order in which events reach the
  single `simulate` slot varies run to run, and each event starts at a
  different point in the kernel's continuous RNG stream. Per-event
  seeding fixes this: PR #54 (`feat/g4-per-event-seeding`) reseeds the
  CLHEP engine from the stable phlex `data_cell_index` (its `hash()`, the
  same per-event index the generators already seed from), so an event's
  random stream no longer depends on which `simulate` slot it reaches.
  Seeding from the arrival-order `G4Event` id
  (`next_event_id_.fetch_add(1)`) would not, because that id itself varies
  with arrival order. Kernel multiplication through TBB thread churn
  (each distinct pool thread that ever runs `simulate` builds its own
  kernel) remains possible on long runs and is now surfaced by a
  warning; it was not observed in these short tests.
- Consequence for validation: physics comparisons must either run
  `-j 1` (exact) or compare distributions statistically. The
  single-threaded benchmarks in `scripts/bench.sh` now pin `-j 1`.
- **Resolved** by per-event seeding: the geant4 module now reseeds the
  calling worker's engine from the data-cell index hash (Philox stream
  keyed on the base seed), so the event↔RNG pairing no longer
  depends on scheduling. `scripts/check_determinism.sh` verifies two
  `-j 12` runs and a `-j 1` run produce identical aggregate hit/particle
  counts and energy/position sums (per-run totals, not an event-by-event
  comparison); measured identical to full float precision.
- Reproducibility is opt-in: without a `seed` in the module config, each
  run draws a random base seed (logged at startup, so any run can still
  be reproduced by configuring the logged value). The generator sources
  (particle gun, pythia8, fixed target) follow the same convention with
  their own `seed` key, so unseeded runs also vary in their primaries.
  The fixed-target and serial pythia8 sources drive Pythia from a Philox
  engine re-keyed to (seed, event number) before every event
  (`src/pythia_philox_engine.hpp`), so each event is the same whatever
  order events are processed in (issue #133). The parallel pythia8
  source (PythiaParallel) forwards a definite seed to Pythia (mapped into
  its valid `Random:seed` range [1, 900000000]); its events reach the job
  in arbitrary order, so only its aggregates are reproducible. Workflows
  whose output is compared across runs — the CI smokes, the benchmarks,
  and `gun_st_full` used by the determinism check — pin both the module
  and source seeds explicitly; the large-scale MT workflows accept a
  jsonnet argument (`--tla-code seed=N`) that feeds both.

## TLS model

The geant4 plugin is dlopened, so its `thread_local` buffers used the
global-dynamic TLS model — `__tls_get_addr` on every sensitive-detector
hit. Compiling the plugin with `-ftls-model=initial-exec` removes the
plugin's share (perf: 2.49% → 1.97% of cycles; the residual is Geant4's
own TLS, which conda-forge builds global-dynamic — a feedstock-level
observation). Wall time weakly positive within noise. Plugin loading
verified to still work (glibc's surplus static TLS accommodates it).

The measurement above predates the worker event store. The plugin's hit and
particle buffers are now members of a per-worker object that the sensitive
detectors hold a pointer to, so a hit no longer goes through the plugin's
TLS at all. The option has not been re-measured since.

Validated environment: linux-64, conda-forge toolchain
(sysroot_linux-64 2.17), running under the glibc 2.42 dynamic loader
(NixOS host; pixi maps `/lib64/ld-linux-x86-64.so.2` to it inside the
environment). Other loaders may reserve less surplus static TLS; if
plugin loading fails there with "cannot allocate memory in static TLS
block", rebuild with `-DAEGIR_TLS_INITIAL_EXEC=OFF` (the flag is
guarded by that CMake option, default `ON`).

## Voluntary context switches

~2 per event (4.1–4.3 k per 2000-event run), independent of thread
count and allocator. Matches the phlex `resumable_driver` design: each
event index is handed from a dedicated driver thread to the TBB input
node through two binary semaphores (two futex wake/wait pairs per
event). Target of the phlex fiber-driver prototype.
