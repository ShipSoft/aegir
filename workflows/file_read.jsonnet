// Read MCParticles from a ROOT RNTuple and run them through Geant4.
// The file must hold a std::vector<SHiP::MCParticle> field "mc_particles" in an
// RNTuple named "events" (as written by sim_output_module or file_write_mc).
// The job runs one event per entry, from `skip` to the end of the file:
//   jsonnet --tla-str infile=input.root --tla-str simout=sim.root \
//       --tla-str histo=valid.root file_read.jsonnet
// Top-level arguments:
//   infile  input RNTuple file (--tla-str)
//   simout  output RNTuple file (--tla-str, default file_read.root)
//   histo   validation histogram file (--tla-str, default file_read_validation.root)
//   events  read at most this many events (default: the rest of the file)
//   skip    first entry to read (default 0)
local lib = import 'lib.libsonnet';
function(infile, simout='file_read.root', histo='file_read_validation.root', events=null, skip=0) {
  local input = lib.file_input(infile, skip=skip, events=events),
  assert lib.distinct_files([infile, simout, histo]) : 'infile, simout and histo must be different files, the job would overwrite one with another',
  stage: lib.stage,
  driver: input.driver,
  resources: {
    field: lib.null_field,
    geometry: lib.builtin_geometry,
  },
  sources: {
    input: input.source,
  },
  modules: {
    geant4: {
      cpp: 'geant4_module',
      verbosity: 0,
    },
    output: lib.full_output(simout, histo),
  },
}
