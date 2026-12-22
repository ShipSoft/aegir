#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# file_source round-trip: write an RNTuple of MCParticles, then read it back
# through file_source + Geant4 and check that
#   - without an event count, the rntuple_entries driver reads the whole file,
#   - the `skip` offset starts at the requested entry and reads to the end of
#     the file, or exactly `events` events when given, serving the correct
#     entries,
#   - asking for more events than the file has left reads only those left,
#   - a `skip` past the end of the file fails clearly,
#   - a `product` naming a field the file does not have, or one that does not
#     hold MCParticles, fails clearly.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=scripts/test_helpers.sh
source "$here/test_helpers.sh"
workflows="$here/../workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

n=8       # events written to the input file
skip=3    # offset for the offset reads
nread=2   # events requested in the capped offset read (fewer than n - skip)

# A read workflow that reads the file back and re-writes the MCParticles
# (mc_only), exercising file_source and the rntuple_entries driver without
# depending on Geant4/geometry/field, so the check is fast and deterministic.
cat >"$workdir/read.jsonnet" <<'EOF'
local lib = import 'lib.libsonnet';
function(infile, simout, histo, skip=0, events=null, product='mc_particles') {
  local input = lib.file_input(infile, product, skip, events),
  stage: lib.stage,
  driver: input.driver,
  sources: { input: input.source },
  modules: { output: lib.mc_only_output(simout, histo, events) },
}
EOF

# Run read.jsonnet; the arguments are its jsonnet top-level arguments.
read_back() {
  phlex -c <(jsonnet -J "$workflows" "$@" "$workdir/read.jsonnet")
}

# Check the offset read served exactly the input entries [skip, skip+N). The
# parallel RNTuple writer emits entries in completion order, not event order, so
# compare the multiset of per-event particle signatures rather than positions.
# sim_output preserves the mc_particles it received, so the set of output events
# must equal the set of input events in that window. os._exit avoids a spurious
# PyROOT teardown crash masking the real exit status.
cat >"$workdir/check_offset.py" <<'EOF'
import os
import sys

import ROOT

out_path, in_path, skip = sys.argv[1], sys.argv[2], int(sys.argv[3])
vt = "std::vector<SHiP::MCParticle>"

# Keep every reader and view alive until os._exit: letting one be garbage
# collected mid-script triggers a PyROOT RNTuple teardown crash.
alive = []


def signatures(path, lo, hi):
    reader = ROOT.RNTupleReader.Open("events", path)
    view = reader.GetView[vt]("mc_particles")
    alive.extend((reader, view))
    events = []
    for i in range(lo, hi):
        events.append(
            tuple(
                (int(p.pdg_code), p.momentum[0], p.momentum[1], p.momentum[2])
                for p in view(i)
            )
        )
    return sorted(events)


out_reader = ROOT.RNTupleReader.Open("events", out_path)
alive.append(out_reader)
n = out_reader.GetNEntries()
out_events = signatures(out_path, 0, n)
in_events = signatures(in_path, skip, skip + n)
ok = out_events == in_events
if not ok:
    print("offset mismatch: output events != input window [skip, skip+n)")
os._exit(0 if ok else 1)
EOF

# 1. Write the input file (particle gun -> MC-only RNTuple).
phlex -c <(jsonnet \
  --ext-str events="$n" \
  --ext-str outfile="$workdir/input.root" \
  --ext-str histofile="$workdir/input_hist.root" \
  "$workflows/file_write_mc.jsonnet")

# 2. Without an event count the driver reads the whole file.
read_back --tla-str infile="$workdir/input.root" \
  --tla-str simout="$workdir/sim_all.root" --tla-str histo="$workdir/valid_all.root"
got=$(rntuple_entries "$workdir/sim_all.root")
[ "$got" = "$n" ] || { echo "read-all: expected $n events, got $got"; exit 1; }

# 3. From an offset without a count: the entries from `skip` to the end, and
#    the right ones.
read_back --tla-str infile="$workdir/input.root" --tla-code skip="$skip" \
  --tla-str simout="$workdir/sim_tail.root" --tla-str histo="$workdir/valid_tail.root"
got=$(rntuple_entries "$workdir/sim_tail.root")
[ "$got" = "$((n - skip))" ] || {
  echo "offset read to the end: expected $((n - skip)) events, got $got"
  exit 1
}
python3 "$workdir/check_offset.py" "$workdir/sim_tail.root" "$workdir/input.root" "$skip"

# 4. From an offset with a count: exactly nread events from `skip` on.
read_back --tla-str infile="$workdir/input.root" --tla-code skip="$skip" \
  --tla-code events="$nread" \
  --tla-str simout="$workdir/sim_skip.root" --tla-str histo="$workdir/valid_skip.root"
got=$(rntuple_entries "$workdir/sim_skip.root")
[ "$got" = "$nread" ] || { echo "offset read: expected $nread events, got $got"; exit 1; }
python3 "$workdir/check_offset.py" "$workdir/sim_skip.root" "$workdir/input.root" "$skip"

# 5. Asking for more events than are left reads only those left.
read_back --tla-str infile="$workdir/input.root" --tla-code skip="$skip" \
  --tla-code events="$n" \
  --tla-str simout="$workdir/sim_over.root" --tla-str histo="$workdir/valid_over.root"
got=$(rntuple_entries "$workdir/sim_over.root")
[ "$got" = "$((n - skip))" ] || {
  echo "over-long read: expected $((n - skip)) events, got $got"
  exit 1
}

# Assert a full-simulation RNTuple actually tracked the file's primaries, i.e.
# the sim_particles field is non-empty across events (os._exit dodges a PyROOT
# teardown crash). Used to check the Geant4 re-simulation stages below.
cat >"$workdir/check_nonempty.py" <<'EOF'
import os
import sys

import ROOT

path, field = sys.argv[1], sys.argv[2]
reader = ROOT.RNTupleReader.Open("events", path)
view = reader.GetView[f"std::vector<SHiP::{sys.argv[3]}>"](field)
total = sum(view(i).size() for i in range(reader.GetNEntries()))
if total == 0:
    print(f"{field}: empty across all events")
os._exit(0 if total > 0 else 1)
EOF

# 6. Re-simulate the MC file through Geant4 (the file-driven particle gun): every
#    event is processed and the primaries are tracked (non-empty sim_particles).
phlex -c <(jsonnet \
  --tla-str infile="$workdir/input.root" \
  --tla-str simout="$workdir/g4_mc.root" \
  --tla-str histo="$workdir/g4_mc_valid.root" \
  "$workflows/file_read.jsonnet")
got=$(rntuple_entries "$workdir/g4_mc.root")
[ "$got" = "$n" ] || { echo "geant4 mc read: expected $n events, got $got"; exit 1; }
python3 "$workdir/check_nonempty.py" "$workdir/g4_mc.root" sim_particles SimParticle

# 7. Bad configurations stop the job with a clear message instead of ROOT's
#    own error: a `skip` past the end of the file, a product the input does
#    not have, and one that does not hold MCParticles. sim_particles is
#    simulation output; plane_particles replaces replaying it (see
#    docs/geant4_integration.md). The remaining arguments go to read.jsonnet.
expect_failure() {
  local name=$1 message=$2 out
  shift 2
  if out=$(read_back --tla-str simout="$workdir/bad_$name.root" \
    --tla-str histo="$workdir/bad_${name}_valid.root" "$@" 2>&1); then
    echo "$name: the job should have failed"
    exit 1
  fi
  grep -qF "$message" <<<"$out" || {
    echo "$name: unexpected error"
    echo "$out"
    exit 1
  }
}
expect_failure skip_past_end \
  "'skip' is $n but '$workdir/input.root' has only $n entries" \
  --tla-str infile="$workdir/input.root" --tla-code skip="$n"
expect_failure no_such_field "has no field 'no_such_field'" \
  --tla-str infile="$workdir/input.root" --tla-str product=no_such_field
expect_failure sim_particles \
  "field 'sim_particles' of '$workdir/g4_mc.root' is not a std::vector<SHiP::MCParticle>" \
  --tla-str infile="$workdir/g4_mc.root" --tla-str product=sim_particles

echo "file_source round-trip passed: read-all, skip offset with and without a"
echo "count, over-long count, Geant4 re-simulation and the bad configuration"
echo "errors all correct"
