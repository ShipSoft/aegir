local lib = import 'lib.libsonnet';
{
  stage: lib.stage,
  driver: lib.driver(std.parseInt(std.extVar('num_events'))),
  resources: {
    field: lib.null_field,
    // No detector volume is sensitive: the benchmark times the Geant4
    // workload, and its output is discarded.
    geometry: lib.geomodel_geometry { sensitive_volumes: [] },
  },
  sources: {
    pythia8: lib.fixed_target { seed: 20260703 },
  },
  modules: {
    geant4: lib.geant4_crossing {
      energy_cut_threshold: 30.0,
      concurrency: std.parseInt(std.extVar('concurrency')),
      seed: 20260703,  // fixed workload for benchmarks
    },
    output: lib.noop_output,
  },
}
