// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// sensitive_volumes_test.cpp — detector ids and id_depths of
// sensitive_volumes entries

#include "sensitive_volumes.hpp"

#include <SHiP/detectors/detector_id.hpp>
#include <boost/json.hpp>
#include <cstdint>
#include <format>
#include <print>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "checker.hpp"
#include "phlex/configuration.hpp"

namespace {

using SHiP::aegir::test::Checker;

// The SimHit::detector_id of `d`.
std::int32_t id(SHiP::detector_id d) { return static_cast<std::int32_t>(d); }

// A configuration read from `json`.
phlex::configuration config(std::string_view json) {
  return phlex::configuration{boost::json::parse(json).as_object()};
}

// Whether reading `json` throws std::invalid_argument.
bool rejects(std::string_view json) {
  try {
    (void)SHiP::aegir::read_sensitive_volumes(config(json));
  } catch (std::invalid_argument const&) {
    return true;
  }
  return false;
}

}  // namespace

int main() {
  using SHiP::aegir::detector_id_for_pattern;
  using SHiP::aegir::detector_id_from_name;
  using SHiP::aegir::kTestFixtureDetectorId;
  using SHiP::aegir::read_sensitive_volumes;
  using enum SHiP::detector_id;
  Checker check;

  for (auto const& [pattern, expected] :
       std::vector<std::pair<std::string_view, std::int32_t>>{
           {"UpstreamTagger", id(UpstreamTagger)},
           {"upstream_tagger", id(UpstreamTagger)},
           {"SurroundTagger", id(SurroundTagger)},
           {"StrawTubes", id(StrawTubes)},
           {"trackers", id(StrawTubes)},
           {"Calorimeter", id(Calorimeter)},
           {"calorimeter", id(Calorimeter)},
           // Both used to come out as Calorimeter.
           {"TimingDetector", id(TimingDetector)},
           {"timing_detector", id(TimingDetector)},
           {"Scoring", kTestFixtureDetectorId},
           {"ScoringPlane", kTestFixtureDetectorId},
       }) {
    check(detector_id_for_pattern(pattern) == expected,
          std::format("pattern {}", pattern));
  }

  auto const unknown_pattern = detector_id_for_pattern("StrawTube");
  check(!unknown_pattern && unknown_pattern.error().contains("'StrawTube'"),
        "an unknown pattern is an error");

  check(detector_id_from_name("TimingDetector") == id(TimingDetector),
        "detector name");
  check(detector_id_from_name("test_fixture") == kTestFixtureDetectorId,
        "test_fixture name");
  auto const pattern_as_name = detector_id_from_name("trackers");
  check(!pattern_as_name &&
            pattern_as_name.error().starts_with("unknown detector 'trackers'"),
        "detector names are not patterns");

  auto const mixed = read_sensitive_volumes(config(R"({"sensitive_volumes": [
      "trackers",
      {"pattern": "straw_gas", "detector": "StrawTubes"},
      {"pattern": "bar", "detector": "TimingDetector"}]})"));
  check(mixed.size() == 3, "mixed: every entry is read");
  check(mixed.size() == 3 && mixed[0].pattern == "trackers" &&
            mixed[0].detector_id == id(StrawTubes),
        "mixed: pattern entry");
  check(mixed.size() == 3 && mixed[1].pattern == "straw_gas" &&
            mixed[1].detector_id == id(StrawTubes),
        "mixed: two entries may share a detector");
  check(mixed.size() == 3 && mixed[2].pattern == "bar" &&
            mixed[2].detector_id == id(TimingDetector),
        "mixed: explicit entry");

  auto const depths = read_sensitive_volumes(config(R"({"sensitive_volumes": [
      "trackers",
      "StrawTubes",
      {"pattern": "straw_gas", "detector": "StrawTubes", "id_depth": 1}]})"));
  check(
      depths.size() == 3 && depths[0].id_depth == 0 && depths[1].id_depth == 0,
      "id_depth: 0 for bare patterns, even the straw ones");
  check(depths.size() == 3 && depths[2].id_depth == 1,
        "id_depth: read from an entry");
  check(mixed.size() == 3 && mixed[1].id_depth == 0,
        "id_depth: 0 when an entry leaves it out");

  // `name` matches one volume exactly; `pattern` matches by substring.
  auto const exact = read_sensitive_volumes(config(R"({"sensitive_volumes": [
      {"name": "straw_gas", "detector": "StrawTubes", "id_depth": 1},
      {"pattern": "straw_gas", "detector": "StrawTubes"}]})"));
  check(exact.size() == 2 && exact[0].exact &&
            exact[0].pattern == "straw_gas" && exact[0].id_depth == 1 &&
            !exact[1].exact && !mixed[0].exact,
        "name: read as an exact match");
  check(exact.size() == 2 && exact[0].matches("straw_gas") &&
            !exact[0].matches("straw_gas_inner") &&
            !exact[0].matches("big_straw_gas"),
        "name: matches only that volume");
  check(exact.size() == 2 && exact[1].matches("straw_gas_inner") &&
            exact[1].matches("big_straw_gas"),
        "pattern: matches by substring");
  check(exact.size() == 2 && exact[0].describe() == "name 'straw_gas'" &&
            exact[1].describe() == "pattern 'straw_gas'",
        "describe: says which kind of entry it is");

  check(read_sensitive_volumes(config(R"({"sensitive_volumes": []})")).empty(),
        "an empty list");

  // phlex's own error for a missing key.
  bool threw = false;
  try {
    (void)read_sensitive_volumes(config("{}"));
  } catch (std::runtime_error const&) {
    threw = true;
  }
  check(threw, "a missing sensitive_volumes");
  check(rejects(R"({"sensitive_volumes": ["StrawTube"]})"),
        "an unknown pattern");
  check(rejects(R"({"sensitive_volumes": [{"detector": "StrawTubes"}]})"),
        "an entry without a pattern");
  check(rejects(R"({"sensitive_volumes": [{"pattern": "straw_gas"}]})"),
        "an entry without a detector");
  check(rejects(R"({"sensitive_volumes":
                    [{"pattern": "straw_gas", "detector": "Straws"}]})"),
        "an unknown detector");
  check(rejects(R"({"sensitive_volumes": [{"pattern": "straw_gas",
                    "detector": "StrawTubes", "kind": "straws"}]})"),
        "an unknown key");
  check(rejects(R"({"sensitive_volumes": [{"pattern": "straw_gas",
                    "detector": "StrawTubes", "name": "straw_gas"}]})"),
        "both a pattern and a name");
  check(rejects(R"({"sensitive_volumes": [{"name": "", "detector":
                    "StrawTubes"}]})"),
        "an empty name");
  check(rejects(R"({"sensitive_volumes": [42]})"), "a number entry");
  check(rejects(R"({"sensitive_volumes": [{"pattern": "straw_gas",
                    "detector": "StrawTubes", "id_depth": -1}]})"),
        "a negative id_depth");
  check(rejects(R"({"sensitive_volumes": [{"pattern": "straw_gas",
                    "detector": "StrawTubes", "id_depth": "wall"}]})"),
        "an id_depth that is not a number");

  if (check.failures == 0) {
    std::println("sensitive_volumes: all checks passed");
  }
  return check.failures == 0 ? 0 : 1;
}
