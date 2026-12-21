#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# Config-time path validation for geometry providers:
# - geometry_gdml_provider rejects a missing GDML file at registration time
#   instead of letting G4GDMLParser::Read abort via G4Exception (SIGABRT).
# - geometry_geomodel_provider rejects a bad subdirectory path even when a file
#   with the same basename exists in CWD or under $SHIPGEOMETRY_ROOT, and a bare
#   file name that is in neither place.
set -uo pipefail

workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

expect_clean_failure() {
  local label="$1"
  local rc="$2"
  local out="$3"
  shift 3

  if [ "$rc" -eq 0 ]; then
    echo "FAIL [$label]: expected failure, but phlex succeeded"
    echo "$out"
    exit 1
  fi

  if [ "$rc" -eq 134 ]; then
    echo "FAIL [$label]: phlex aborted (SIGABRT, exit 134) instead of throwing cleanly"
    echo "$out"
    exit 1
  fi

  for pattern in "$@"; do
    if ! grep -Fq "$pattern" <<<"$out"; then
      echo "FAIL [$label]: output missing expected substring: $pattern"
      echo "$out"
      exit 1
    fi
  done
}

# 1. geometry_gdml_provider: missing GDML file fails cleanly at config time.
cat >"$workdir/gdml_missing.json" <<EOF
{
  "stage": "simulation",
  "driver": {
    "cpp": "generate_layers",
    "layers": { "event": { "total": 1 } }
  },
  "resources": {
    "geometry": {
      "cpp": "geometry_gdml_provider",
      "gdml_file": "$workdir/nonexistent.gdml"
    }
  }
}
EOF

out=$(phlex -c "$workdir/gdml_missing.json" 2>&1)
rc=$?
expect_clean_failure "gdml_missing" "$rc" "$out" \
  "geometry_gdml_provider: cannot use GDML file" \
  "$workdir/nonexistent.gdml"

# 2. geometry_geomodel_provider: SHiP::resolveGeometryDbPath looks only bare
# file names up under $SHIPGEOMETRY_ROOT/share/geometry, so
# bad_dir/ship_geometry.db must not fall back to a file of the same name there
# or in CWD.
geomodel_config() {
  cat <<EOF
{
  "stage": "simulation",
  "driver": {
    "cpp": "generate_layers",
    "layers": { "event": { "total": 1 } }
  },
  "resources": {
    "geometry": {
      "cpp": "geometry_geomodel_provider",
      "db_file": "$1"
    }
  }
}
EOF
}
geomodel_config "bad_dir/ship_geometry.db" >"$workdir/geomodel_bad_dir.json"
geomodel_config "missing.db" >"$workdir/geomodel_missing.json"

touch "$workdir/ship_geometry.db"
geometry_root="$workdir/geometry_root"
mkdir -p "$geometry_root/share/geometry"
touch "$geometry_root/share/geometry/ship_geometry.db"

out=$(cd "$workdir" && env -u SHIPGEOMETRY_ROOT phlex -c geomodel_bad_dir.json 2>&1)
rc=$?
expect_clean_failure "geomodel_root_unset" "$rc" "$out" \
  "Cannot locate geometry database 'bad_dir/ship_geometry.db'"

out=$(cd "$workdir" && SHIPGEOMETRY_ROOT="" phlex -c geomodel_bad_dir.json 2>&1)
rc=$?
expect_clean_failure "geomodel_root_empty" "$rc" "$out" \
  "Cannot locate geometry database 'bad_dir/ship_geometry.db'"

out=$(cd "$workdir" && SHIPGEOMETRY_ROOT="$geometry_root" phlex -c geomodel_bad_dir.json 2>&1)
rc=$?
expect_clean_failure "geomodel_bad_dir" "$rc" "$out" \
  "Cannot locate geometry database 'bad_dir/ship_geometry.db'"

out=$(cd "$workdir" && SHIPGEOMETRY_ROOT="$geometry_root" phlex -c geomodel_missing.json 2>&1)
rc=$?
expect_clean_failure "geomodel_missing" "$rc" "$out" \
  "Cannot locate geometry database 'missing.db'"

echo "geometry provider validation checks passed"
