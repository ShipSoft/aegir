local lib = import 'lib.libsonnet';
function(events=100) lib.with_run_info({
  stage: lib.stage,
  driver: lib.driver(events),
  resources: {
    field: lib.null_field,
    geometry: lib.geomodel_geometry,
  },
  sources: {
    pythia8: lib.fixed_target,
  },
  modules: {
    geant4: lib.geant4_crossing,
    output: lib.full_output('fixed_target_output.root', 'fixed_target_validation.root', events) {
      filter_empty: true,
    },
  },
})
