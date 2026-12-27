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
#
# Both geometries also run with merge_across_tracks, at -j 1 and at -j 4.
# Each placement must then hold one hit, with the deposit its per-track
# merged hits add up to, the track id and PDG code of the one with the
# largest deposit, and the same hits in the same order at both thread counts.
#
# A third geometry, two_detectors, alternates planes of two detectors along
# the beam (A, B, A, B), so a track's first steps interleave the two. Merged
# hits must still come out in the order of their first step, across
# detectors: the order in which their placements first show up in the
# scoring hits, which are written step by step.
#
# An unknown sd_mode must stop the job, and so must merge_across_tracks
# without sd_mode 'merged'.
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

cat >"$workdir/two_detectors.gdml" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<gdml>
  <define/>
  <materials/>
  <solids>
    <box name="WorldBox" x="4000" y="4000" z="8000" lunit="mm"/>
    <box name="PlaneBox" x="1000" y="1000" z="5" lunit="mm"/>
  </solids>
  <structure>
    <volume name="DetA">
      <materialref ref="G4_Si"/>
      <solidref ref="PlaneBox"/>
    </volume>
    <volume name="DetB">
      <materialref ref="G4_Si"/>
      <solidref ref="PlaneBox"/>
    </volume>
    <volume name="World">
      <materialref ref="G4_AIR"/>
      <solidref ref="WorldBox"/>
      <physvol name="A_0" copynumber="0">
        <volumeref ref="DetA"/>
        <position name="A_0_pos" z="1000" unit="mm"/>
      </physvol>
      <physvol name="B_0" copynumber="0">
        <volumeref ref="DetB"/>
        <position name="B_0_pos" z="1500" unit="mm"/>
      </physvol>
      <physvol name="A_1" copynumber="1">
        <volumeref ref="DetA"/>
        <position name="A_1_pos" z="2000" unit="mm"/>
      </physvol>
      <physvol name="B_1" copynumber="1">
        <volumeref ref="DetB"/>
        <position name="B_1_pos" z="2500" unit="mm"/>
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
  two_detectors: {
    cpp: 'geometry_gdml_provider',
    gdml_file: std.extVar('gdml_two'),
    sensitive_volumes: [
      { pattern: 'DetA', detector: 'test_fixture' },
      { pattern: 'DetB', detector: 'TimingDetector' },
    ],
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
    geant4: lib.geant4 {
      sd_mode: std.extVar('sd_mode'),
      merge_across_tracks: std.extVar('across') == 'true',
      seed: 12345,
    },
    output: lib.full_output(std.extVar('simout'), std.extVar('histo')),
  },
}
EOF

# run <geometry> <sd_mode> [<name> <merge_across_tracks> <threads>]: writes
# $workdir/<geometry>_<name>.root, and the job's output to
# <geometry>_<name>.log as well as to the terminal. The name defaults to the
# sd_mode, merge_across_tracks to false and the threads to 1.
run() {
  local geometry=$1 mode=$2 name=${3:-$2} across=${4:-false} threads=${5:-1}
  (cd "$workdir" && phlex -j "$threads" -c <(jsonnet -J "$workflows" \
    --ext-str events="$n" \
    --ext-str geometry="$geometry" \
    --ext-str gdml="$workdir/shared_ids.gdml" \
    --ext-str gdml_two="$workdir/two_detectors.gdml" \
    --ext-str sd_mode="$mode" \
    --ext-str across="$across" \
    --ext-str simout="$workdir/${geometry}_$name.root" \
    --ext-str histo="$workdir/${geometry}_$name.histo.root" \
    "$workdir/merged_hits.jsonnet")) 2>&1 | tee "$workdir/${geometry}_$name.log"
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

# merge_across_tracks, checked against the per-track merged hits of the same
# events, which the sensitive detector does not change. Geant4 seeds each
# event from its event number, so the -j 4 run must write the same hits, in
# the same order, as the -j 1 run.
cat >"$workdir/compare_across.py" <<'EOF'
import math
import os
import sys
from collections import namedtuple

import ROOT

TEST_FIXTURE = 99
Hit = namedtuple(
    "Hit", "track_id node x y z pdg_code energy_deposit path_length time"
)


def hits(path):
    # As in compare.py: copy the hits out of the view's buffer.
    reader = ROOT.RNTupleReader.Open("events", path)
    number = reader.GetView["std::uint64_t"]("event_number")
    view = reader.GetView["std::vector<SHiP::SimHit>"]("sim_hits")
    alive.extend([reader, number, view])
    return {
        int(number(i)): [
            Hit(
                h.track_id,
                h.geometry_node_id,
                h.position[0],
                h.position[1],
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
    # As in compare.py, without the track.
    return (h.node, round(h.z / 1000.0))


alive = []
geometry = sys.argv[4]
merged, across = hits(sys.argv[1]), hits(sys.argv[2])
across_mt = hits(sys.argv[3])
failures = []
if sorted(merged) != sorted(across):
    failures.append("the per-track and across-track runs wrote different events")
if across != across_mt:
    failures.append("the -j 1 and -j 4 runs wrote different hits")

n_merged = n_across = multi_track = led_by_later = shared = 0
for event in sorted(merged.keys() & across.keys()):
    m_hits, a_hits = merged[event], across[event]
    n_merged += len(m_hits)
    n_across += len(a_hits)

    # The per-track hits of each placement, in the order of their first step.
    groups = {}
    for h in m_hits:
        groups.setdefault(placement(h), []).append(h)

    seen = {}
    for h in a_hits:
        key = placement(h)
        if key in seen:
            failures.append(f"event {event}: two hits for placement {key}")
        seen[key] = h
    if set(seen) != set(groups):
        failures.append(
            f"event {event}: across-track hits for {len(seen)} placements, "
            f"per-track hits for {len(groups)}"
        )
        continue

    nodes = [node for node, _ in seen]
    shared += len(nodes) - len(set(nodes))

    for key, group in groups.items():
        a = seen[key]
        edep = sum(h.energy_deposit for h in group)
        path = sum(h.path_length for h in group)
        if not math.isclose(a.energy_deposit, edep, rel_tol=1e-9, abs_tol=1e-15):
            failures.append(
                f"event {event} {key}: deposit {a.energy_deposit}, per-track "
                f"sum {edep}"
            )
        # A track that deposits nothing gets no per-track hit, but its steps
        # still count towards the across-track path length.
        if a.path_length < path * (1 - 1e-9):
            failures.append(
                f"event {event} {key}: path {a.path_length} is shorter than "
                f"the per-track hits' {path}"
            )
        # The leader: the largest deposit, the lower track id on a tie.
        top = max(h.energy_deposit for h in group)
        leader = min(
            (h for h in group if h.energy_deposit == top), key=lambda h: h.track_id
        )
        if (a.track_id, a.pdg_code) != (leader.track_id, leader.pdg_code):
            failures.append(
                f"event {event} {key}: hit has track {a.track_id} (PDG "
                f"{a.pdg_code}), the largest deposit is track "
                f"{leader.track_id} (PDG {leader.pdg_code})"
            )
        multi_track += len(group) > 1
        led_by_later += leader is not group[0]

print(
    f"{geometry}: {n_merged} per-track merged hits, {n_across} across-track "
    f"hits; {multi_track} placements with more than one track, "
    f"{led_by_later} led by a track other than the first there, {shared} "
    "hits in a placement that shares its node id with another"
)
# Without what each geometry is there for, the checks above prove nothing.
if geometry == "builtin":
    if multi_track == 0:
        failures.append("no placement has more than one track")
    if led_by_later == 0:
        failures.append("no placement is led by a track that came later")
elif shared == 0:
    failures.append("no hits in both placements that share a node id")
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
  run "$geometry" merged across true 1
  run "$geometry" merged across_mt true 4
  python3 "$workdir/compare_across.py" "$workdir/${geometry}_merged.root" \
    "$workdir/${geometry}_across.root" "$workdir/${geometry}_across_mt.root" \
    "$geometry"
done

# Merged hits across two detectors: the order of their first step.
cat >"$workdir/compare_order.py" <<'EOF'
import os
import sys

import ROOT


def placements(path):
    # Each event's hits as (detector, track, node, half metre along z), in
    # the order they were written. Planes here are 0.5 m apart.
    reader = ROOT.RNTupleReader.Open("events", path)
    number = reader.GetView["std::uint64_t"]("event_number")
    view = reader.GetView["std::vector<SHiP::SimHit>"]("sim_hits")
    alive.extend([reader, number, view])
    return {
        int(number(i)): [
            (h.detector_id, h.track_id, h.geometry_node_id, round(h.position[2] / 500.0))
            for h in view(i)
        ]
        for i in range(reader.GetNEntries())
    }


alive = []
scoring, merged = placements(sys.argv[1]), placements(sys.argv[2])
failures = []
if sorted(scoring) != sorted(merged):
    failures.append("the two runs wrote different events")
interleaved = 0
for event in sorted(scoring.keys() & merged.keys()):
    # dict keeps the first appearance of each placement, in step order.
    first = list(dict.fromkeys(scoring[event]))
    if merged[event] != first:
        failures.append(
            f"event {event}: merged hits are not in the order of their first step"
        )
    detectors = [d for d, *_ in first]
    interleaved += any(
        a != b and b != c and a == c for a, b, c in zip(detectors, detectors[1:], detectors[2:])
    )
print(f"two_detectors: {interleaved} events whose first steps interleave the detectors")
# Without interleaved detectors, grouping the hits by detector passes too.
if interleaved == 0:
    failures.append("no event interleaves the two detectors")
for f in failures[:20]:
    print("FAIL:", f)

sys.stdout.flush()
os._exit(1 if failures else 0)
EOF

run two_detectors scoring
run two_detectors merged
python3 "$workdir/compare_order.py" "$workdir/two_detectors_scoring.root" \
  "$workdir/two_detectors_merged.root"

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

out=$(run builtin scoring scoring_across true 2>&1) && rc=0 || rc=$?
if [ "$rc" -eq 0 ] ||
  ! grep -q "merge_across_tracks needs sd_mode 'merged'" <<<"$out"; then
  echo "FAIL: expected merge_across_tracks with sd_mode 'scoring' to stop" \
    "the job (exit $rc)"
  echo "$out"
  exit 1
fi
echo "merge_across_tracks without sd_mode 'merged': fails as expected"

echo "merged hits passed"
