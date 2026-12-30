# Neutrino events from GENIE

aegir reads neutrino interactions pre-generated with [GENIE](http://www.genie-mc.org)
through the `genie_reader_source` plugin. Event generation runs outside aegir
with GENIE's own tools; aegir consumes the resulting **rootracker** file — a
plain ROOT tree that keeps the full particle record (status codes and mother
links), so no GENIE libraries are needed to read it. This also keeps
GENIE-licensed code out of aegir: GENIE is distributed under GPL-style terms,
while everything here only touches ROOT files.

A tighter integration — calling GENIE as a library so that the neutrino flux
and the detector geometry enter the interaction sampling directly — is planned
as a separate, optional plugin package. The reader below stays useful as the
validation baseline for that. The flux input format for the library
integration is specified in [neutrino_flux.md](neutrino_flux.md).

## Producing an input file

You need a GENIE installation (not part of the aegir environment yet). Three
steps, mirroring the FairShip procedure but ending in `rootracker` rather than
the flattened `gst` format:

1. **Cross-section splines** — either download pre-computed splines for your
   tune from [scisoft.fnal.gov](https://scisoft.fnal.gov/scisoft/packages/genie_xsec/)
   or compute them for the target nuclei of interest, e.g. tungsten:

   ```sh
   gmkspl -p 12,-12,14,-14,16,-16 -t 1000741840 -e 350 -o xsec_splines.xml
   ```

2. **Generate events.** With `gevgen_fnal` (recommended) GENIE traces the
   neutrino flux through the detector geometry (a GDML file also works as
   input) and places interaction vertices material-by-material, so the
   rootracker file already carries vertices in detector coordinates. Plain
   `gevgen` (single nucleus, no geometry) also works, but then every event
   sits at the origin and the vertex distribution is not physical — fine for
   technical checks only.

3. **Convert** the native GENIE output to rootracker:

   ```sh
   gntpc -i events.ghep.root -f rootracker -o events.rootracker.root
   ```

## Running

```sh
pixi run phlex -c <(jsonnet --tla-str file=events.rootracker.root \
    workflows/genie_reader_st.jsonnet)
```

The job runs every event in the file. Its driver, `ttree_entries`, counts the
entries of the rootracker tree and runs one event per entry. To split a file
across batch jobs, pass `skip` (the first entry) and `events` (at most this
many) as top-level arguments; the last job gets whatever is left.
`lib.genie_input(file, skip, events)` builds the driver and the source block
together.

The source block accepts:

| key | default | meaning |
|:---|:---|:---|
| `file` | (required) | rootracker ROOT file |
| `tree` | `gRooTracker` | tree name inside the file |
| `first_entry` | `0` | skip this many events (e.g. to split a file across jobs) |

Events are read sequentially: workflow event *N* is file entry
`first_entry + N`. With a fixed event count from another driver, requesting
more events than the file holds is an error, not silently empty events.

## What is read

By default only stable final-state particles (GENIE status 1) are emitted; the
incoming neutrino, the struck nucleus and intermediate states are dropped.
Set `record: 'full'` to keep the whole record instead — see
[generator_record.md](generator_record.md), which also gives the GENIE→HepMC
status mapping. Either way the emitted `status` is the HepMC code (GENIE's
`kIStStableFinalState` becomes 1), and Geant4 tracks exactly the status-1
entries.

All particles of an event share the interaction vertex (`EvtVtx`), converted
from GENIE's SI units to aegir's mm/ns. The `mothers` list is built from
`StdHepFm` and, where the file has it, `StdHepLm`. These are two separate
parents and not the ends of a range: GENIE itself uses the last-mother slot
for a second mother. The indices are remapped to the emitted collection, and
mothers that were not emitted are dropped. `mother_id` is the first mother left
after that, or `-1` if none is left, which is the usual case under
`record: 'final_state'`. Files without `StdHepLm` read as single-mother. See
[generator_record.md](generator_record.md) for the full rules.

Per-event metadata is copied into the `EventHeader`: the GENIE event weight
(`EvtWght`) becomes `weight` and the event number (`EvtNum`) becomes
`original_event_id` (event-level provenance). Both branches are optional — a
file produced without them reads fine and keeps the unweighted defaults
(`weight = 1.0`, `original_event_id = -1`). The reader warns once per missing
branch when it opens the file, so a genuinely unweighted run is distinguishable
from one where aegir did not find the weight.
