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
//   n=$(pixi run count_eventcalc_events <file>_data.dat)
//   jsonnet --ext-str events=$n --ext-str infile=<file>_data.dat \
//       --ext-str simout=sim.root --ext-str histo=val.root \
//       workflows/eventcalc_st.jsonnet
local lib = import 'lib.libsonnet';
local job = lib.events(std.parseInt(std.extVar('events')));
lib.with_run_info({
  stage: lib.stage,
  driver: job.driver,
  resources: {
    field: lib.null_field,
    geometry: lib.geomodel_geometry,
  },
  sources: {
    eventcalc: lib.eventcalc {
      file: std.extVar('infile'),
      offset_z: 730.0,  // mm, target centre in the shipgeometry 0.3.0 frame
    },
  },
  modules: {
    geant4: lib.geant4,
    output: job.full_output(std.extVar('simout'), std.extVar('histo')),
  },
})
