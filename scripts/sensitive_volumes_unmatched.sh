#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# A sensitive_volumes entry that labels no volume must stop the job with a
# clear error instead of running to the end without hits for that detector:
# one whose pattern matches no logical volume, and one whose volumes all go
# to an earlier entry. A list where every entry labels a volume must still
# run, so that the check is known not to reject good configurations, and log
# which volumes each entry labels. An entry with `name` matches only the volume
# of exactly that name. Field regions are logged likewise; a region whose
# volume a later region's field replaces gets a warning.
#
# The geometry is a small GDML file written here: an air world holding one
# silicon plane, logical volume "Plane".
set -uo pipefail

workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

cat >"$workdir/plane.gdml" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<gdml>
  <define/>
  <materials/>
  <solids>
    <box name="WorldBox" x="4000" y="4000" z="4000" lunit="mm"/>
    <box name="PlaneBox" x="1000" y="1000" z="1" lunit="mm"/>
  </solids>
  <structure>
    <volume name="Plane">
      <materialref ref="G4_Si"/>
      <solidref ref="PlaneBox"/>
    </volume>
    <volume name="World">
      <materialref ref="G4_AIR"/>
      <solidref ref="WorldBox"/>
      <physvol name="Plane_pv">
        <volumeref ref="Plane"/>
        <position name="Plane_pos" x="0" y="0" z="1000" unit="mm"/>
      </physvol>
    </volume>
  </structure>
  <setup name="Default" version="1.0">
    <world ref="World"/>
  </setup>
</gdml>
EOF

# Writes a workflow whose GDML geometry has the given sensitive_volumes list
# (a Jsonnet array) and, optionally, field resource $3 (no field by default)
# to $workdir/$1.jsonnet.
write_workflow() {
  local field=${3:-"{ cpp: 'field_null_provider' }"}
  cat >"$workdir/$1.jsonnet" <<EOF
{
  stage: 'simulation',
  driver: {
    cpp: 'generate_layers',
    layers: { event: { total: 2 } },
  },
  resources: {
    geometry: {
      cpp: 'geometry_gdml_provider',
      gdml_file: '$workdir/plane.gdml',
      sensitive_volumes: $2,
    },
    field: $field,
  },
  sources: {
    gun: {
      cpp: 'particle_gun_source',
      pdg: 13,
      p_min: 20.0,
      p_max: 20.0,
      max_theta: 0.0,
      vertex_z: -1000.0,
    },
  },
  modules: {
    geant4: { cpp: 'geant4_module' },
    output: { cpp: 'sim_output_module', mode: 'noop' },
  },
}
EOF
}

failed=0

# Runs workflow $1 and checks that it fails cleanly with an error containing
# $2. An exception that reaches std::terminate prints the same message but
# aborts the job (SIGABRT, exit 134) instead of failing through the module's
# sticky init, so exit 134 fails the check, as does the run manager's
# "constructed twice" abort (the same check as physics_list_failure.sh).
expect_failure() {
  local out rc
  out=$(phlex -c <(jsonnet "$workdir/$1.jsonnet") 2>&1)
  rc=$?
  if [ "$rc" -eq 0 ]; then
    echo "FAIL ($1): expected a failure, but phlex succeeded"
    echo "$out"
    failed=1
  elif [ "$rc" -eq 134 ] || grep -qi "constructed twice" <<<"$out"; then
    echo "FAIL ($1): phlex aborted (exit $rc) instead of failing cleanly"
    echo "$out"
    failed=1
  elif ! grep -qF "$2" <<<"$out"; then
    echo "FAIL ($1): phlex failed (exit $rc) but not with: $2"
    echo "$out"
    failed=1
  fi
}

write_workflow matched \
  "[{ pattern: 'Plane', detector: 'StrawTubes' }]"
write_workflow unmatched \
  "[{ pattern: 'Plane', detector: 'StrawTubes' },
    { pattern: 'NoSuchVolume', detector: 'Calorimeter' }]"
write_workflow shadowed \
  "[{ pattern: 'Plane', detector: 'StrawTubes' },
    { pattern: 'Plan', detector: 'Calorimeter' }]"
write_workflow named \
  "[{ name: 'Plane', detector: 'StrawTubes' }]"
write_workflow misnamed \
  "[{ name: 'Plan', detector: 'StrawTubes' }]"

# Two field regions, on the world and on the plane inside it, listed in
# either order. Each is attached to its volume and, forced, to all the
# daughters, so the world's field replaces the plane's when it comes later.
# Both use one constant 0.5 T map covering the world.
generate_constant_fieldmap "$workdir/field.root" field \
  0 0.5 0 -2000 2000 -2000 2000 -2000 2000 >/dev/null
field_magnets() {
  echo "{ cpp: 'field_map_provider', magnets: ["
  for region in "$@"; do
    echo "{ name: '${region}Field', volume_pattern: '$region',"
    echo "  file: '$workdir/field.root', map: 'field' },"
  done
  echo "] }"
}
write_workflow plane_last \
  "[{ pattern: 'Plane', detector: 'StrawTubes' }]" "$(field_magnets World Plane)"
write_workflow world_last \
  "[{ pattern: 'Plane', detector: 'StrawTubes' }]" "$(field_magnets Plane World)"

# Runs workflow $1, which must succeed and log $2.
expect_success() {
  local out
  if ! out=$(phlex -c <(jsonnet "$workdir/$1.jsonnet") 2>&1); then
    echo "FAIL ($1): a list whose every entry labels a volume was rejected"
    echo "$out"
    failed=1
  elif ! grep -qF "$2" <<<"$out"; then
    echo "FAIL ($1): the job ran but did not log: $2"
    echo "$out"
    failed=1
  fi
}

expect_success matched \
  "sensitive_volumes pattern 'Plane' (detector 2, id_depth 0) labels 1 logical volume(s): Plane"
expect_success named \
  "sensitive_volumes name 'Plane' (detector 2, id_depth 0) labels 1 logical volume(s): Plane"
expect_success plane_last \
  "field region 'PlaneField' (volume_pattern 'Plane') is attached to 1 logical volume(s) and their daughters: Plane"
expect_success world_last \
  "field region 'PlaneField' (volume_pattern 'Plane') matches 1 logical volume(s) whose field a later region replaces, on the volume itself or on a mother volume: Plane (by 'WorldField')"
if grep -qF "whose field a later region replaces" \
  <(phlex -c <(jsonnet "$workdir/plane_last.jsonnet") 2>&1); then
  echo "FAIL (plane_last): warned about a replaced field, but nothing replaces it"
  failed=1
fi
expect_failure misnamed \
  "sensitive_volumes entry #0 (counting from 0): name 'Plan' matches no logical volumes"
expect_failure unmatched \
  "sensitive_volumes entry #1 (counting from 0): pattern 'NoSuchVolume' matches no logical volumes"
expect_failure shadowed \
  "sensitive_volumes entry #1 (counting from 0): pattern 'Plan' matches only volumes that an earlier entry already labels"

if [ "$failed" -ne 0 ]; then
  exit 1
fi
echo "sensitive-volume check passed: entries that label no volume fail, good lists run"
