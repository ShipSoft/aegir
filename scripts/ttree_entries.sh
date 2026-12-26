#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# ttree_entries driver: the driver GENIE input uses (lib.genie_input). The
# driver only counts entries, so it is checked on a TTree with no branches,
# with the particle gun as the source; there is no GENIE file to test with.
# Checks that the job runs one event per entry from `skip` to the end, or
# `events` of them, that an empty file runs no events, and that a `skip` past
# the end and a missing tree stop the job with a clear message.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=scripts/test_helpers.sh
source "$here/test_helpers.sh"
workflows="$here/../workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

n=5

# A tree with n entries, and an empty one.
python3 - "$workdir" "$n" <<'EOF'
import sys

import ROOT

for name, entries in (("tree", int(sys.argv[2])), ("empty", 0)):
    f = ROOT.TFile.Open(f"{sys.argv[1]}/{name}.root", "RECREATE")
    t = ROOT.TTree("gRooTracker", "entries only")
    for _ in range(entries):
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
  modules: { output: lib.mc_only_output(out, out + '.histo.root') },
}
EOF

# Run the job writing to $workdir/$1.root; the other arguments are top-level
# arguments of run.jsonnet. Prints the number of events written. Returns 2,
# with the job's log on stderr, if phlex fails, and 3 if the output cannot be
# read.
events_run() {
  local name=$1
  shift
  phlex -c <(jsonnet -J "$workflows" --tla-str file="$workdir/tree.root" \
    --tla-str out="$workdir/$name.root" "$@" "$workdir/run.jsonnet") \
    >"$workdir/$name.log" 2>&1 || {
    cat "$workdir/$name.log" >&2
    return 2
  }
  rntuple_entries "$workdir/$name.root" || return 3
}

# expect <what> <want> <name> [run.jsonnet arguments...]
expect() {
  local what=$1 want=$2 got status=0
  shift 2
  got=$(events_run "$@") || status=$?
  case $status in
    0) ;;
    2) echo "$what: the job failed"; exit 1 ;;
    *) echo "$what: could not count the events in the output"; exit 1 ;;
  esac
  [ "$got" = "$want" ] || { echo "$what: expected $want events, got $got"; exit 1; }
}

expect "whole tree" "$n" all
expect "from entry 2" 3 tail --tla-code skip=2
expect "2 from entry 2" 2 capped --tla-code skip=2 --tla-code events=2
expect "more than are left" 3 over --tla-code skip=2 --tla-code events=10
# An empty file, as an earlier stage that drops empty events can write, runs
# no events instead of failing the job.
expect "empty tree" 0 empty_run --tla-str file="$workdir/empty.root"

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
