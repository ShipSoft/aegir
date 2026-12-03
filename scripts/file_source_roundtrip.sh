#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# file_source round-trip: write an RNTuple of MCParticles, then read it back
# through file_source + Geant4 and check that
#   - count_entries.py reports the written event count (the read-all helper),
#   - reading the whole file processes every event,
#   - the `skip` offset starts at the requested entry and processes exactly the
#     requested number of events, serving the correct entries,
#   - a `product` naming a field the file does not have, or one that does not
#     hold MCParticles, fails clearly,
#   - requesting more events than remain in the file (n_entries - skip) fails
#     loudly with an input exhaustion error.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
workflows="$here/../workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

n=8       # events written to the input file
skip=3    # offset for the second read
nread=5   # events processed in the offset read (n - skip)

# A read workflow with a parameterised skip, so the offset can be exercised
# (the committed file_read.jsonnet fixes skip to 0). This reads the file back
# and re-writes the MCParticles (mc_only), exercising file_source without
# depending on Geant4/geometry/field, so the check is fast and deterministic.
cat >"$workdir/read.jsonnet" <<'EOF'
local n_events = std.parseInt(std.extVar('events'));
{
  stage: 'simulation',
  driver: { cpp: 'generate_layers', layers: { event: { total: n_events } } },
  sources: {
    input: {
      cpp: 'file_source',
      input_file: std.extVar('infile'),
      product: 'mc_particles',
      skip: std.parseInt(std.extVar('skip')),
    },
  },
  modules: {
    output: {
      cpp: 'sim_output_module',
      mode: 'mc_only',
      rntuple_file: std.extVar('simout'),
      n_events_requested: n_events,
      histo_file: std.extVar('histo'),
    },
  },
}
EOF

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

# 2. The count helper reports the written event count (drives read-all).
count=$(python3 "$here/count_entries.py" "$workdir/input.root")
[ "$count" = "$n" ] || { echo "count_entries: expected $n, got $count"; exit 1; }

# 3. Read the whole file back (mc_only); every event is processed.
phlex -c <(jsonnet \
  --ext-str events="$count" \
  --ext-str infile="$workdir/input.root" \
  --ext-str skip=0 \
  --ext-str simout="$workdir/sim_all.root" \
  --ext-str histo="$workdir/valid_all.root" \
  "$workdir/read.jsonnet")
got=$(python3 "$here/count_entries.py" "$workdir/sim_all.root")
[ "$got" = "$n" ] || { echo "read-all: expected $n events, got $got"; exit 1; }

# 4. Read from an offset; exactly nread events, starting at entry `skip`.
phlex -c <(jsonnet \
  --ext-str events="$nread" \
  --ext-str infile="$workdir/input.root" \
  --ext-str skip="$skip" \
  --ext-str simout="$workdir/sim_skip.root" \
  --ext-str histo="$workdir/valid_skip.root" \
  "$workdir/read.jsonnet")
got=$(python3 "$here/count_entries.py" "$workdir/sim_skip.root")
[ "$got" = "$nread" ] || { echo "offset read: expected $nread events, got $got"; exit 1; }

# 5. The offset read served the correct entries.
python3 "$workdir/check_offset.py" "$workdir/sim_skip.root" "$workdir/input.root" "$skip"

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
  --ext-str events="$n" \
  --ext-str infile="$workdir/input.root" \
  --ext-str simout="$workdir/g4_mc.root" \
  --ext-str histo="$workdir/g4_mc_valid.root" \
  "$workflows/file_read.jsonnet")
got=$(python3 "$here/count_entries.py" "$workdir/g4_mc.root")
[ "$got" = "$n" ] || { echo "geant4 mc read: expected $n events, got $got"; exit 1; }
python3 "$workdir/check_nonempty.py" "$workdir/g4_mc.root" sim_particles SimParticle

# 7. A product the input does not have, or one that does not hold
#    MCParticles, stops the job with a clear message instead of ROOT's own
#    error. sim_particles is simulation output; plane_particles replaces
#    replaying it (see docs/geant4_integration.md).
expect_bad_product() {
  local product=$1 infile=$2 message=$3 out
  sed "s/product: 'mc_particles'/product: '$product'/" "$workdir/read.jsonnet" \
    >"$workdir/read_$product.jsonnet"
  if out=$(phlex -c <(jsonnet \
    --ext-str events=1 --ext-str skip=0 \
    --ext-str infile="$infile" \
    --ext-str simout="$workdir/bad_$product.root" \
    --ext-str histo="$workdir/bad_${product}_valid.root" \
    "$workdir/read_$product.jsonnet") 2>&1); then
    echo "product '$product': the job should have failed"
    exit 1
  fi
  grep -qF "$message" <<<"$out" || {
    echo "product '$product': unexpected error"
    echo "$out"
    exit 1
  }
}
expect_bad_product no_such_field "$workdir/input.root" \
  "has no field 'no_such_field'"
expect_bad_product sim_particles "$workdir/g4_mc.root" \
  "field 'sim_particles' of '$workdir/g4_mc.root' is not a std::vector<SHiP::MCParticle>"

# 8. Requesting more events than remain in the file (n_entries - skip) must
#    fail loudly with an exhaustion error instead of emitting empty events.
expect_exhausted() {
  local label=$1 events=$2 skip_val=$3 out
  if out=$(phlex -c <(jsonnet \
    --ext-str events="$events" --ext-str skip="$skip_val" \
    --ext-str infile="$workdir/input.root" \
    --ext-str simout="$workdir/exhaust_${label}.root" \
    --ext-str histo="$workdir/exhaust_${label}_valid.root" \
    "$workdir/read.jsonnet") 2>&1); then
    echo "exhaustion ($label): the job should have failed"
    exit 1
  fi
  grep -qF "file_source: input exhausted" <<<"$out" || {
    echo "exhaustion ($label): unexpected error"
    echo "$out"
    exit 1
  }
}
expect_exhausted past_end $((n + 1)) 0
expect_exhausted past_end_with_skip $((nread + 1)) "$skip"

echo "file_source round-trip passed: count helper, read-all, skip offset,"
echo "Geant4 re-simulation, bad product errors, and exhaustion all correct"
