// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// field_map_provider.cpp — Phlex resource plugin for magnetic field maps in
// the SHiP field-map format (field_service docs/field_map_format.md). Builds a
// SHiP::FieldMapSource and registers it as the FieldResource. The magnets
// come either from a placement manifest (`placements`, field_service
// docs/placements_format.md) or from a jsonnet `magnets` list. `outside_map`
// sets the field outside a map's grid: `zero` (default) gives none, as the
// reconstruction and FairShip do, and `clamp` keeps the value at the nearest
// grid node.

#include <spdlog/spdlog.h>

#include <SHiP/Units.hpp>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "SHiP/FieldService/FieldMap.h"
#include "SHiP/FieldService/FieldMapIO.h"
#include "SHiP/FieldService/IFieldSource.h"
#include "field_resource.hpp"
#include "phlex/configuration.hpp"
#include "phlex/resource.hpp"

namespace {

namespace su = SHiP::units;

std::vector<SHiP::FieldMapMagnet> magnetsFromConfig(
    std::vector<phlex::configuration> const& entries) {
  std::vector<SHiP::FieldMapMagnet> magnets;
  for (auto const& m : entries) {
    SHiP::FieldMapMagnet magnet{
        .name = m.get<std::string>("name"),
        .volume_pattern = m.get<std::string>("volume_pattern"),
        .file = m.get<std::string>("file"),
        .map = m.get<std::string>("map"),
    };
    // Maps are stored in their own frame; `translation` (mm) places the
    // map's origin in the global frame. Omitted means the origins coincide.
    if (auto const t = m.get_if_present<std::vector<double>>("translation")) {
      if (t->size() != magnet.translation.size()) {
        throw std::invalid_argument("field_map_provider: magnet '" +
                                    magnet.name +
                                    "': translation needs 3 values (mm)");
      }
      if (!std::ranges::all_of(*t, [](double v) { return std::isfinite(v); })) {
        throw std::invalid_argument("field_map_provider: magnet '" +
                                    magnet.name +
                                    "': translation values must be finite");
      }
      std::ranges::transform(*t, magnet.translation.begin(),
                             [](double v) { return v * su::mm; });
    }
    magnets.push_back(std::move(magnet));
  }
  return magnets;
}

/// The magnets of the placement manifest `path`, a bare name being looked up
/// in `directories`.
std::vector<SHiP::FieldMapMagnet> magnetsFromManifest(
    std::string const& path,
    std::span<std::filesystem::path const> directories) {
  auto placements =
      SHiP::findFieldMapFile(path, directories).and_then(SHiP::readPlacements);
  if (!placements) {
    throw std::runtime_error("field_map_provider: " + placements.error());
  }
  return std::move(placements->magnets);
}

/// The largest field magnitude (T) on the outer faces of `map`'s grid, the
/// values a clamping evaluator keeps outside it. The face at 0 of a mirrored
/// axis is the symmetry plane, inside the field, and is skipped.
double borderField(SHiP::FieldMap const& map) {
  auto const& grid = map.grid;
  auto const bx = grid.view(map.bx);
  auto const by = grid.view(map.by);
  auto const bz = grid.view(map.bz);
  auto const on_border = [&](std::size_t axis, std::size_t i) {
    return (i == 0 && !map.symmetry.mirror.at(axis)) ||
           i + 1 == grid.n.at(axis);
  };
  double largest = 0;
  for (std::size_t i = 0; i < grid.n[0]; ++i) {
    for (std::size_t j = 0; j < grid.n[1]; ++j) {
      for (std::size_t k = 0; k < grid.n[2]; ++k) {
        if (!on_border(0, i) && !on_border(1, j) && !on_border(2, k)) {
          continue;
        }
        largest = std::max(largest,
                           std::hypot(double{bx[i, j, k]}, double{by[i, j, k]},
                                      double{bz[i, j, k]}));
      }
    }
  }
  return largest;
}

/// One field region per magnet, as SHiP::loadFieldRegions builds them, with
/// the field outside each map's grid set by `zero_outside`. Magnets that name
/// the same map of the same file share one evaluator. With clamping, a map
/// whose border field is not zero gets a warning: outside it, Geant4 would
/// keep bending tracks that the reconstruction, which sees no field there,
/// does not.
std::vector<SHiP::FieldRegion> loadRegions(
    std::span<SHiP::FieldMapMagnet const> magnets,
    std::span<std::filesystem::path const> directories, bool zero_outside) {
  std::map<std::pair<std::filesystem::path, std::string>,
           std::shared_ptr<SHiP::IFieldEvaluator>>
      loaded;
  std::vector<SHiP::FieldRegion> regions;
  regions.reserve(magnets.size());
  for (auto const& magnet : magnets) {
    auto const file = SHiP::findFieldMapFile(magnet.file, directories);
    if (!file) {
      throw std::runtime_error("field_map_provider: magnet '" + magnet.name +
                               "': " + file.error());
    }
    try {
      auto& evaluator = loaded[{*file, magnet.map}];
      if (!evaluator) {
        auto const map = SHiP::readFieldMap(file->string(), magnet.map);
        evaluator = SHiP::makeFieldEvaluator(map);
        if (zero_outside) {
          evaluator = SHiP::zeroOutside(evaluator, SHiP::extent(map));
        } else if (auto const border = borderField(map); border > 0) {
          spdlog::warn(
              "field_map_provider: map '{}' in '{}' has up to {:.3g} T on the "
              "border of its grid. Outside the grid Geant4 keeps that field "
              "(outside_map: 'clamp'), while the reconstruction sees none; "
              "set outside_map: 'zero' to match it",
              magnet.map, file->string(), border);
        }
      }
      regions.push_back(
          {.name = magnet.name,
           .volume_pattern = magnet.volume_pattern,
           .field = SHiP::translated(evaluator, magnet.translation)});
    } catch (std::exception const& e) {
      throw std::runtime_error("field_map_provider: magnet '" + magnet.name +
                               "': " + e.what());
    }
  }
  return regions;
}

}  // namespace

PHLEX_REGISTER_RESOURCES(r, config) {
  auto const placements = config.get_if_present<std::string>("placements");
  auto const entries =
      config.get_if_present<std::vector<phlex::configuration>>("magnets");
  if (placements.has_value() == entries.has_value()) {
    throw std::invalid_argument(
        "field_map_provider: set exactly one of 'placements' (a placement "
        "manifest) and 'magnets' (a list of magnets)");
  }
  // Bare manifest and map names are looked up in $SHIPFIELD_ROOT/share/field/,
  // where the ship-field-maps package installs placements.json and its maps.
  auto const outside =
      config.get_if_present<std::string>("outside_map").value_or("zero");
  if (outside != "clamp" && outside != "zero") {
    throw std::invalid_argument(
        "field_map_provider: outside_map must be 'clamp' or 'zero', not '" +
        outside + "'");
  }
  auto const directories = SHiP::fieldMapDirectoriesFromEnvironment();
  auto const magnets = placements
                           ? magnetsFromManifest(*placements, directories)
                           : magnetsFromConfig(*entries);
  auto regions = loadRegions(magnets, directories, outside == "zero");

  r.add_unlimited_resource<SHiP::aegir::FieldResource>(
      std::make_unique<SHiP::FieldMapSource>(std::move(regions)));
}
