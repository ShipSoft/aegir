#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# EventCalc source check: the unit test covers the .dat parser only — it links
# no Phlex, ROOT or Geant4 — so nothing exercises EventCalcSource itself. This
# drives the plugin through Phlex on the test fixture and asserts the
# behaviours that live in the source rather than in the reader: the whole file
# can be read, running past the end throws the exhaustion error instead of
# emitting empty events, first_entry offsets into the file, and the products
# carry the job's stage, `phlex --stage` included.
#
# The config is written here rather than reusing workflows/eventcalc_only.jsonnet
# because first_entry is not an ext-str of that workflow, and because a noop
# output keeps the run to seconds with no Geant4, geometry or field in play.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under
# `pixi run`), like the other source checks.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
fixture="$here/tests/data/eventcalc_sample.dat"

workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

# Run the plugin over `events` rows starting at `first_entry`; further
# arguments go to phlex. With `probe` set, the stage_probe plugin
# (tests/stage_probe.cpp) requires the products from that stage. Echoes
# phlex's combined output and returns its exit status.
run_eventcalc() {
  local events=$1 first_entry=$2
  shift 2
  local probe_module=''
  if [[ -n "${probe:-}" ]]; then
    probe_module="probe: { cpp: 'stage_probe', stage: '${probe}' },"
  fi
  cat >"$workdir/config.jsonnet" <<EOF
{
  stage: 'simulation',
  driver: {
    cpp: 'generate_layers',
    layers: { event: { total: ${events} } },
  },
  sources: {
    eventcalc: {
      cpp: 'eventcalc_source',
      file: '${fixture}',
      first_entry: ${first_entry},
    },
  },
  modules: {
    output: {
      cpp: 'sim_output_module',
      mode: 'noop',
    },
    ${probe_module}
  },
}
EOF
  phlex -c <(jsonnet "$workdir/config.jsonnet") "$@" 2>&1
}

# ---------------------------------------------------------------------------
# 1. The count helper must agree with the parser: the fixture holds 6 decays.
#    If they disagree about what counts as a decay, every real job is
#    mis-sized. A byte-order mark hides the summary line's "Sampled" from
#    both; it must still not count as a decay.
# ---------------------------------------------------------------------------
printf '\xef\xbb\xbf' | cat - "$fixture" >"$workdir/bom.dat"
for input in "$fixture" "$workdir/bom.dat"; do
  counted=$(python3 "$here/scripts/count_eventcalc_events.py" "$input")
  if [[ "$counted" != "6" ]]; then
    echo "FAIL: count_eventcalc_events.py reported $counted for $input, expected 6"
    exit 1
  fi
done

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

echo "eventcalc source check passed: full read, exhaustion error, first_entry offset, stage"
