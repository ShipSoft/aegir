// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// plane_particles.hpp — replayable record of the tracks a scoring plane
// recorded
//
// A scoring plane with record_particles marks the tracks crossing it. At the
// end of the event these become the `plane_particles` product: one
// MCParticle per marked track, with HepMC status 1 and the track's state where
// it entered the plane, so that a later stage replays it from the plane, plus
// the track's full ancestry. The first ancestor is the same track at its
// origin, then come the Geant4 tracks it descends from (all with status
// simulation_history) up to the primary, then the primary's generator mothers
// with their own status. A marked track descended from another marked track
// (e.g. a delta ray made before its parent reached the plane) is kept: the
// replay starts its ancestor at the plane, which does not make it again.
// Nothing else has status 1, so geant4_module tracks exactly the marked
// tracks on replay.
//
// Free of Geant4 so that it can be tested on its own.

#pragma once

#include <SHiP/MCParticle.hpp>
#include <SHiP/SimParticle.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "hepmc_status.hpp"
#include "sim_particle_convert.hpp"

namespace SHiP::aegir {

/// A track a recording plane marked. `particle` holds the track's PDG code,
/// position, momentum, total energy and time where it entered the plane.
struct PlaneCrossing {
  int track_id = 0;
  SHiP::MCParticle particle;
};

/// Build the replay record of `recorded` (in crossing order; later crossings
/// of a track are ignored).
///
/// `find_track(id)` returns the SimParticle recorded for a track id, or
/// nullptr. `primary_source` maps the track id of every primary to the index
/// of the `generator` particle it was made from. Mother indices in the result
/// point into the result itself (SHiP::mothers_are_consistent holds).
///
/// Throws std::logic_error if an ancestor cannot be found: the record would
/// otherwise end silently in the middle of a chain.
template <typename FindTrack>
std::vector<SHiP::MCParticle> build_plane_particles(
    std::vector<PlaneCrossing> const& recorded, FindTrack const& find_track,
    std::unordered_map<int, std::size_t> const& primary_source,
    std::vector<SHiP::MCParticle> const& generator) {
  std::vector<SHiP::MCParticle> out;
  if (recorded.empty()) {
    return out;
  }

  // What each output entry stands for, to resolve its mothers afterwards.
  enum class Kind : std::uint8_t {
    crossing,   // a recorded track where it entered the plane
    track,      // a Geant4 track at its origin
    generator,  // a generator entry
  };
  struct Origin {
    Kind kind = Kind::crossing;
    std::size_t key = 0;  // track id, or generator index
    int parent_id = 0;    // Geant4 parent track id (Kind::track only)
  };
  std::vector<Origin> origins;
  std::unordered_map<int, std::size_t> track_index;
  std::unordered_map<std::size_t, std::size_t> generator_index;

  auto add_generator = [&](std::size_t g, int status) {
    if (auto const it = generator_index.find(g); it != generator_index.end()) {
      return it->second;
    }
    auto mc = generator.at(g);
    mc.status = status;
    mc.mother_id = -1;
    mc.mothers.clear();
    generator_index.emplace(g, out.size());
    origins.push_back({.kind = Kind::generator, .key = g});
    out.push_back(std::move(mc));
    return out.size() - 1;
  };

  auto const add_track = [&](int id, int status) {
    if (auto const it = track_index.find(id); it != track_index.end()) {
      return it->second;
    }
    // A primary is the generator particle it was made from.
    if (auto const it = primary_source.find(id); it != primary_source.end()) {
      auto const index = add_generator(it->second, status);
      track_index.emplace(id, index);
      return index;
    }
    auto const* sp = find_track(id);
    if (sp == nullptr) {
      throw std::logic_error("plane_particles: no record of track " +
                             std::to_string(id) +
                             ", an ancestor of a recorded track");
    }
    auto mc = to_mc_particle(*sp);
    mc.status = status;
    track_index.emplace(id, out.size());
    origins.push_back({.kind = Kind::track,
                       .key = static_cast<std::size_t>(id),
                       .parent_id = sp->parent_id});
    out.push_back(std::move(mc));
    return out.size() - 1;
  };

  std::unordered_set<int> added;
  for (auto const& crossing : recorded) {
    auto const id = crossing.track_id;
    if (added.contains(id)) {
      continue;
    }
    added.insert(id);
    auto mc = crossing.particle;
    mc.status = hepmc::final_state;
    origins.push_back(
        {.kind = Kind::crossing, .key = static_cast<std::size_t>(id)});
    out.push_back(std::move(mc));
  }

  // Resolve mothers; entries appended on the way are resolved in turn. A
  // generator ancestor marked final state was tracked itself
  // (track_all_primaries), so it is history here, not something to replay.
  auto const ancestor_status = [](int status) {
    return hepmc::is_final_state(status) ? hepmc::simulation_history : status;
  };
  for (std::size_t i = 0; i < out.size(); ++i) {
    auto const origin = origins[i];
    std::vector<std::int32_t> mothers;
    if (origin.kind == Kind::crossing) {
      // The track at the plane descends from the same track at its origin.
      mothers.push_back(static_cast<std::int32_t>(
          add_track(static_cast<int>(origin.key), hepmc::simulation_history)));
    } else if (origin.kind == Kind::track) {
      if (origin.parent_id == 0) {
        throw std::logic_error("plane_particles: primary track " +
                               std::to_string(origin.key) +
                               " is missing from primary_source");
      }
      mothers.push_back(static_cast<std::int32_t>(
          add_track(origin.parent_id, hepmc::simulation_history)));
    } else {
      auto const& source = generator.at(origin.key);
      auto generator_mothers = source.mothers;
      if (generator_mothers.empty() && source.mother_id >= 0) {
        generator_mothers.push_back(source.mother_id);  // pre-v0.5 data
      }
      for (auto const m : generator_mothers) {
        // The generator sources only write valid links, so anything else is
        // a broken input. Dropping the link would make the entry look like a
        // root to anyone reading the ancestry, so it is an error, as a
        // missing track is.
        if (m < 0 || std::cmp_greater_equal(m, generator.size()) ||
            std::cmp_equal(m, origin.key)) {
          throw std::out_of_range(
              "plane_particles: generator entry " + std::to_string(origin.key) +
              " has the invalid mother " + std::to_string(m) + " (" +
              std::to_string(generator.size()) + " generator entries)");
        }
        auto const g = static_cast<std::size_t>(m);
        // Mother cycles terminate because add_generator() memoises in
        // generator_index before resolving mothers.
        auto const idx = static_cast<std::int32_t>(
            add_generator(g, ancestor_status(generator.at(g).status)));
        if (!std::ranges::contains(mothers, idx)) {
          mothers.push_back(idx);
        }
      }
    }
    out[i].mother_id = mothers.empty() ? -1 : mothers.front();
    out[i].mothers = std::move(mothers);
  }
  return out;
}

}  // namespace SHiP::aegir
