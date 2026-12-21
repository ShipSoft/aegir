// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// worker_event_store.hpp — what one Geant4 worker records for the event it
// is processing
//
// Free of Geant4 so that it can be tested on its own.

#pragma once

#include <SHiP/SimHit.hpp>
#include <SHiP/SimParticle.hpp>
#include <algorithm>
#include <cstdint>
#include <unordered_set>
#include <utility>
#include <vector>

#include "plane_particles.hpp"
#include "track_index.hpp"

namespace SHiP::aegir::g4 {

// The hits and particles of the event a Geant4 worker is processing.
//
// Each worker owns one store. The sensitive detectors and the tracking
// action of that worker are constructed with a reference to it and write
// into it while Geant4 processes the event; the module reads the result out
// when the event is done. Nothing in it is shared between threads.
struct WorkerEventStore {
  std::vector<SimHit> hits;
  std::vector<SimParticle> particles;
  // Tracks a record_particles scoring plane marked for replay, with their
  // state at the crossing, in crossing order.
  std::vector<PlaneCrossing> recorded_tracks;
  // Tracks below particle_ke_cut, kept only while a plane records particles
  // so that a recorded track's ancestry never breaks. Those in that ancestry
  // are moved to `particles` by persist_ancestry(); the rest are dropped.
  std::vector<SimParticle> lineage;
  // Dense track_id -> slot index into `particles` (>= 0) or `lineage` (<= -2).
  TrackIndex track_index;
  // sd_mode 'merged': each detector has its own MergedScoringSD, so the
  // order one of them keeps is not the event's. Every new merged hit takes
  // the next number of the event, `merged_seq`; at the end of the event each
  // sensitive detector leaves its hits in `merged`, and flush_merged_hits()
  // appends them to `hits` in that order.
  std::uint64_t merged_seq = 0;
  std::vector<std::pair<std::uint64_t, SimHit>> merged;

  // Start an event's merged hits. An outlier event's buffer is released
  // rather than kept for the worker's lifetime.
  void reset_merged_hits() {
    merged_seq = 0;
    merged.clear();
    if (merged.capacity() > kMaxPreReserve) {
      release_buffer(merged);
    }
  }

  // Append the event's merged hits to `hits`, in the order of their first
  // step.
  void flush_merged_hits() {
    std::ranges::sort(merged, {}, &std::pair<std::uint64_t, SimHit>::first);
    for (auto& [seq, hit] : merged) {
      hits.push_back(std::move(hit));
    }
    merged.clear();
  }

  // The record of a track, from `particles` or `lineage`; nullptr if none.
  [[nodiscard]] SimParticle const* find_track(int track_id) const {
    auto const slot = track_index.get(track_id);
    if (TrackIndex::is_particle(slot)) {
      return &particles[TrackIndex::decode_particle(slot)];
    }
    if (TrackIndex::is_lineage(slot)) {
      return &lineage[TrackIndex::decode_lineage(slot)];
    }
    return nullptr;
  }

  // Write the whole ancestry of the recorded tracks, the tracks themselves
  // included: append each one found only in `lineage` (below
  // particle_ke_cut) to `particles`, so that sim_particles holds the full
  // history of every recorded track and every parent_id along it resolves. A
  // track above the cut can have a parent below it, so the walk continues
  // through tracks that are already written.
  void persist_ancestry() {
    std::unordered_set<int> seen;
    for (auto const& crossing : recorded_tracks) {
      auto id = crossing.track_id;
      while (id != 0 && seen.insert(id).second) {
        auto const slot = track_index.get(id);
        if (TrackIndex::is_particle(slot)) {
          id = particles[TrackIndex::decode_particle(slot)].parent_id;
          continue;
        }
        if (!TrackIndex::is_lineage(slot)) {
          break;
        }
        auto const lineage_idx = TrackIndex::decode_lineage(slot);
        track_index.set_particle(id, particles.size());
        particles.push_back(lineage[lineage_idx]);
        id = particles.back().parent_id;
      }
    }
  }
};

}  // namespace SHiP::aegir::g4
