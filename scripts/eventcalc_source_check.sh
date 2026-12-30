#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# EventCalc source check: the unit test covers the .dat parser only — it links
# no Phlex, ROOT or Geant4 — so nothing exercises EventCalcSource itself. This
# drives the plugin through Phlex on the test fixture and asserts the
# behaviours that live in the source rather than in the reader: the
# eventcalc_entries driver counts the decays as the reader does and honours
# skip and events, the whole file can be read, running past the end throws
# the exhaustion error instead of
# emitting empty events, first_entry offsets into the file, the products
# carry the job's stage, `phlex --stage` included, and the record holds the
# LLP, untracked, ahead of its daughters.
#
# The config is written here rather than reusing workflows/eventcalc_only.jsonnet
# so that the driver can be swapped and the output can be a noop, which keeps
# the run to seconds with no Geant4, geometry or field in play.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under
# `pixi run`), like the other source checks.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
fixture="$here/tests/data/eventcalc_sample.dat"

workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

# Run the plugin over `events` rows starting at `first_entry`; further
# arguments go to phlex. `events` may be `all`, which lets the
# eventcalc_entries driver count the rest of `input` (default the fixture).
# With `probe` set, the stage_probe plugin
# (tests/stage_probe.cpp) requires the products from that stage. With
# `simout` set, mc_particles and event_header are written there instead of
# being dropped. Echoes phlex's combined output and returns its exit status.
run_eventcalc() {
  local events=$1 first_entry=$2
  shift 2
  local probe_module=''
  if [[ -n "${probe:-}" ]]; then
    probe_module="probe: { cpp: 'stage_probe', stage: '${probe}' },"
  fi
  local output="output: { cpp: 'sim_output_module', mode: 'noop' },"
  if [[ -n "${simout:-}" ]]; then
    output="output: { cpp: 'sim_output_module', mode: 'mc_only',
      rntuple_file: '${simout}', histo_file: '${simout}.histo.root' },"
  fi
  local input=${input:-$fixture}
  local driver="cpp: 'generate_layers', layers: { event: { total: ${events} } },"
  if [[ "$events" == all ]]; then
    driver="cpp: 'eventcalc_entries', file: '${input}', skip: ${first_entry},"
  fi
  cat >"$workdir/config.jsonnet" <<EOF
{
  stage: 'simulation',
  driver: { ${driver} },
  sources: {
    eventcalc: {
      cpp: 'eventcalc_source',
      file: '${input}',
      first_entry: ${first_entry},
      offset_z: -55000.0,
    },
  },
  modules: {
    ${output}
    ${probe_module}
  },
}
EOF
  phlex -c <(jsonnet "$workdir/config.jsonnet") "$@" 2>&1
}

# ---------------------------------------------------------------------------
# 1. The eventcalc_entries driver runs every decay: the fixture holds 6. A
#    byte-order mark hides the summary line's "Sampled", which must still not
#    count as a decay. From first_entry 5 only one decay is left.
# ---------------------------------------------------------------------------
printf '\xef\xbb\xbf' | cat - "$fixture" >"$workdir/bom.dat"
for file in "$fixture" "$workdir/bom.dat"; do
  if ! out=$(input="$file" run_eventcalc all 0) ||
    ! grep -qF "eventcalc_entries: 6 events from '$file'" <<<"$out"; then
    echo "FAIL: the driver did not run the 6 decays of $file"
    echo "$out"
    exit 1
  fi
done
if ! out=$(run_eventcalc all 5) ||
  ! grep -qF "eventcalc_entries: 1 events from" <<<"$out"; then
  echo "FAIL: the driver did not run the 1 decay left from first_entry 5"
  echo "$out"
  exit 1
fi

# ---------------------------------------------------------------------------
# 2. Reading the whole file must succeed.
# ---------------------------------------------------------------------------
if ! out=$(run_eventcalc 6 0); then
  echo "FAIL: reading all 6 decays failed"
  echo "$out"
  exit 1
fi

# ---------------------------------------------------------------------------
# 3. One past the end must fail loudly. A silently empty event is worse than
#    an error: it pollutes the sample without trace.
# ---------------------------------------------------------------------------
if out=$(run_eventcalc 7 0); then
  echo "FAIL: requesting 7 decays from a 6-decay file succeeded"
  echo "$out"
  exit 1
fi
if ! grep -q "input exhausted" <<<"$out"; then
  echo "FAIL: run failed, but not with the exhaustion error"
  echo "$out"
  exit 1
fi

# ---------------------------------------------------------------------------
# 4. first_entry offsets into the file: two decays from row 5 run out at row
#    6, and the error names it. Had first_entry been ignored, both rows would
#    read fine; any other failure lacks the message.
# ---------------------------------------------------------------------------
if out=$(run_eventcalc 2 5) || ! grep -q "requested event 6" <<<"$out"; then
  echo "FAIL: two decays from first_entry=5 should run out at row 6"
  echo "$out"
  exit 1
fi

# ---------------------------------------------------------------------------
# 5. The products carry the job's stage, so `phlex --stage` relabels them like
#    those of every other generator. A probe expecting the old stage must
#    fail, or the first run proves nothing.
# ---------------------------------------------------------------------------
if ! out=$(probe=foo run_eventcalc 1 0 --stage foo); then
  echo "FAIL: with --stage foo, the products were not found in stage 'foo'"
  echo "$out"
  exit 1
fi
if out=$(probe=simulation run_eventcalc 1 0 --stage foo); then
  echo "FAIL: with --stage foo, the products were still found in 'simulation'"
  echo "$out"
  exit 1
fi

# ---------------------------------------------------------------------------
# 6. The record: each event starts with the LLP, HepMC status 2 so that
#    Geant4 skips it, at the target (the offset origin) at t = 0, followed by
#    its daughters, status 1, with the LLP as their mother. skip_neutrinos
#    drops the nu_mu of row 1 and the nu_e that is row 4's only daughter,
#    which leaves the LLP alone there; the weight and the row go to the
#    header. The reader and views are kept alive until os._exit, which avoids
#    a spurious PyROOT teardown crash.
# ---------------------------------------------------------------------------
if ! out=$(simout="$workdir/mc.root" run_eventcalc 6 0); then
  echo "FAIL: writing the record of all 6 decays failed"
  echo "$out"
  exit 1
fi
cat >"$workdir/record.py" <<'EOF'
import os
import sys

import ROOT

reader = ROOT.RNTupleReader.Open("events", sys.argv[1])
number = reader.GetView["std::uint64_t"]("event_number")
mc = reader.GetView["std::vector<SHiP::MCParticle>"]("mc_particles")
header = reader.GetView["SHiP::EventHeader"]("event_header")
alive = [reader, number, mc, header]

daughters = {0: [11, 211, -2212], 1: [11, 211], 2: [13, -13], 3: [13], 4: [], 5: [211]}
failures = []
for i in range(reader.GetNEntries()):
    event = int(number(i))
    particles = list(mc(i))
    llp, rest = particles[0], particles[1:]
    if (llp.pdg_code, llp.status, llp.mother_id, len(llp.mothers)) != (9900015, 2, -1, 0):
        failures.append(f"event {event}: first entry is not the decayed LLP")
    if list(llp.vertex) != [0.0, 0.0, -55000.0] or llp.time != 0.0:
        failures.append(f"event {event}: LLP not at the offset origin at t = 0")
    if [p.pdg_code for p in rest] != daughters[event]:
        failures.append(f"event {event}: daughters {[p.pdg_code for p in rest]}")
    for p in rest:
        if (p.status, p.mother_id, list(p.mothers)) != (1, 0, [0]):
            failures.append(f"event {event}: daughter {p.pdg_code} not a final-state child of the LLP")
    h = header(i)
    if h.original_event_id != event or abs(h.weight - 0.001 * (event + 1)) > 1e-12:
        failures.append(f"event {event}: header ({h.weight}, {h.original_event_id})")
if reader.GetNEntries() != 6:
    failures.append(f"{reader.GetNEntries()} events written, expected 6")
for f in failures:
    print("FAIL:", f)

sys.stdout.flush()
os._exit(1 if failures else 0)
EOF
python3 "$workdir/record.py" "$workdir/mc.root"

echo "eventcalc source check passed: driver count, full read, exhaustion error, first_entry offset, stage, record"
