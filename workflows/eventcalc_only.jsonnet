// EventCalc decays with no Geant4 tracking — writes only the mc_particles and
// event_header records, so a run costs seconds. Use it to check that decay
// vertices land inside the decay vessel before paying for a full simulation.
//
// Top-level arguments are those of eventcalc_st.jsonnet: infile (required),
// simout, histo, events (default: every decay from skip on) and skip.
local lib = import 'lib.libsonnet';
function(infile, simout='eventcalc_mc.root', histo='eventcalc_mc_val.root', events=null, skip=0) lib.with_run_info({
  local input = lib.eventcalc_input(infile, skip, events),
  assert lib.distinct_files([infile, simout, histo]) : 'infile, simout and histo must be different files, the job would overwrite one with another',
  stage: lib.stage,
  driver: input.driver,
  sources: {
    eventcalc: input.source,
  },
  modules: {
    output: lib.mc_only_output(simout, histo),
  },
})
