#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# Provenance: the writer records how the job made the file in a "provenance"
# RNTuple next to the events one. Check the event counts for a complete job, a
# workflow that does not pass its event total on, filter_empty keeping every
# event and keeping none (also in the log), and a job that stops early; and the
# configuration, seeds, external files and PoT for a workflow that passes them
# on.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
workflows="$here/../workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

check="$here/check_provenance.py"
n=20

cat >"$workdir/gun.jsonnet" <<'EOF'
local lib = import 'lib.libsonnet';
local events = std.parseInt(std.extVar('events'));
local requested = if std.extVar('pass_total') == 'true' then events;
{
  stage: lib.stage,
  driver: lib.driver(events),
  sources: { gun: lib.gun },
  modules: {
    output: lib.mc_only_output(std.extVar('outfile'), std.extVar('outfile') + '.histo.root', requested),
  },
}
EOF

cat >"$workdir/filter.jsonnet" <<'EOF'
local lib = import 'lib.libsonnet';
local job = lib.events(std.parseInt(std.extVar('events')));
{
  stage: lib.stage,
  driver: job.driver,
  resources: {
    field: lib.null_field,
    geometry: lib.builtin_geometry,
  },
  sources: {
    gun: lib.gun { pdg: std.parseInt(std.extVar('pdg')) },
  },
  modules: {
    geant4: lib.geant4,
    output: job.full_output(std.extVar('outfile'), std.extVar('outfile') + '.histo.root') {
      filter_empty: true,
    },
  },
}
EOF

# The source runs out after 10 events, so the job stops short of the driver's 20.
cat >"$workdir/exhaust.jsonnet" <<'EOF'
local lib = import 'lib.libsonnet';
local job = lib.events(std.parseInt(std.extVar('events')));
{
  stage: lib.stage,
  driver: job.driver,
  sources: {
    pythia8: lib.pythia8 { parallel: true, num_threads: 2, num_events: 10 },
  },
  modules: {
    output: job.mc_only_output(std.extVar('outfile'), std.extVar('outfile') + '.histo.root'),
  },
}
EOF

run() { # $1 = workflow, $2 = output file, remaining = extra jsonnet flags
  local workflow=$1 outfile=$2
  shift 2
  phlex -c <(jsonnet -J "$workflows" --ext-str events="$n" \
    --ext-str outfile="$outfile" "$@" "$workdir/$workflow.jsonnet")
}

run gun "$workdir/complete.root" --ext-str pass_total=true
python3 "$check" "$workdir/complete.root" "$n" "$n" "$n"

run gun "$workdir/no_total.root" --ext-str pass_total=false
python3 "$check" "$workdir/no_total.root" null "$n" "$n"

# The end-of-job log line with the counts. Capture to a file rather than
# piping into grep -q: its early exit would kill phlex with SIGPIPE.
expect_log() { # $1 = log file, $2 = expected text
  grep -qF "$2" "$1" || {
    cat "$1"
    echo "FAIL: expected \"$2\" in the job output"
    exit 1
  }
}

# Muons always leave hits, so filter_empty keeps every event.
run filter "$workdir/kept.root" --ext-str pdg=13 >"$workdir/kept.log" 2>&1 || {
  cat "$workdir/kept.log"
  exit 1
}
python3 "$check" "$workdir/kept.root" "$n" "$n" "$n"
expect_log "$workdir/kept.log" "wrote $n event(s) to '$workdir/kept.root'"

# Neutrinos leave none, so it keeps no event, and the job warns.
run filter "$workdir/dropped.root" --ext-str pdg=14 >"$workdir/dropped.log" 2>&1 || {
  cat "$workdir/dropped.log"
  exit 1
}
python3 "$check" "$workdir/dropped.root" "$n" "$n" 0
expect_log "$workdir/dropped.log" "no events written to '$workdir/dropped.root': all $n had no hits"

# The whole configuration, the seed it sets (and a negative one it leaves
# out), an external file and the PoT.
echo "stand-in geometry" >"$workdir/geometry.db"
cat >"$workdir/recorded.jsonnet" <<'EOF2'
local lib = import 'lib.libsonnet';
local job = lib.events(std.parseInt(std.extVar('events')));
lib.with_run_info({
  stage: lib.stage,
  driver: job.driver,
  // A negative seed is left out of the record; the rest is still written.
  sources: { gun: lib.gun { seed: 4242, spare_seed: -1 } },
  modules: {
    output: job.mc_only_output(std.extVar('outfile'), std.extVar('outfile') + '.histo.root') {
      external_files: { geometry: std.extVar('geometry') },
      pot: 1e6,
    },
  },
})
EOF2

run recorded "$workdir/recorded.root" --ext-str geometry="$workdir/geometry.db"
python3 "$check" "$workdir/recorded.root" "$n" "$n" "$n" --config --pot 1e6 \
  --seed gun=4242 --external geometry="$workdir/geometry.db"

if run exhaust "$workdir/early.root" 2>"$workdir/early.log"; then
  echo "FAIL: expected the job to stop early, but phlex succeeded"
  exit 1
fi
python3 "$check" --incomplete "$workdir/early.root" "$n" || {
  cat "$workdir/early.log"
  exit 1
}

echo "provenance passed: counts correct for complete, filtered and stopped jobs; configuration, seeds, external files and PoT recorded"
