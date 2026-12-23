// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// sensitive_volumes.hpp — the geometry's sensitive volumes and their
// detector ids
//
// Reads a geometry provider's `sensitive_volumes` list and resolves each
// entry's SimHit::detector_id once, at configuration time, so that a bad
// entry fails before any Geant4 object exists. Kept free of Geant4.

#pragma once

#include <SHiP/detectors/detector_id.hpp>
#include <boost/json.hpp>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <format>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "phlex/configuration.hpp"

namespace SHiP::aegir {

/// One `sensitive_volumes` entry: the logical volumes whose names contain
/// `pattern`, or with `exact` are `pattern`, get a sensitive detector, and
/// their hits carry `detector_id` and, as geometry_node_id, the copy number
/// `id_depth` levels above the hit's volume (0: the volume itself; see
/// geometry_node_id.hpp).
struct SensitiveVolume {
  std::string pattern;
  std::int32_t detector_id;
  int id_depth = 0;
  bool exact = false;

  /// Whether a logical volume called `volume_name` belongs to this entry.
  [[nodiscard]] bool matches(std::string_view volume_name) const {
    return exact ? volume_name == pattern
                 : volume_name.find(pattern) != std::string_view::npos;
  }

  /// The entry as it reads in the configuration, for messages.
  [[nodiscard]] std::string describe() const {
    return std::format("{} '{}'", exact ? "name" : "pattern", pattern);
  }
};

/// SimHit::detector_id of hits in the toy geometries' "Scoring" planes (the
/// builtin geometry and the target-only GDML), which belong to no SHiP
/// subsystem. Kept clear of SHiP::detector_id (0-4), of the -1 of a volume
/// without an id and of the scoring planes' 100, and inside the output
/// module's h_hit_detector range.
inline constexpr std::int32_t kTestFixtureDetectorId = 99;

/// The detector id of a bare `sensitive_volumes` pattern. The correspondence
/// between a volume-name pattern and a SHiP::detector_id is a fact about the
/// geometry, so the known patterns are listed here rather than restated in
/// every workflow.
[[nodiscard]] inline std::expected<std::int32_t, std::string>
detector_id_for_pattern(std::string_view pattern) {
  auto const id = [](SHiP::detector_id d) {
    return static_cast<std::int32_t>(d);
  };
  if (pattern == "UpstreamTagger" || pattern == "upstream_tagger") {
    return id(SHiP::detector_id::UpstreamTagger);
  }
  if (pattern == "SurroundTagger") {
    return id(SHiP::detector_id::SurroundTagger);
  }
  if (pattern == "StrawTubes" || pattern == "trackers") {
    return id(SHiP::detector_id::StrawTubes);
  }
  if (pattern == "Calorimeter" || pattern == "calorimeter") {
    return id(SHiP::detector_id::Calorimeter);
  }
  if (pattern == "TimingDetector" || pattern == "timing_detector") {
    return id(SHiP::detector_id::TimingDetector);
  }
  if (pattern == "Scoring" || pattern == "ScoringPlane") {
    return kTestFixtureDetectorId;
  }
  return std::unexpected{"no detector id for pattern '" + std::string{pattern} +
                         "'"};
}

/// The detector id of a `detector` name in a `sensitive_volumes` entry: one
/// of the SHiP::detector_id enumerators, or `test_fixture` for
/// kTestFixtureDetectorId.
[[nodiscard]] inline std::expected<std::int32_t, std::string>
detector_id_from_name(std::string_view name) {
  using enum SHiP::detector_id;
  if (name == "test_fixture") {
    return kTestFixtureDetectorId;
  }
  for (auto const [known, id] : {std::pair{"UpstreamTagger", UpstreamTagger},
                                 std::pair{"SurroundTagger", SurroundTagger},
                                 std::pair{"StrawTubes", StrawTubes},
                                 std::pair{"Calorimeter", Calorimeter},
                                 std::pair{"TimingDetector", TimingDetector}}) {
    if (name == known) {
      return static_cast<std::int32_t>(id);
    }
  }
  return std::unexpected{
      "unknown detector '" + std::string{name} +
      "' (expected UpstreamTagger, SurroundTagger, StrawTubes, Calorimeter, "
      "TimingDetector or test_fixture)"};
}

[[noreturn]] inline void sensitive_volume_error(std::size_t index,
                                                std::string const& what) {
  throw std::invalid_argument("sensitive_volumes entry #" +
                              std::to_string(index) +
                              " (counting from 0): " + what);
}

/// Read the `sensitive_volumes` list of a geometry provider's configuration.
/// Each entry is either a volume-name pattern, whose detector id comes from
/// detector_id_for_pattern() and whose id_depth is 0, or
/// `{pattern: ..., detector: ...}`, which names the detector itself and may
/// add `id_depth` (default 0). In that form, `name` instead of `pattern`
/// matches only the logical volume of exactly that name. The two forms can be
/// mixed. A bare pattern
/// gets no other depth because it matches by substring, so it can catch
/// volumes at several levels (`trackers` matches the stations, frames and
/// straw walls as well as the gas), for which no one depth is right.
[[nodiscard]] inline std::vector<SensitiveVolume> read_sensitive_volumes(
    phlex::configuration const& config) {
  // phlex::configuration only reads lists of one kind, so read the entries
  // as raw JSON values and tell the two forms apart here.
  auto const entries =
      config.get<std::vector<boost::json::value>>("sensitive_volumes");
  std::vector<SensitiveVolume> volumes;
  volumes.reserve(entries.size());
  for (std::size_t i = 0; i < entries.size(); ++i) {
    auto const& entry = entries[i];
    if (entry.is_string()) {
      std::string pattern{entry.as_string()};
      auto const detector_id = detector_id_for_pattern(pattern);
      if (!detector_id) {
        sensitive_volume_error(
            i, std::format("no detector id is known for pattern '{0}'; write "
                           "it as {{pattern: '{0}', detector: ...}} to name "
                           "the detector",
                           pattern));
      }
      volumes.push_back(
          {.pattern = std::move(pattern), .detector_id = *detector_id});
      continue;
    }
    if (!entry.is_object()) {
      sensitive_volume_error(
          i, "expected a pattern or {pattern: ..., detector: ...}");
    }
    auto const object = boost::json::value_to<phlex::configuration>(entry);
    for (auto const& key : object.keys()) {
      if (key != "pattern" && key != "name" && key != "detector" &&
          key != "id_depth") {
        sensitive_volume_error(i, "unknown key '" + key + "'");
      }
    }
    auto pattern = object.get_if_present<std::string>("pattern");
    auto name = object.get_if_present<std::string>("name");
    auto const detector = object.get_if_present<std::string>("detector");
    if (pattern && name) {
      sensitive_volume_error(i, "give either 'pattern' or 'name', not both");
    }
    bool const exact = name.has_value();
    if (exact) {
      pattern = std::move(name);
    }
    if (!pattern || pattern->empty()) {
      sensitive_volume_error(i, "no 'pattern' or 'name'");
    }
    if (!detector) {
      sensitive_volume_error(i,
                             std::format("no 'detector' for {} '{}'",
                                         exact ? "name" : "pattern", *pattern));
    }
    auto const detector_id = detector_id_from_name(*detector);
    if (!detector_id) {
      sensitive_volume_error(i, detector_id.error());
    }
    int id_depth = 0;
    try {
      id_depth = object.get_if_present<int>("id_depth").value_or(0);
    } catch (std::exception const&) {
      sensitive_volume_error(i, "'id_depth' must be an integer");
    }
    if (id_depth < 0) {
      sensitive_volume_error(
          i, "'id_depth' must be 0 or more, not " + std::to_string(id_depth));
    }
    volumes.push_back({.pattern = std::move(*pattern),
                       .detector_id = *detector_id,
                       .id_depth = id_depth,
                       .exact = exact});
  }
  return volumes;
}

}  // namespace SHiP::aegir
