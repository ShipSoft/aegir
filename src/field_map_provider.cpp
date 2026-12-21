// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// field_map_provider.cpp — Phlex resource plugin for magnetic field maps in
// the SHiP field-map format (field_service docs/field_map_format.md). Builds a
// SHiP::FieldMapSource and registers it as the FieldResource. The magnets
// come either from a placement manifest (`placements`, field_service
// docs/placements_format.md) or from a jsonnet `magnets` list.

#include <SHiP/Units.hpp>
#include <algorithm>
#include <cmath>
#include <filesystem>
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
  auto const directories = SHiP::fieldMapDirectoriesFromEnvironment();
  auto const magnets = placements
                           ? magnetsFromManifest(*placements, directories)
                           : magnetsFromConfig(*entries);
  auto regions = SHiP::loadFieldRegions(magnets, directories);
  if (!regions) {
    throw std::runtime_error("field_map_provider: " + regions.error());
  }

  r.add_unlimited_resource<SHiP::aegir::FieldResource>(
      std::make_unique<SHiP::FieldMapSource>(std::move(*regions)));
}
