<!--
SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration

SPDX-License-Identifier: LGPL-3.0-or-later
-->


# LLP decays from EventCalc

aegir reads long-lived-particle decays pre-generated with
[EventCalc-SHiP](https://github.com/maksymovchynnikov/EventCalc-SHiP) through
the `eventcalc_source` plugin. Phenomenology runs outside aegir with
EventCalc's own tools; aegir consumes the resulting `*_data.dat` record — a
plain-text table of sampled decays inside the decay volume — so no EventCalc
installation is needed to read it, and the LLP model space stays decoupled
from the aegir build.

EventCalc samples an LLP's production, propagation and decay analytically: it
draws the LLP kinematics from the production spectrum, requires the trajectory
to intersect the decay volume, places a decay vertex there, and decays the LLP
into a visible final state. What reaches aegir is therefore already a decay
that happened — the plugin hands Geant4 the *decay products*, not the LLP.


## Version

The parser was developed against and tested with EventCalc-SHiP at commit
[`6283f62`](https://github.com/maksymovchynnikov/EventCalc-SHiP/commit/6283f624aa8b4ce95e17428f9fb4241b973857f8).

The record format is not versioned in the file itself, so a change to
EventCalc's output columns would be caught only by the parser producing wrong
values rather than by an error. The assumptions relied on are: the summary line
first, `#<process=...; sample_points=N>` block headers, ten columns for the LLP
followed by groups of six per decay product, and short rows padded with groups
whose PDG code is `-999`. `tests/data/eventcalc_sample.dat` pins all four.

SHiP mirrors the generator at [ShipSoft/EventCalc](https://github.com/ShipSoft/EventCalc);
prefer that if the two diverge.




## Producing an input file

You need an EventCalc checkout (not part of the aegir environment). The
interactive driver walks through the choices:

```sh
python simulate.py
```

You are asked for the LLP (HNL, dark scalar, ALP, …), its mixing pattern where
applicable, a list of masses and lifetimes, the decay channels to include, and
the number of events. Output lands in
`outputs/<LLP>/eventData/<LLP>_<mass>_<lifetime>_data.dat`, one file per
mass–lifetime point.

The non-interactive path takes the same choices as flags, which is what you
want for a scan:

```sh
python simulate.py --llp HNL --mixing-pattern "1 0 0" \
    --mass 1.0 --c-tau 0.1 --nevents 100000
```

## Running

```bash
pixi run phlex -c <(jsonnet --tla-str infile=HNL_1.000e+00_1.000e-01_data.dat \
    --tla-str simout=eventcalc_sim.root --tla-str histo=eventcalc_val.root \
    workflows/eventcalc_st.jsonnet)
```

The job runs every decay in the file. Its driver, `eventcalc_entries`, parses
the file with the same reader as `eventcalc_source` and runs one event per
decay, so the two always agree on what is a decay. To split a file across
batch jobs, pass `skip` (the first decay) and `events` (at most this many) as
top-level arguments; the last job gets whatever is left.
`lib.eventcalc_input(file, skip, events)` builds the driver and the source
block together.

The source block accepts:

| key | default | meaning |
|:---|:---|:---|
| `file` | `eventcalc_events.dat` | EventCalc `*_data.dat` record. The default comes from `lib.eventcalc`; every shipped workflow overrides it with `--tla-str infile=...` |
| `first_entry` | `0` | skip this many decays (e.g. to split a file across jobs) |
| `skip_neutrinos` | `true` | drop neutrino daughters instead of tracking them |
| `offset_x`, `offset_y`, `offset_z` | `0.0` | shift applied to the decay vertex [mm] |

Events are read in order: workflow event *N* is decay `first_entry + N` of
the file, counting decays from 0. The summary line, the block headers and
blank lines are not decays, so this is not a line number.
With a fixed event count from another driver, requesting more events than the
file holds is an error, not silently empty events. A file with no decay rows
is an error too, since it is most likely not an EventCalc record. The
`eventcalc_entries` driver stops the job on one, where an empty RNTuple or
TTree runs no events.

Unlike `genie_reader_source`, the reader is immutable once constructed, so
events are served with unlimited concurrency and the multi-threaded workflows
are not serialised on input.

## Format

The first line carries the normalisation of the whole sample: the squared
coupling, the total number of LLPs produced over 15 years of SHiP running, the
polar and azimuthal acceptances, the mean decay probability, the visible
branching ratio and the resulting expected number of events. Blocks of decays
then follow, each introduced by a `#<process=...; sample_points=N>` header
naming the decay channel.

Each row is one decay: ten columns for the LLP —
`px py pz E m PDG P_decay x_decay y_decay z_decay` — followed by groups of six
per decay product, `px py pz E m PDG`. Channels of different multiplicity are
stacked into one file, so short rows are padded with groups of
`0. 0. 0. 0. 0. -999.`.

> The `-999` marks a **whole padding group**, not a single missing value.
> Filtering it out value-by-value leaves five zeros behind and shifts every
> subsequent group by one column, silently producing extra daughters with
> `PDG = 0`. `eventcalc_reader.hpp` tests the group's PDG column and stops.

Energies are in GeV; the momentum and mass columns are also labelled "GeV" by
EventCalc, which is natural units for GeV/c and GeV/c². The decay vertex is in
**metres**, with the origin at the centre of the SHiP target. Momenta,
energies and the vertex acquire their unit on the parse line in
`eventcalc_reader.hpp`, into the canonical quantity types (`SHiP::Momentum`,
`SHiP::Energy`, `SHiP::Length`), per [units.md](units.md). The mass columns
are not read: an `MCParticle` carries no mass. If the configured geometry provider
puts its origin elsewhere, correct for it with the `offset_*` keys.

### Geometry origin

EventCalc writes decay vertices relative to the centre of the SHiP target. The
SHiP GeoModel geometry (`shipgeometry`, loaded by `lib.geomodel_geometry`) puts
its origin at the front face of the target, so the vertices must be shifted
downstream by half the target length:

| shipgeometry                      | target span in z           | `offset_z` |
|-----------------------------------|----------------------------|------------|
| 0.2.1 (19 Ta-clad W slabs)        | 0 – 1586.4 mm              | 793.2      |
| 0.3.0 (33 W disks)                | 0 – 1460 mm                | 730.0      |

`workflows/eventcalc_st.jsonnet` sets the value for the version `pixi.lock`
pins, 0.3.0; re-derive
it whenever the `shipgeometry` version changes. The flight time is computed from
the EventCalc origin before the offset is applied, so it is unaffected.

The two descriptions of the decay volume do not coincide exactly. EventCalc
samples vertices from z = 32.0 m measured from the target centre, while the
GeoModel decay-volume container starts at z = 32.92 m from the front face in
both 0.2.1 and 0.3.0. With 0.3.0's shorter target that is 32.19 m from the
target centre (32.13 m in 0.2.1), so decays in the first ~19 cm of the
EventCalc range start just upstream of the decay vessel, near the Upstream
Tagger. In an HNL sample (`HNL_1.000e+00_…`, 6767 decays) this was 0.58 % of
the decays and 0.38 % of the summed weight, measured with 0.2.1 and its ~13 cm
gap; with 0.3.0 the share is somewhat larger. These events are kept rather
than cut, since dropping them would change the normalisation; apply a
fiducial cut downstream if needed.

## What is read

The decay products are emitted as Geant4 primaries, all sharing the decay
vertex. EventCalc records no time, so it is reconstructed from the LLP
kinematics: the particle leaves the target at $t = 0$ and reaches the vertex
after a path $s$ at speed $\beta c$, with $\beta = |p| / E$, giving
$t = s / \beta c$. If rounding in the input leaves $E$ just below $|p|c$,
$\beta$ is capped at 1, so a decay never arrives ahead of light. Neglecting the flight of the parent meson is a
sub-nanosecond approximation, but setting $t = 0$ would
not be — a vertex tens of metres downstream would arrive impossibly early for
the timing detector.

`skip_neutrinos` drops daughter neutrinos by default: EventCalc records them
for completeness, Geant4 will happily track them, and they deposit nothing.

The LLP is the first entry of each event's `mc_particles`, with HepMC status
2 (decayed), its momentum and energy from the record, produced at the target
(the EventCalc origin, shifted by `offset_*`) at $t = 0$. Geant4 tracks only
status-1 entries, so it skips the LLP; it has no particle definition for an
HNL or a dark scalar anyway, and the decay has already happened. The truth
record keeps the LLP's kinematics next to the weight, even when
`skip_neutrinos` has removed an invisible daughter. Every daughter has the LLP
as its mother (`mother_id` 0, `mothers` `{0}`). EventCalc does not record the
parent meson, so the record goes no further back than the LLP.

## Weights

Every row carries `P_decay,LLP`, the probability that this LLP decays inside
the volume. It is a **per-event weight**: the rows are not equally probable,
and an unweighted distribution built from them has no physical meaning.

The weight is published as `SHiP::EventHeader::weight` on the `event` layer
and written to the `event_header` field of the output RNTuple, so any analysis
downstream must weight by it. `EventHeader::original_event_id` is the
event's decay index in the input file (0-based, headers not counted: in
`tests/data/eventcalc_sample.dat`, decay 0 is on line 4), which survives
splitting a file across jobs with `first_entry`.

Sources that sample uniformly (the gun, Pythia8, GENIE) publish the default
header — weight 1.0, `original_event_id` −1 — so the output schema is the same
whether or not the input was weighted.

The absolute normalisation follows from the first line of the input,

$$N_\text{events} = N_\text{LLP} \times \epsilon_\text{polar} \times \epsilon_\text{azimuthal} \times \mathrm{Br}_\text{visible} \times \langle P_\text{decay} \rangle$$

which EventCalc also reports directly as the expected number of events. Note
that the mean is over *events*, not over particles: summing weights across the
`mc_particles` collection instead of across entries overcounts by the daughter
multiplicity.
