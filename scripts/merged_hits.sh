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
# Two geometries, each run in both modes:
#   - builtin: pions fired into the tungsten block shower there, and the
#     shower crosses the five silicon planes behind it, numbered 0-4;
#   - shared_ids: a GDML file written below places one silicon volume in two
#     holders, both times with copy number 0, so the two placements share
#     geometry_node_id 0. Merging must still keep them apart, which a key on
#     geometry_node_id would not.
# A placement is told apart in the scoring hits by its node id and by where
# along z the hit is: every placement here is at least 1 m from the next.
# An unknown sd_mode must stop the job.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
workflows="$here/../workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

n=5

cat >"$workdir/shared_ids.gdml" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<gdml>
  <define/>
  <materials/>
  <solids>
    <box name="WorldBox" x="4000" y="4000" z="8000" lunit="mm"/>
    <box name="HolderBox" x="1200" y="1200" z="100" lunit="mm"/>
    <box name="DetBox" x="1000" y="1000" z="5" lunit="mm"/>
  </solids>
  <structure>
    <volume name="Det">
      <materialref ref="G4_Si"/>
      <solidref ref="DetBox"/>
    </volume>
    <volume name="Holder">
      <materialref ref="G4_AIR"/>
      <solidref ref="HolderBox"/>
      <physvol name="Det_pv" copynumber="0">
        <volumeref ref="Det"/>
      </physvol>
    </volume>
    <volume name="World">
      <materialref ref="G4_AIR"/>
      <solidref ref="WorldBox"/>
      <physvol name="Holder_1" copynumber="1">
        <volumeref ref="Holder"/>
        <position name="Holder_1_pos" z="1000" unit="mm"/>
      </physvol>
      <physvol name="Holder_2" copynumber="2">
        <volumeref ref="Holder"/>
        <position name="Holder_2_pos" z="2000" unit="mm"/>
      </physvol>
    </volume>
  </structure>
  <setup name="Default" version="1.0">
    <world ref="World"/>
  </setup>
</gdml>
EOF

cat >"$workdir/merged_hits.jsonnet" <<'EOF'
local lib = import 'lib.libsonnet';
local geometries = {
  builtin: lib.builtin_geometry,
  shared_ids: {
    cpp: 'geometry_gdml_provider',
    gdml_file: std.extVar('gdml'),
    sensitive_volumes: [{ pattern: 'Det', detector: 'test_fixture' }],
  },
};
{
  stage: lib.stage,
  driver: lib.driver(std.parseInt(std.extVar('events'))),
  resources: {
    field: lib.null_field,
    geometry: geometries[std.extVar('geometry')],
  },
  sources: {
    gun: lib.pencil_gun { pdg: 211, p_min: 50.0, p_max: 50.0, seed: 12345 },
  },
  modules: {
    geant4: lib.geant4 { sd_mode: std.extVar('sd_mode'), seed: 12345 },
    output: lib.full_output(std.extVar('simout'), std.extVar('histo')),
  },
}
EOF

# run <geometry> <sd_mode>: writes $workdir/<geometry>_<sd_mode>.root, and
# the job's output to <geometry>_<sd_mode>.log as well as to the terminal.
run() {
  local geometry=$1 mode=$2
  (cd "$workdir" && phlex -j 1 -c <(jsonnet -J "$workflows" \
    --ext-str events="$n" \
    --ext-str geometry="$geometry" \
    --ext-str gdml="$workdir/shared_ids.gdml" \
    --ext-str sd_mode="$mode" \
    --ext-str simout="$workdir/${geometry}_$mode.root" \
    --ext-str histo="$workdir/${geometry}_$mode.histo.root" \
    "$workdir/merged_hits.jsonnet")) 2>&1 | tee "$workdir/${geometry}_$mode.log"
}

# os._exit avoids a spurious PyROOT teardown crash, and the readers and views
# are kept alive until then.
cat >"$workdir/compare.py" <<'EOF'
import math
import os
import sys
from collections import namedtuple

import ROOT

TEST_FIXTURE = 99
Hit = namedtuple(
    "Hit", "track_id node z pdg_code energy_deposit path_length time"
)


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
                h.position[2],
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


def placement(h):
    # The node id, and the metre along z the hit is in: placements here are
    # at least 1 m apart, so this tells apart two that share a node id.
    return (h.track_id, h.node, round(h.z / 1000.0))


def close(a, b):
    return math.isclose(a, b, rel_tol=1e-9, abs_tol=1e-15)


alive = []
geometry = sys.argv[3]
scoring, merged = hits(sys.argv[1]), hits(sys.argv[2])
failures = []
if sorted(scoring) != sorted(merged):
    failures.append("the two runs wrote different events")

n_scoring = n_merged = multi_step = zero_deposit_steps = shared = 0
for event in sorted(scoring.keys() & merged.keys()):
    s_hits, m_hits = scoring[event], merged[event]
    n_scoring += len(s_hits)
    n_merged += len(m_hits)

    groups = {}
    for h in s_hits:
        groups.setdefault(placement(h), []).append(h)

    seen = {}
    for h in m_hits:
        key = placement(h)
        if key in seen:
            failures.append(f"event {event}: two merged hits for {key}")
        seen[key] = h
    if set(seen) != set(groups):
        failures.append(
            f"event {event}: merged hits for {len(seen)} (track, placement) "
            f"pairs, scoring hits for {len(groups)}"
        )
        continue

    # Merged hits of one track in two placements that share a node id.
    by_node = {}
    for track, node, _ in seen:
        by_node[(track, node)] = by_node.get((track, node), 0) + 1
    shared += sum(1 for count in by_node.values() if count > 1)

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
    f"{geometry}: {n_scoring} scoring hits, {n_merged} merged hits; "
    f"{multi_step} merged hits from more than one step, {zero_deposit_steps} "
    f"with steps that deposit nothing, {shared} tracks with hits in two "
    "placements that share a node id"
)
# Without what each geometry is there for, the checks above prove nothing.
if geometry == "builtin":
    if multi_step == 0:
        failures.append("no merged hit spans more than one step")
    if zero_deposit_steps == 0:
        failures.append("no merged hit has a step that deposits nothing")
elif shared == 0:
    failures.append("no track has hits in both placements that share a node id")
for f in failures[:20]:
    print("FAIL:", f)

sys.stdout.flush()
os._exit(1 if failures else 0)
EOF

for geometry in builtin shared_ids; do
  run "$geometry" scoring
  run "$geometry" merged
  python3 "$workdir/compare.py" "$workdir/${geometry}_scoring.root" \
    "$workdir/${geometry}_merged.root" "$geometry"
done

# The two placements must really share their id: the geometry check warns.
if ! grep -q "placements share an id" "$workdir/shared_ids_merged.log"; then
  echo "FAIL: the shared_ids geometry did not warn about a shared node id"
  exit 1
fi

out=$(run builtin bogus 2>&1) && rc=0 || rc=$?
if [ "$rc" -eq 0 ] || ! grep -q "unknown sd_mode 'bogus'" <<<"$out"; then
  echo "FAIL: expected sd_mode 'bogus' to stop the job (exit $rc)"
  echo "$out"
  exit 1
fi
echo "unknown sd_mode: fails as expected"

echo "merged hits passed"
