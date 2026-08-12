#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# Merged hits: sd_mode 'merged' must write one hit per track and placement,
# holding what sd_mode 'scoring' spreads over one hit per step. The sensitive
# detector does not change how Geant4 steps, so with the same seeds the two
# runs see the same steps, and each merged hit can be checked against the
# scoring hits of its track and placement: the same energy deposit, at least
# their path length (merged also counts the steps that deposit nothing), and
# an entry no later than the first of them.
#
# Pions fired into the tungsten block of the builtin geometry shower there,
# and the shower crosses the five silicon planes behind it, numbered 0-4, so
# (track, plane) names a placement. An unknown sd_mode must stop the job.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
workflows="$here/../workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

n=5

cat >"$workdir/merged_hits.jsonnet" <<'EOF'
local lib = import 'lib.libsonnet';
{
  stage: lib.stage,
  driver: lib.driver(std.parseInt(std.extVar('events'))),
  sources: {
    field: lib.null_field,
    geometry: lib.builtin_geometry,
    gun: lib.pencil_gun { pdg: 211, p_min: 50.0, p_max: 50.0, seed: 12345 },
  },
  modules: {
    geant4: lib.geant4 { sd_mode: std.extVar('sd_mode'), seed: 12345 },
    output: lib.full_output(std.extVar('simout'), std.extVar('histo')),
  },
}
EOF

run() {
  local mode=$1
  (cd "$workdir" && phlex -j 1 -c <(jsonnet -J "$workflows" \
    --ext-str events="$n" \
    --ext-str sd_mode="$mode" \
    --ext-str simout="$workdir/$mode.root" \
    --ext-str histo="$workdir/$mode.histo.root" \
    "$workdir/merged_hits.jsonnet"))
}

run scoring
run merged

# os._exit avoids a spurious PyROOT teardown crash, and the readers and views
# are kept alive until then.
cat >"$workdir/compare.py" <<'EOF'
import math
import os
import sys
from collections import namedtuple

import ROOT

TEST_FIXTURE = 99
Hit = namedtuple("Hit", "track_id node pdg_code energy_deposit path_length time")


def hits(path):
    # The writer stores events in the order they finish, not by number. A
    # view's hits live in a buffer that the next entry overwrites, so copy
    # them out.
    reader = ROOT.RNTupleReader.Open("events", path)
    number = reader.GetView["std::uint64_t"]("event_number")
    view = reader.GetView["std::vector<SHiP::SimHit>"]("sim_hits")
    alive.extend([reader, number, view])
    return {
        int(number(i)): [
            Hit(
                h.track_id,
                h.geometry_node_id,
                h.pdg_code,
                h.energy_deposit,
                h.path_length,
                h.time,
            )
            for h in view(i)
            if h.detector_id == TEST_FIXTURE
        ]
        for i in range(reader.GetNEntries())
    }


def close(a, b):
    return math.isclose(a, b, rel_tol=1e-9, abs_tol=1e-15)


alive = []
scoring, merged = hits(sys.argv[1]), hits(sys.argv[2])
failures = []
if sorted(scoring) != sorted(merged):
    failures.append("the two runs wrote different events")

n_scoring = n_merged = multi_step = zero_deposit_steps = 0
for event in sorted(scoring.keys() & merged.keys()):
    s_hits, m_hits = scoring[event], merged[event]
    n_scoring += len(s_hits)
    n_merged += len(m_hits)

    groups = {}
    for h in s_hits:
        groups.setdefault((h.track_id, h.node), []).append(h)

    seen = {}
    for h in m_hits:
        key = (h.track_id, h.node)
        if key in seen:
            failures.append(f"event {event}: two merged hits for {key}")
        seen[key] = h
    if set(seen) != set(groups):
        failures.append(
            f"event {event}: merged hits for {len(seen)} (track, plane) pairs, "
            f"scoring hits for {len(groups)}"
        )
        continue

    for key, group in groups.items():
        m = seen[key]
        edep = sum(h.energy_deposit for h in group)
        path = sum(h.path_length for h in group)
        if not close(m.energy_deposit, edep):
            failures.append(
                f"event {event} {key}: merged deposit {m.energy_deposit}, "
                f"scoring {edep}"
            )
        if m.path_length < path * (1 - 1e-9):
            failures.append(
                f"event {event} {key}: merged path {m.path_length} is shorter "
                f"than the scoring steps' {path}"
            )
        if m.time > group[0].time * (1 + 1e-9):
            failures.append(
                f"event {event} {key}: merged entry at {m.time} ns, after the "
                f"first scoring step at {group[0].time} ns"
            )
        if m.pdg_code != group[0].pdg_code:
            failures.append(f"event {event} {key}: PDG code differs")
        multi_step += len(group) > 1
        zero_deposit_steps += m.path_length > path * (1 + 1e-9)

print(
    f"{n_scoring} scoring hits, {n_merged} merged hits; {multi_step} merged "
    f"hits from more than one step, {zero_deposit_steps} with steps that "
    "deposit nothing"
)
# Without hits that span several steps the checks above prove nothing.
if multi_step == 0:
    failures.append("no merged hit spans more than one step")
if zero_deposit_steps == 0:
    failures.append("no merged hit has a step that deposits nothing")
for f in failures[:20]:
    print("FAIL:", f)

sys.stdout.flush()
os._exit(1 if failures else 0)
EOF

python3 "$workdir/compare.py" "$workdir/scoring.root" "$workdir/merged.root"

out=$(run bogus 2>&1) && rc=0 || rc=$?
if [ "$rc" -eq 0 ] || ! grep -q "unknown sd_mode 'bogus'" <<<"$out"; then
  echo "FAIL: expected sd_mode 'bogus' to stop the job (exit $rc)"
  echo "$out"
  exit 1
fi
echo "unknown sd_mode: fails as expected"

echo "merged hits passed"
