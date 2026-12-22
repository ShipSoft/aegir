#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# ttree_entries driver: the driver GENIE input uses (lib.genie_input). The
# driver only counts entries, so it is checked on a TTree with no branches,
# with the particle gun as the source; there is no GENIE file to test with.
# Checks that the job runs one event per entry from `skip` to the end, or
# `events` of them, and that a `skip` past the end and a missing tree stop
# the job with a clear message.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=scripts/test_helpers.sh
source "$here/test_helpers.sh"
workflows="$here/../workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

n=5

python3 - "$workdir/tree.root" "$n" <<'EOF'
import sys

import ROOT

f = ROOT.TFile.Open(sys.argv[1], "RECREATE")
t = ROOT.TTree("gRooTracker", "entries only")
for _ in range(int(sys.argv[2])):
    t.Fill()
t.Write()
f.Close()
EOF

cat >"$workdir/run.jsonnet" <<'EOF'
local lib = import 'lib.libsonnet';
function(file, out, skip=0, events=null, tree='gRooTracker') {
  stage: lib.stage,
  driver: lib.genie_input(file, skip, events, tree).driver,
  sources: { gun: lib.gun },
  modules: { output: lib.mc_only_output(out, out + '.histo.root', events) },
}
EOF

# Run the job writing to $workdir/$1.root; the other arguments are top-level
# arguments of run.jsonnet. Prints the number of events written. Fails, with
# the job's log on stderr, if phlex does.
events_run() {
  local name=$1
  shift
  phlex -c <(jsonnet -J "$workflows" --tla-str file="$workdir/tree.root" \
    --tla-str out="$workdir/$name.root" "$@" "$workdir/run.jsonnet") \
    >"$workdir/$name.log" 2>&1 || {
    cat "$workdir/$name.log" >&2
    return 1
  }
  rntuple_entries "$workdir/$name.root"
}

# expect <what> <want> <name> [run.jsonnet arguments...]
expect() {
  local what=$1 want=$2 got
  shift 2
  got=$(events_run "$@") || { echo "$what: the job failed"; exit 1; }
  [ "$got" = "$want" ] || { echo "$what: expected $want events, got $got"; exit 1; }
}

expect "whole tree" "$n" all
expect "from entry 2" 3 tail --tla-code skip=2
expect "2 from entry 2" 2 capped --tla-code skip=2 --tla-code events=2
expect "more than are left" 3 over --tla-code skip=2 --tla-code events=10

expect_failure() {
  local name=$1 message=$2 out
  shift 2
  if out=$(phlex -c <(jsonnet -J "$workflows" --tla-str file="$workdir/tree.root" \
    --tla-str out="$workdir/$name.root" "$@" "$workdir/run.jsonnet") 2>&1); then
    echo "$name: the job should have failed"
    exit 1
  fi
  grep -qF "$message" <<<"$out" || {
    echo "$name: unexpected error"
    echo "$out"
    exit 1
  }
}
expect_failure skip_past_end "'skip' is $n but '$workdir/tree.root' has only $n entries" \
  --tla-code skip="$n"
expect_failure no_tree "no TTree 'nope' in '$workdir/tree.root'" --tla-str tree=nope

echo "ttree_entries passed: whole tree, skip, events, over-long count and errors"
