#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# Field deflection: generate a constant 0.5 T By map with
# generate_constant_fieldmap, run gun_st_field_smoke through field_map_provider,
# once with the map given as a magnet list and once through a placement
# manifest, and check the 20 GeV μ− lands where the analytic circle puts it at each
# scoring plane. Catches a field-service update that breaks map loading or
# evaluation, which the no-field tests would not notice. Then a map that ends
# at z = 0, between the gun and the planes: with outside_map 'clamp' its edge
# field bends the muon on, along the same circle, and the job warns; by
# default ('zero') the muon goes straight once it leaves the map.
# Relies on PHLEX_PLUGIN_PATH being set (activate.sh does this under `pixi run`).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
workflows="$here/../workflows"
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

# The map covers the builtin geometry's World box (±5 m in x/y, ±20 m in z).
generate_constant_fieldmap "$workdir/world_05T_y.root" world_05T_y \
  0 0.5 0 -5000 5000 -5000 5000 -20000 20000

# The workflow names its map and output files relative to the working directory.
(cd "$workdir" && phlex -c <(jsonnet "$workflows/gun_st_field_smoke.jsonnet"))

# Same map, loaded through a placement manifest instead of a magnet list. The
# manifest sits next to the map and is passed by absolute path, so the run
# directory is elsewhere and only the manifest can lead to the map.
mkdir "$workdir/manifest"
cat >"$workdir/placements.json" <<'EOF'
{
  "format_version": 1,
  "maps": {"world_05T_y": {"file": "world_05T_y.root"}},
  "magnets": [
    {"name": "WorldField", "volume_pattern": "World", "map": "world_05T_y"}
  ]
}
EOF
(cd "$workdir/manifest" && phlex -c <(jsonnet -J "$workflows" -e "
  local lib = import 'lib.libsonnet';
  (import 'gun_st_field_smoke.jsonnet')() {
    resources+: { field: lib.field_placements('$workdir/placements.json') },
  }"))

# Mean x of the primary muon (track 1) at each scoring plane, compared with the
# exact circle x0 + R - sqrt(R^2 - L^2), R = p / (0.3 B), L measured from the
# gun at z = -2 m. Energy loss and scattering in air and silicon shift the mean
# by well under 1%. os._exit dodges a PyROOT RNTuple teardown crash.
cat >"$workdir/check_deflection.py" <<'EOF'
import math
import os
import sys

import ROOT

path = sys.argv[1]
# With a second argument, the field ends at that z [mm] and the muon goes
# straight from there.
z_exit = float(sys.argv[2]) if len(sys.argv) > 2 else None
x0, z_gun = 200.0, -2000.0  # gun offset and vertex [mm]
radius = 20.0 / (0.3 * 0.5) * 1000.0  # 20 GeV/c in 0.5 T [mm]


def deflection(length):
    """Exact deflection after `length` mm along z from the gun."""
    if z_exit is None or length <= z_exit - z_gun:
        return radius - math.sqrt(radius**2 - length**2)
    # A straight line from the exit point, along the direction there.
    l_exit = z_exit - z_gun
    slope = l_exit / math.sqrt(radius**2 - l_exit**2)
    return deflection(l_exit) + slope * (length - l_exit)


reader = ROOT.RNTupleReader.Open("events", path)
view = reader.GetView["std::vector<SHiP::SimHit>"]("sim_hits")
xs = {}
for i in range(reader.GetNEntries()):
    seen = set()
    for h in view(i):
        if h.track_id != 1 or h.pdg_code != 13:
            continue
        plane = round(h.position[2] / 1000.0)  # planes sit at whole metres
        if plane in seen:
            continue
        seen.add(plane)
        xs.setdefault(plane, []).append(h.position[0])

ok = len(xs) == 5
if not ok:
    print(f"expected muon hits on 5 planes, got {sorted(xs)}")
for plane in sorted(xs):
    length = plane * 1000.0 - z_gun
    expected = deflection(length)
    got = sum(xs[plane]) / len(xs[plane]) - x0
    good = abs(got - expected) <= 0.01 * expected
    ok = ok and good
    print(
        f"z = {plane} m: deflection {got:.1f} mm, expected {expected:.1f} mm"
        f" ({len(xs[plane])} hits){'' if good else '  <-- off by more than 1%'}"
    )
sys.stdout.flush()
os._exit(0 if ok else 1)
EOF

python3 "$workdir/check_deflection.py" "$workdir/gun_st_field_smoke.root"
python3 "$workdir/check_deflection.py" "$workdir/manifest/gun_st_field_smoke.root"

# The same 0.5 T, but only up to z = 0: the gun at z = -2 m is inside the map,
# the scoring planes downstream of it are outside.
generate_constant_fieldmap "$workdir/half_05T_y.root" half_05T_y \
  0 0.5 0 -5000 5000 -5000 5000 -20000 0
run_half() { # $1 = outside_map, empty for the default; $2 = run directory
  mkdir "$workdir/$2"
  (cd "$workdir/$2" && phlex -c <(jsonnet -J "$workflows" -e "
    local lib = import 'lib.libsonnet';
    (import 'gun_st_field_smoke.jsonnet')() {
      resources+: {
        field: lib.field_map([{
          name: 'HalfField', volume_pattern: 'World',
          file: '$workdir/half_05T_y.root', map: 'half_05T_y',
        }]) + (if '$1' == '' then {} else { outside_map: '$1' }),
      },
    }") >"$workdir/$2.log" 2>&1) || {
    cat "$workdir/$2.log"
    exit 1
  }
}
warning="map 'half_05T_y' in"
run_half clamp clamp
grep -qF "$warning" "$workdir/clamp.log" || {
  cat "$workdir/clamp.log"
  echo "FAIL: no warning about the field on the border of the clamped map"
  exit 1
}
python3 "$workdir/check_deflection.py" "$workdir/clamp/gun_st_field_smoke.root"
run_half '' zero
if grep -qF "$warning" "$workdir/zero.log"; then
  echo "FAIL: the border warning appears with outside_map 'zero'"
  exit 1
fi
python3 "$workdir/check_deflection.py" "$workdir/zero/gun_st_field_smoke.root" 0

echo "field deflection passed: muon follows the analytic circle in 0.5 T, with the
map given as a magnet list and through a placement manifest; outside a map it
keeps the edge field with outside_map 'clamp' and none by default"
