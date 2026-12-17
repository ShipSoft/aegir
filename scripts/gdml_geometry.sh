#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# GDML geometry check: tests/data/target_planes.gdml is the builtin geometry
# written as GDML, so the same seeded muons sent through geometry_gdml_provider
# and through geometry_builtin_provider must give the same events, hits
# included. This exercises the GDML provider end to end, sensitive-volume
# patterns and copy numbers too, and keeps the fixture in step with the
# builtin geometry. It also runs workflows/gun_st_gdml.jsonnet, the example
# that uses the fixture.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root="$here/.."
workflows="$root/workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

cat >"$workdir/job.jsonnet" <<EOF
local lib = import 'lib.libsonnet';
local geometries = {
  builtin: lib.builtin_geometry,
  gdml: {
    cpp: 'geometry_gdml_provider',
    gdml_file: '$root/tests/data/target_planes.gdml',
    sensitive_volumes: ['ScoringPlane'],
  },
};
{
  stage: lib.stage,
  driver: lib.driver(20),
  resources: {
    field: lib.null_field,
    geometry: geometries[std.extVar('geometry')],
  },
  sources: {
    gun: lib.gun { seed: 20261217 },
  },
  modules: {
    geant4: lib.geant4 { seed: 20261217 },
    output: lib.full_output(std.extVar('outfile'),
                            std.extVar('outfile') + '.histo.root'),
  },
}
EOF

run() {  # geometry outfile
  phlex -c <(jsonnet -J "$workflows" \
    --ext-str geometry="$1" \
    --ext-str outfile="$2" \
    "$workdir/job.jsonnet") >"$2.log" 2>&1 || {
    echo "GDML geometry check FAILED: the $1 geometry job did not run" >&2
    tail -20 "$2.log" >&2
    exit 1
  }
}

run builtin "$workdir/builtin.root"
run gdml "$workdir/gdml.root"

# Two empty outputs would also compare equal: the planes must record hits.
python3 - "$workdir/gdml.root.histo.root" <<'EOF'
import os
import sys

import ROOT

RFile = getattr(ROOT, "RFile", None) or ROOT.Experimental.RFile
f = RFile.Open(sys.argv[1])
h = f.Get("h_hit_multiplicity")
if not h or h.GetMean() <= 0:
    print("GDML geometry check FAILED: the GDML job recorded no hits")
    os._exit(1)
os._exit(0)
EOF

if ! python3 "$here/compare_rntuples.py" \
  "$workdir/builtin.root" "$workdir/gdml.root"; then
  echo "GDML geometry check FAILED: the GDML fixture and the builtin geometry differ" >&2
  exit 1
fi

# The example workflow names the fixture relative to the repository root,
# where the README runs it. Run it in the work directory with tests/ linked
# in, so its output files land there.
ln -s "$root/tests" "$workdir/tests"
(cd "$workdir" && phlex -c "$workflows/gun_st_gdml.jsonnet") \
  >"$workdir/example.log" 2>&1 || {
  echo "GDML geometry check FAILED: workflows/gun_st_gdml.jsonnet did not run" >&2
  tail -20 "$workdir/example.log" >&2
  exit 1
}

echo "GDML geometry check passed: the GDML fixture matches the builtin geometry"
