// EventCalc decays with no Geant4 tracking — writes only the mc_particles and
// event_header records, so a run costs seconds. Use it to check that decay
// vertices land inside the decay vessel before paying for a full simulation.
local lib = import 'lib.libsonnet';
local job = lib.events(std.parseInt(std.extVar('events')));
lib.with_run_info({
  stage: lib.stage,
  driver: job.driver,
  sources: {
    eventcalc: lib.eventcalc { file: std.extVar('infile') },
  },
  modules: {
    output: job.mc_only_output(std.extVar('simout'), std.extVar('histo')),
  },
})
