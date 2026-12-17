#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# Config-time path validation for geometry providers:
# - geometry_gdml_provider rejects a missing GDML file at registration time
#   instead of letting G4GDMLParser::Read abort via G4Exception (SIGABRT).
# - geometry_geomodel_provider rejects a bad subdirectory path even when a file
#   with the same basename exists in CWD, both when SHIPGEOMETRY_ROOT is unset
#   and when it is empty, and reports the candidate path when SHIPGEOMETRY_ROOT
#   points to a nonexistent directory.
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

# 2. geometry_geomodel_provider: bad_dir/ship_geometry.db must NOT silently
# fall back to ./ship_geometry.db when SHIPGEOMETRY_ROOT is unset or empty.
touch "$workdir/ship_geometry.db"
cat >"$workdir/geomodel_bad.json" <<'EOF'
{
  "stage": "simulation",
  "driver": {
    "cpp": "generate_layers",
    "layers": { "event": { "total": 1 } }
  },
  "resources": {
    "geometry": {
      "cpp": "geometry_geomodel_provider",
      "db_file": "bad_dir/ship_geometry.db"
    }
  }
}
EOF

out=$(cd "$workdir" && env -u SHIPGEOMETRY_ROOT phlex -c "$workdir/geomodel_bad.json" 2>&1)
rc=$?
expect_clean_failure "geomodel_root_unset" "$rc" "$out" \
  "Cannot locate geometry DB 'bad_dir/ship_geometry.db'" \
  "SHIPGEOMETRY_ROOT is unset or empty"

out=$(cd "$workdir" && SHIPGEOMETRY_ROOT="" phlex -c "$workdir/geomodel_bad.json" 2>&1)
rc=$?
expect_clean_failure "geomodel_root_empty" "$rc" "$out" \
  "Cannot locate geometry DB 'bad_dir/ship_geometry.db'" \
  "SHIPGEOMETRY_ROOT is unset or empty"

bogus_root="$workdir/no_such_geometry_root"
expected_candidate="$bogus_root/share/geometry/ship_geometry.db"
out=$(cd "$workdir" && SHIPGEOMETRY_ROOT="$bogus_root" phlex -c "$workdir/geomodel_bad.json" 2>&1)
rc=$?
expect_clean_failure "geomodel_root_missing" "$rc" "$out" \
  "Cannot locate geometry DB 'bad_dir/ship_geometry.db'" \
  "$expected_candidate"

echo "geometry provider validation checks passed"
