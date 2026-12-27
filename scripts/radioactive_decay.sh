#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# geant4_module's radioactive_decay switch: protons on the builtin tungsten
# target leave unstable nuclei. With radioactive_decay: false, decays later than
# 1 ms must be gone, while isomers that decay sooner still do. Atomic
# fluorescence after the photoelectric effect must stay as well: Geant4's
# radioactive decay constructor makes it ignore the production cuts, so a switch
# that dropped that constructor would change the EM physics.
# The 1 ms count from the start of the event: a third run moves every event
# into the spill (beam_spot with keep_time, up to 1 s), and its early decays
# must stay.
set -uo pipefail

workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

# Runs with the geant4 settings $2 (Jsonnet fields) and writes $1.root. With
# $3 = spill, the events pass through beam_spot with keep_time first.
run() {
  local spill=""
  if [ "${3:-}" = spill ]; then
    spill="beam_spot: { cpp: 'beam_spot_module', keep_time: true, seed: 3 },"
    set -- "$1" "$2, particles_from: 'beam_spot'"
  fi
  cat >"$workdir/$1.jsonnet" <<EOF
{
  stage: 'simulation',
  driver: {
    cpp: 'generate_layers',
    layers: { event: { total: 50 } },
  },
  resources: {
    geometry: { cpp: 'geometry_builtin_provider' },
    field: { cpp: 'field_null_provider' },
  },
  sources: {
    gun: {
      cpp: 'particle_gun_source',
      pdg: 2212,
      p_min: 20.0,
      p_max: 20.0,
      max_theta: 0.0,
      vertex_z: -2000.0,
      seed: 1,
    },
  },
  modules: {
    $spill
    geant4: { cpp: 'geant4_module', seed: 1, $2 },
    output: {
      cpp: 'sim_output_module',
      mode: 'full',
      rntuple_file: '$workdir/$1.root',
      histo_file: '$workdir/$1_histo.root',
    },
  },
}
EOF
  if ! out=$(phlex -c <(jsonnet "$workdir/$1.jsonnet") 2>&1); then
    echo "FAIL ($1): phlex failed"
    echo "$out"
    exit 1
  fi
}

run default ""
run off "radioactive_decay: false"
run spill "radioactive_decay: false" spill

python3 - "$workdir/default.root" "$workdir/off.root" "$workdir/spill.root" <<'EOF'
import sys

import ROOT

# Geant4 process sub-types (G4EmProcessSubType.hh, G4HadronicProcessType.hh).
PHOTOELECTRIC = 12
RADIOACTIVE_DECAY = 210
LATE_NS = 1e6
PHOTON = 22


def count(path):
    """Late and early decay products, and fluorescence photons in the file."""
    p = "sim_particles"
    # Times since the start of the event, its primaries' earliest time.
    events = ROOT.RDataFrame("events", path).Define(
        "t0", f"Min({p}.time[{p}.parent_id == 0])"
    )
    decay = f"{p}.creator_process == {RADIOACTIVE_DECAY}"
    selections = (
        f"{decay} && {p}.time - t0 > {LATE_NS}",
        f"{decay} && {p}.time - t0 <= {LATE_NS}",
        f"{p}.creator_process == {PHOTOELECTRIC} && {p}.pdg_code == {PHOTON}",
    )
    sums = [events.Define("n", f"Sum({s})").Sum("n") for s in selections]
    return [int(s.GetValue()) for s in sums]


default, off, spill = map(count, sys.argv[1:])
print("late decay products, early ones, fluorescence photons: "
      f"{default} by default, {off} when off, {spill} when off in the spill")
if default[0] == 0:
    sys.exit("FAIL: no late decays by default, so the test shows nothing")
if off[0] != 0:
    sys.exit("FAIL: radioactive_decay: false left late decays")
# The runs' random numbers differ, so only the sizes are comparable. The number
# of early decays varies by about 90% from event to event, so with far fewer
# events than the 50 here, a factor of two can be chance.
if not 0.5 * default[1] < off[1] < 2 * default[1]:
    sys.exit("FAIL: radioactive_decay: false changed the early decays")
if not 0.5 * default[2] < off[2] < 2 * default[2]:
    sys.exit("FAIL: radioactive_decay: false changed the fluorescence")
if spill[0] != 0:
    sys.exit("FAIL: radioactive_decay: false left late decays in the spill")
if not 0.5 * default[1] < spill[1] < 2 * default[1]:
    sys.exit("FAIL: in the spill, radioactive_decay: false dropped early decays")
EOF
