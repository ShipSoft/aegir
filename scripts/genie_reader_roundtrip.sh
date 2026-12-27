#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# genie_reader_source round-trip: build synthetic GENIE rootracker TTrees with
# PyROOT and read them through genie_reader_source + sim_output_module (mc_only)
# to verify:
#   - full record mode: vertex unit conversion, momenta/energies, HepMC status
#     mapping, two-mother remapping, weights, event numbers, an entry with
#     StdHepN = 300 (> stock kNPmax = 250), and an entry with StdHepN = 0,
#   - final_state mode with first_entry offset: filters non-final-state entries
#     and drops mothers that were not emitted,
#   - missing optional branches (StdHepLm, EvtWght, EvtNum): single-mother
#     handling and default EventHeader (weight 1.0, original_event_id -1) with
#     warnings,
#   - missing required branch, wrong tree name, unopenable file, wrong branch
#     type, and wrong branch layout (including an extra leaf in a branch)
#     fail clearly at open time,
#   - requesting entries past the end of the tree fails loudly with exhaustion.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

cat >"$workdir/read_genie.jsonnet" <<'EOF'
local n_events = std.parseInt(std.extVar('events'));
{
  stage: 'simulation',
  driver: { cpp: 'generate_layers', layers: { event: { total: n_events } } },
  sources: {
    genie: {
      cpp: 'genie_reader_source',
      file: std.extVar('infile'),
      tree: std.extVar('tree'),
      first_entry: std.parseInt(std.extVar('first_entry')),
      record: std.extVar('record'),
    },
  },
  modules: {
    output: {
      cpp: 'sim_output_module',
      mode: 'mc_only',
      rntuple_file: std.extVar('simout'),
      histo_file: std.extVar('histo'),
    },
  },
}
EOF

cat >"$workdir/make_inputs.py" <<'EOF'
import array
import os
import sys

import ROOT

outdir = sys.argv[1]


def write_full(path):
    f = ROOT.TFile.Open(path, "RECREATE")
    t = ROOT.TTree("gRooTracker", "synthetic GENIE rootracker")
    max_n = 320
    vtx = array.array("d", [0.0] * 4)
    n = array.array("i", [0])
    pdg = array.array("i", [0] * max_n)
    status = array.array("i", [0] * max_n)
    fm = array.array("i", [0] * max_n)
    lm = array.array("i", [0] * max_n)
    p4 = array.array("d", [0.0] * (max_n * 4))
    wght = array.array("d", [0.0])
    evtnum = array.array("i", [0])

    t.Branch("EvtVtx", vtx, "EvtVtx[4]/D")
    t.Branch("StdHepN", n, "StdHepN/I")
    t.Branch("StdHepPdg", pdg, "StdHepPdg[StdHepN]/I")
    t.Branch("StdHepStatus", status, "StdHepStatus[StdHepN]/I")
    t.Branch("StdHepFm", fm, "StdHepFm[StdHepN]/I")
    t.Branch("StdHepLm", lm, "StdHepLm[StdHepN]/I")
    t.Branch("StdHepP4", p4, "StdHepP4[StdHepN][4]/D")
    t.Branch("EvtWght", wght, "EvtWght/D")
    t.Branch("EvtNum", evtnum, "EvtNum/I")

    # Entry 0: 5 particles exercising statuses (0, 3, 1) and dual mothers.
    vtx[:] = array.array("d", [0.1, -0.2, 0.3, 1.5e-9])  # m, s -> 100,-200,300 mm, 1.5 ns
    n[0] = 5
    rows = [
        (14, 0, -1, -1, (0.0, 0.0, 50.0, 50.0)),         # 0: incoming nu_mu
        (2212, 0, -1, -1, (0.0, 0.0, 0.0, 0.938)),       # 1: target proton
        (211, 3, 0, 1, (1.0, 2.0, 20.0, 20.2)),          # 2: decayed pi+, two mothers (0, 1)
        (13, 1, 2, -1, (0.5, 1.0, 15.0, 15.05)),         # 3: final-state mu-, single mother (2)
        (-13, 1, 2, 1, (0.5, 1.0, 5.0, 5.15)),           # 4: final-state mu+, two mothers (2, 1)
    ]
    for i, (code, st, m1, m2, mom) in enumerate(rows):
        pdg[i] = code
        status[i] = st
        fm[i] = m1
        lm[i] = m2
        for k in range(4):
            p4[4 * i + k] = mom[k]
    wght[0] = 2.5
    evtnum[0] = 1000
    t.Fill()

    # Entry 1: StdHepN = 300 > 250 (stock kNPmax) to verify no buffer overflow.
    vtx[:] = array.array("d", [-0.5, 0.25, 1.0, 2.0e-9])
    n[0] = 300
    for i in range(300):
        pdg[i] = 14 if i == 0 else (2212 if i == 1 else 211)
        status[i] = 0 if i < 2 else 1
        fm[i] = -1 if i < 2 else 0
        lm[i] = -1 if i < 2 else 1
        p4[4 * i + 0] = 0.01 * i
        p4[4 * i + 1] = -0.02 * i
        p4[4 * i + 2] = 1.0 + 0.1 * i
        p4[4 * i + 3] = 2.0 + 0.1 * i
    wght[0] = 3.25
    evtnum[0] = 1001
    t.Fill()

    # Entry 2: StdHepN = 0 (empty particle stack).
    vtx[:] = array.array("d", [0.0, 0.0, 0.0, 0.0])
    n[0] = 0
    wght[0] = 0.75
    evtnum[0] = 1002
    t.Fill()

    t.Write()
    f.Close()


def write_minimal(path):
    """Tree without optional StdHepLm, EvtWght, EvtNum branches."""
    f = ROOT.TFile.Open(path, "RECREATE")
    t = ROOT.TTree("gRooTracker", "minimal rootracker")
    max_n = 10
    vtx = array.array("d", [0.0] * 4)
    n = array.array("i", [0])
    pdg = array.array("i", [0] * max_n)
    status = array.array("i", [0] * max_n)
    fm = array.array("i", [0] * max_n)
    p4 = array.array("d", [0.0] * (max_n * 4))

    t.Branch("EvtVtx", vtx, "EvtVtx[4]/D")
    t.Branch("StdHepN", n, "StdHepN/I")
    t.Branch("StdHepPdg", pdg, "StdHepPdg[StdHepN]/I")
    t.Branch("StdHepStatus", status, "StdHepStatus[StdHepN]/I")
    t.Branch("StdHepFm", fm, "StdHepFm[StdHepN]/I")
    t.Branch("StdHepP4", p4, "StdHepP4[StdHepN][4]/D")

    vtx[:] = array.array("d", [0.2, 0.4, 0.6, 3.0e-9])
    n[0] = 2
    pdg[0], status[0], fm[0] = 14, 0, -1
    pdg[1], status[1], fm[1] = 13, 1, 0
    p4[0:4] = array.array("d", [0.0, 0.0, 10.0, 10.0])
    p4[4:8] = array.array("d", [1.0, 2.0, 9.0, 9.3])
    t.Fill()

    t.Write()
    f.Close()


def write_bad_type(path):
    """Tree where StdHepPdg has type float instead of int."""
    f = ROOT.TFile.Open(path, "RECREATE")
    t = ROOT.TTree("gRooTracker", "wrong type")
    vtx = array.array("d", [0.0] * 4)
    n = array.array("i", [1])
    pdg = array.array("f", [13.0])
    status = array.array("i", [1])
    fm = array.array("i", [-1])
    p4 = array.array("d", [0.0, 0.0, 1.0, 1.0])

    t.Branch("EvtVtx", vtx, "EvtVtx[4]/D")
    t.Branch("StdHepN", n, "StdHepN/I")
    t.Branch("StdHepPdg", pdg, "StdHepPdg[StdHepN]/F")
    t.Branch("StdHepStatus", status, "StdHepStatus[StdHepN]/I")
    t.Branch("StdHepFm", fm, "StdHepFm[StdHepN]/I")
    t.Branch("StdHepP4", p4, "StdHepP4[StdHepN][4]/D")
    t.Fill()
    t.Write()
    f.Close()


def write_bad_layout(path):
    """Tree where StdHepP4 is 1D instead of 2D [StdHepN][4]."""
    f = ROOT.TFile.Open(path, "RECREATE")
    t = ROOT.TTree("gRooTracker", "wrong layout")
    vtx = array.array("d", [0.0] * 4)
    n = array.array("i", [1])
    pdg = array.array("i", [13])
    status = array.array("i", [1])
    fm = array.array("i", [-1])
    p4 = array.array("d", [1.0])

    t.Branch("EvtVtx", vtx, "EvtVtx[4]/D")
    t.Branch("StdHepN", n, "StdHepN/I")
    t.Branch("StdHepPdg", pdg, "StdHepPdg[StdHepN]/I")
    t.Branch("StdHepStatus", status, "StdHepStatus[StdHepN]/I")
    t.Branch("StdHepFm", fm, "StdHepFm[StdHepN]/I")
    t.Branch("StdHepP4", p4, "StdHepP4[StdHepN]/D")
    t.Fill()
    t.Write()
    f.Close()


def write_extra_leaf(path):
    """Tree where EvtVtx carries a second leaf after the expected one. Bound
    to the reader's 4-double buffer, the extra leaf would be written past it."""
    f = ROOT.TFile.Open(path, "RECREATE")
    t = ROOT.TTree("gRooTracker", "extra leaf")
    vtx = array.array("d", [0.0] * 5)
    n = array.array("i", [1])
    pdg = array.array("i", [13])
    status = array.array("i", [1])
    fm = array.array("i", [-1])
    p4 = array.array("d", [0.0, 0.0, 1.0, 1.0])

    t.Branch("EvtVtx", vtx, "EvtVtx[4]/D:extra/D")
    t.Branch("StdHepN", n, "StdHepN/I")
    t.Branch("StdHepPdg", pdg, "StdHepPdg[StdHepN]/I")
    t.Branch("StdHepStatus", status, "StdHepStatus[StdHepN]/I")
    t.Branch("StdHepFm", fm, "StdHepFm[StdHepN]/I")
    t.Branch("StdHepP4", p4, "StdHepP4[StdHepN][4]/D")
    t.Fill()
    t.Write()
    f.Close()


def write_missing_branch(path):
    """Tree missing the required StdHepN branch."""
    f = ROOT.TFile.Open(path, "RECREATE")
    t = ROOT.TTree("gRooTracker", "missing required branch")
    vtx = array.array("d", [0.0] * 4)
    t.Branch("EvtVtx", vtx, "EvtVtx[4]/D")
    t.Fill()
    t.Write()
    f.Close()


write_full(os.path.join(outdir, "full.root"))
write_minimal(os.path.join(outdir, "minimal.root"))
write_bad_type(os.path.join(outdir, "bad_type.root"))
write_bad_layout(os.path.join(outdir, "bad_layout.root"))
write_missing_branch(os.path.join(outdir, "missing_branch.root"))
write_extra_leaf(os.path.join(outdir, "extra_leaf.root"))
os._exit(0)
EOF

cat >"$workdir/verify.py" <<'EOF'
import math
import os
import sys

import ROOT

mode, path = sys.argv[1], sys.argv[2]
alive = []


def read_events(p):
    reader = ROOT.RNTupleReader.Open("events", p)
    mc_v = reader.GetView["std::vector<SHiP::MCParticle>"]("mc_particles")
    hdr_v = reader.GetView["SHiP::EventHeader"]("event_header")
    alive.extend((reader, mc_v, hdr_v))
    out = {}
    for i in range(reader.GetNEntries()):
        h = hdr_v(i)
        parts = []
        for mc in mc_v(i):
            parts.append(
                {
                    "pdg": int(mc.pdg_code),
                    "vtx": tuple(float(x) for x in mc.vertex),
                    "time": float(mc.time),
                    "mom": tuple(float(x) for x in mc.momentum),
                    "energy": float(mc.energy),
                    "status": int(mc.status),
                    "mother_id": int(mc.mother_id),
                    "mothers": [int(m) for m in mc.mothers],
                }
            )
        key = int(h.original_event_id)
        out[key] = (float(h.weight), parts)
    return out


def approx(a, b, tol=1e-9):
    return math.isclose(a, b, rel_tol=tol, abs_tol=tol)


events = read_events(path)

if mode == "full":
    assert set(events.keys()) == {1000, 1001, 1002}, f"keys={events.keys()}"

    # Entry 0
    w0, p0 = events[1000]
    assert approx(w0, 2.5), f"w0={w0}"
    assert len(p0) == 5, f"len(p0)={len(p0)}"
    assert [p["pdg"] for p in p0] == [14, 2212, 211, 13, -13]
    assert [p["status"] for p in p0] == [4, 4, 2, 1, 1]
    assert [p["mothers"] for p in p0] == [[], [], [0, 1], [2], [2, 1]]
    assert [p["mother_id"] for p in p0] == [-1, -1, 0, 2, 2]
    for p in p0:
        assert all(approx(a, b) for a, b in zip(p["vtx"], (100.0, -200.0, 300.0)))
        assert approx(p["time"], 1.5)
    assert all(approx(a, b) for a, b in zip(p0[3]["mom"], (0.5, 1.0, 15.0)))
    assert approx(p0[3]["energy"], 15.05)

    # Entry 1 (StdHepN = 300 > 250)
    w1, p1 = events[1001]
    assert approx(w1, 3.25), f"w1={w1}"
    assert len(p1) == 300, f"len(p1)={len(p1)}"
    assert p1[0]["pdg"] == 14 and p1[0]["status"] == 4
    assert p1[299]["pdg"] == 211 and p1[299]["status"] == 1
    assert p1[299]["mothers"] == [0, 1] and p1[299]["mother_id"] == 0
    assert all(
        approx(a, b)
        for a, b in zip(p1[299]["mom"], (0.01 * 299, -0.02 * 299, 1.0 + 0.1 * 299))
    )
    assert approx(p1[299]["energy"], 2.0 + 0.1 * 299)
    assert all(approx(a, b) for a, b in zip(p1[299]["vtx"], (-500.0, 250.0, 1000.0)))
    assert approx(p1[299]["time"], 2.0)

    # Entry 2 (StdHepN = 0)
    w2, p2 = events[1002]
    assert approx(w2, 0.75), f"w2={w2}"
    assert len(p2) == 0, f"len(p2)={len(p2)}"

elif mode == "final_state_offset":
    assert set(events.keys()) == {1001}, f"keys={events.keys()}"
    w1, p1 = events[1001]
    assert approx(w1, 3.25)
    assert len(p1) == 298, f"expected 298 final-state particles, got {len(p1)}"
    assert all(p["status"] == 1 for p in p1)
    assert all(p["mothers"] == [] and p["mother_id"] == -1 for p in p1)

elif mode == "minimal":
    assert set(events.keys()) == {-1}, f"keys={events.keys()}"
    w, parts = events[-1]
    assert approx(w, 1.0), f"default weight={w}"
    assert len(parts) == 2
    assert [p["pdg"] for p in parts] == [14, 13]
    assert [p["mothers"] for p in parts] == [[], [0]]
    assert [p["mother_id"] for p in parts] == [-1, 0]
    assert all(approx(a, b) for a, b in zip(parts[1]["vtx"], (200.0, 400.0, 600.0)))
    assert approx(parts[1]["time"], 3.0)

else:
    raise ValueError(f"unknown mode {mode}")

sys.stdout.flush()
os._exit(0)
EOF

python3 "$workdir/make_inputs.py" "$workdir"

# 1. Full record mode across all 3 entries (including StdHepN = 300 and 0).
phlex -c <(jsonnet \
  --ext-str events=3 \
  --ext-str first_entry=0 \
  --ext-str record=full \
  --ext-str tree=gRooTracker \
  --ext-str infile="$workdir/full.root" \
  --ext-str simout="$workdir/out_full.root" \
  --ext-str histo="$workdir/hist_full.root" \
  "$workdir/read_genie.jsonnet")
python3 "$workdir/verify.py" full "$workdir/out_full.root"

# 2. final_state mode starting at first_entry=1 (the 300-particle entry).
phlex -c <(jsonnet \
  --ext-str events=1 \
  --ext-str first_entry=1 \
  --ext-str record=final_state \
  --ext-str tree=gRooTracker \
  --ext-str infile="$workdir/full.root" \
  --ext-str simout="$workdir/out_fs.root" \
  --ext-str histo="$workdir/hist_fs.root" \
  "$workdir/read_genie.jsonnet")
python3 "$workdir/verify.py" final_state_offset "$workdir/out_fs.root"

# 3. Missing optional branches (StdHepLm, EvtWght, EvtNum): warns and keeps defaults.
min_log=$(phlex -c <(jsonnet \
  --ext-str events=1 \
  --ext-str first_entry=0 \
  --ext-str record=full \
  --ext-str tree=gRooTracker \
  --ext-str infile="$workdir/minimal.root" \
  --ext-str simout="$workdir/out_min.root" \
  --ext-str histo="$workdir/hist_min.root" \
  "$workdir/read_genie.jsonnet") 2>&1) || {
  echo "$min_log"
  exit 1
}
grep -qF "has no 'EvtWght' branch" <<<"$min_log" || {
  echo "FAIL: expected warning for missing EvtWght"
  echo "$min_log"
  exit 1
}
grep -qF "has no 'EvtNum' branch" <<<"$min_log" || {
  echo "FAIL: expected warning for missing EvtNum"
  echo "$min_log"
  exit 1
}
python3 "$workdir/verify.py" minimal "$workdir/out_min.root"

# 4. Error paths: missing/unopenable file, wrong tree name, missing required
#    branch, wrong branch type, wrong branch layout, and exhaustion.
expect_failure() {
  local label=$1 infile=$2 tree=$3 events=$4 first_entry=$5 expected=$6 out
  if out=$(phlex -c <(jsonnet \
    --ext-str events="$events" \
    --ext-str first_entry="$first_entry" \
    --ext-str record=full \
    --ext-str tree="$tree" \
    --ext-str infile="$infile" \
    --ext-str simout="$workdir/err_${label}.root" \
    --ext-str histo="$workdir/err_${label}_hist.root" \
    "$workdir/read_genie.jsonnet") 2>&1); then
    echo "FAIL: $label should have failed"
    echo "$out"
    exit 1
  fi
  grep -qF "$expected" <<<"$out" || {
    echo "FAIL: $label failed with unexpected message (wanted '$expected')"
    echo "$out"
    exit 1
  }
}

expect_failure unopenable_file "$workdir/does_not_exist.root" gRooTracker 1 0 \
  "genie_reader_source: cannot open"
expect_failure wrong_tree "$workdir/full.root" no_such_tree 1 0 \
  "genie_reader_source: no TTree 'no_such_tree'"
expect_failure missing_branch "$workdir/missing_branch.root" gRooTracker 1 0 \
  "branch 'StdHepN' missing"
expect_failure bad_type "$workdir/bad_type.root" gRooTracker 1 0 \
  "does not have the expected rootracker type"
expect_failure bad_layout "$workdir/bad_layout.root" gRooTracker 1 0 \
  "does not have the expected rootracker layout"
expect_failure extra_leaf "$workdir/extra_leaf.root" gRooTracker 1 0 \
  "does not have the expected rootracker layout"
expect_failure exhaustion "$workdir/full.root" gRooTracker 4 0 \
  "genie_reader_source: input exhausted"
expect_failure offset_exhaustion "$workdir/full.root" gRooTracker 3 1 \
  "genie_reader_source: input exhausted"

echo "genie_reader_source round-trip passed: full/final_state modes, StdHepN=300,"
echo "StdHepN=0, missing optional branches, open/branch errors, and exhaustion"
