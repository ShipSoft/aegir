// No-field control matching gun_st_field_smoke.jsonnet — same builtin geometry
// and same 20 GeV μ− offset in x; field_null_provider means no deflection.
local lib = import 'lib.libsonnet';
function(events=100) lib.with_run_info({
  stage: lib.stage,
  driver: lib.driver(events),
  resources: {
    geometry: lib.builtin_geometry,
    field: lib.null_field,
  },
  sources: {
    gun: lib.pencil_gun { vertex_x: 200.0, seed: 20260703 },
  },
  modules: {
    // Pinned seed: CI extracts physics metrics from this workflow's output
    // and compares them against a baseline at tight float tolerance.
    geant4: lib.geant4 { seed: 20260703 },
    output: lib.full_output('gun_st_nofield_smoke.root', 'gun_st_nofield_smoke_validation.root', events),
  },
})
