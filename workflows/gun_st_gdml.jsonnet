local lib = import 'lib.libsonnet';
{
  stage: lib.stage,
  driver: lib.driver(10),
  resources: {
    field: lib.null_field,
    geometry: {
      cpp: 'geometry_gdml_provider',
      gdml_file: 'tests/data/target_planes.gdml',
      sensitive_volumes: ['ScoringPlane'],
    },
  },
  sources: {
    gun: lib.gun,
  },
  modules: {
    geant4: lib.geant4,
    output: lib.full_output('gdml_output.root', 'gdml_validation.root'),
  },
}
