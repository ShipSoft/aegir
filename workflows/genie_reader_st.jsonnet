// GENIE neutrino interactions from a rootracker file through Geant4 (see
// docs/genie.md). The job runs one event per entry of the file, from `skip` to
// the end, or `events` events if that is fewer.
// Top-level arguments (--tla-str / --tla-code):
//   file    rootracker file (--tla-str, default genie_events.rootracker.root)
//   events  read at most this many events (default: the rest of the file)
//   skip    first entry to read (default 0)
local lib = import 'lib.libsonnet';
function(file='genie_events.rootracker.root', events=null, skip=0) lib.with_run_info({
  local input = lib.genie_input(file, skip, events),
  assert lib.distinct_files([file, 'genie_reader_st_output.root', 'genie_reader_st_validation.root']) : 'file must not be an output of this workflow, the job would overwrite it',
  stage: lib.stage,
  driver: input.driver,
  resources: {
    field: lib.null_field,
    geometry: lib.builtin_geometry,
  },
  sources: {
    genie_reader: input.source,
  },
  modules: {
    geant4: lib.geant4,
    output: lib.full_output('genie_reader_st_output.root', 'genie_reader_st_validation.root'),
  },
})
