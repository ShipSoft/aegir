#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# Per-particle weights: Geant4 must carry the weight of each input MCParticle
# to its SimParticle and to every particle descending from it. The input has
# two muons per event with different weights, as in FairShip muon-background
# samples, and none of them 1, the default.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
workflows="$here/../workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

n=4  # events in the input file

cat >"$workdir/make_input.py" <<'PY'
import os
import sys

import ROOT

out, n = sys.argv[1], int(sys.argv[2])
model = ROOT.RNTupleModel.Create()
model.MakeField["std::vector<SHiP::MCParticle>"]("mc_particles")
writer = ROOT.RNTupleWriter.Recreate(ROOT.std.move(model), "events", out)
entry = writer.CreateEntry()
for i in range(n):
    particles = entry["mc_particles"]
    particles.clear()
    for pdg, weight in ((13, 0.25), (-13, 4.0)):
        p = ROOT.SHiP.MCParticle()
        p.pdg_code = pdg
        p.vertex[2] = -500.0
        p.momentum[2] = 10.0 + i
        p.energy = 10.0 + i
        p.status = 1
        p.weight = weight
        particles.push_back(p)
    writer.Fill(entry)
del writer  # flushes and closes the file
os._exit(0)
PY

# Every primary SimParticle has its muon's weight, and every other one the
# weight of its parent, so each carries the weight of the primary it descends
# from. Secondaries whose parent was not recorded are checked against the set
# of input weights.
cat >"$workdir/check.py" <<'PY'
import os
import sys

import ROOT

weights = {13: 0.25, -13: 4.0}
reader = ROOT.RNTupleReader.Open("events", sys.argv[1])
view = reader.GetView["std::vector<SHiP::SimParticle>"]("sim_particles")
errors, n_primaries, n_secondaries = [], 0, 0
for i in range(reader.GetNEntries()):
    particles = list(view(i))
    by_track = {p.track_id: p for p in particles}
    for p in particles:
        if p.parent_id == 0:
            n_primaries += 1
            want = weights.get(p.pdg_code)
        else:
            n_secondaries += 1
            parent = by_track.get(p.parent_id)
            want = parent.weight if parent is not None else None
            if want is None and p.weight not in weights.values():
                errors.append(f"entry {i}: track {p.track_id} weight {p.weight}")
                continue
        if want is not None and p.weight != want:
            errors.append(f"entry {i}: track {p.track_id} weight {p.weight}, expected {want}")
if n_primaries != 2 * reader.GetNEntries() or n_secondaries == 0:
    errors.append(f"{n_primaries} primaries and {n_secondaries} secondaries")
for e in errors[:10]:
    print(e)
sys.stdout.flush()
os._exit(1 if errors else 0)
PY

python3 "$workdir/make_input.py" "$workdir/input.root" "$n"
phlex -c <(jsonnet -J "$workflows" \
  --ext-str events="$n" \
  --ext-str infile="$workdir/input.root" \
  --ext-str simout="$workdir/sim.root" \
  --ext-str histo="$workdir/valid.root" \
  "$workflows/file_read.jsonnet")
python3 "$workdir/check.py" "$workdir/sim.root"

echo "particle weight passed: every SimParticle carries the weight of the"
echo "primary it descends from"
