#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# Writer pool: the RNTuple writer draws its fill contexts from a fixed pool
# shared across threads (issue #77), so stress the handoff: run the particle
# gun with many phlex threads but only 2 fill contexts and a 1 MiB cluster
# target (forcing frequent mid-run cluster flushes), then check that no event
# was lost or duplicated and that the file reads back cleanly. With 8 threads
# racing for 2 contexts, most write() calls block on the pool lease — the
# writer's backpressure path — so this also checks that blocked leases make
# progress and the run terminates.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=scripts/test_helpers.sh
source "$here/test_helpers.sh"
workflows="$here/../workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

n=200

cat >"$workdir/write.jsonnet" <<'EOF'
local lib = import 'lib.libsonnet';
local n_events = std.parseInt(std.extVar('events'));
{
  stage: lib.stage,
  driver: lib.driver(n_events),
  sources: { gun: lib.gun },
  modules: {
    output: lib.mc_only_output(std.extVar('outfile'), std.extVar('histofile'), n_events) {
      cluster_size_mib: 1,
      fill_contexts: 2,
    },
  },
}
EOF

phlex -j 8 -c <(jsonnet -J "$workflows" \
  --ext-str events="$n" \
  --ext-str outfile="$workdir/out.root" \
  --ext-str histofile="$workdir/hist.root" \
  "$workdir/write.jsonnet")

count=$(rntuple_entries "$workdir/out.root")
[ "$count" = "$n" ] || { echo "writer_pool: expected $n events, got $count"; exit 1; }
python3 "$here/check_provenance.py" "$workdir/out.root" "$n" "$n" "$n"

# Check that validation histograms were written with the expected MC keys and
# event count.
python3 - "$workdir/hist.root" "$n" <<'EOF'
import sys
import ROOT

path, expected_n = sys.argv[1], int(sys.argv[2])
RFile = getattr(ROOT, "RFile", None) or ROOT.Experimental.RFile
expected = ("h_mc_multiplicity", "h_mc_momentum", "h_mc_pdg")
with RFile.Open(path) as f:
    for name in expected:
        h = f.Get(name)
        if not h:
            sys.exit(f"writer_pool: missing histogram '{name}' in {path}")
    entries = int(f.Get("h_mc_multiplicity").GetEntries())
    if entries != expected_n:
        sys.exit(f"writer_pool: expected {expected_n} histogram entries, got {entries}")
EOF

# A nonexistent parent directory for histo_file must fail at load time rather
# than silently failing when histograms flush at shutdown.
err_out=$(phlex -j 1 -c <(jsonnet -J "$workflows" \
  --ext-str events=1 \
  --ext-str outfile="$workdir/unused.root" \
  --ext-str histofile="$workdir/no_such_dir/hist.root" \
  "$workdir/write.jsonnet") 2>&1) && {
  echo "writer_pool: expected failure for missing histo_file parent directory"
  exit 1
} || true
grep -q "not an existing directory" <<<"$err_out" || {
  echo "writer_pool: unexpected error output for missing histo_file parent:"
  echo "$err_out"
  exit 1
}

echo "writer pool passed: $n events written through 2 pooled fill contexts"
