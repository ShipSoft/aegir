local lib = import 'lib.libsonnet';
function(events=100) lib.with_run_info({
  stage: lib.stage,
  driver: lib.driver(events),
  resources: {
    field: lib.null_field,
    geometry: lib.builtin_geometry,
  },
  sources: {
    pythia8: lib.pythia8,
  },
  modules: {
    geant4: lib.geant4,
    output: lib.full_output('pythia8_st_output.root', 'pythia8_st_validation.root', events),
  },
})
