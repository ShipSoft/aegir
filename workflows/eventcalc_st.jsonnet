// EventCalc LLP decays through the SHiP geometry.
//
// GeoModel geometry, not the builtin one: EventCalc places decay vertices at
// z = 32-82 m from the target, well outside the builtin world volume
// (half-length 20 m in z).
//
// EventCalc measures vertices from the centre of the target; the SHiP GeoModel
// geometry measures from the front face of the target. In shipgeometry 0.3.0,
// the version pixi.lock pins, the 33 disks span z = 0-1460 mm, so vertices
// shift downstream by half of that. Re-derive offset_z whenever the
// shipgeometry version changes. See docs/eventcalc.md, "Geometry origin".
//
// The job runs one event per decay in the file, from `skip` to the end, or
// `events` events if that is fewer:
//   jsonnet --tla-str infile=<file>_data.dat --tla-str simout=sim.root \
//       --tla-str histo=val.root workflows/eventcalc_st.jsonnet
// Top-level arguments:
//   infile  EventCalc <LLP>_..._data.dat record (--tla-str)
//   simout  output RNTuple file (--tla-str, default eventcalc_sim.root)
//   histo   validation histogram file (--tla-str, default eventcalc_val.root)
//   events  read at most this many decays (default: the rest of the file)
//   skip    first decay to read (default 0)
local lib = import 'lib.libsonnet';
function(infile, simout='eventcalc_sim.root', histo='eventcalc_val.root', events=null, skip=0) lib.with_run_info({
  local input = lib.eventcalc_input(infile, skip, events),
  assert lib.distinct_files([infile, simout, histo]) : 'infile, simout and histo must be different files, the job would overwrite one with another',
  stage: lib.stage,
  driver: input.driver,
  resources: {
    field: lib.null_field,
    geometry: lib.geomodel_geometry,
  },
  sources: {
    eventcalc: input.source {
      offset_z: 730.0,  // mm, target centre in the shipgeometry 0.3.0 frame
    },
  },
  modules: {
    geant4: lib.geant4,
    output: lib.full_output(simout, histo),
  },
})
