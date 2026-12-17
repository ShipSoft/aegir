local lib = import 'lib.libsonnet';
function(events=100) lib.with_run_info({
  stage: lib.stage,
  driver: lib.driver(events),
  resources: {
    field: lib.null_field,
    geometry: lib.builtin_geometry,
  },
  sources: {
    genie_reader: lib.genie_reader,
  },
  modules: {
    geant4: lib.geant4,
    output: lib.full_output('genie_reader_st_output.root', 'genie_reader_st_validation.root', events),
  },
})
