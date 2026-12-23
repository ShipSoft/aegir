// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// worker_event_store_test.cpp — WorkerEventStore unit tests: looking a track
// up, and writing the ancestry of the tracks a scoring plane recorded

#include "worker_event_store.hpp"

#include <SHiP/SimHit.hpp>
#include <SHiP/SimParticle.hpp>
#include <cstddef>
#include <print>
#include <vector>

#include "checker.hpp"

namespace {

using SHiP::aegir::g4::kMaxPreReserve;
using SHiP::aegir::g4::WorkerEventStore;
using SHiP::aegir::test::Checker;

SHiP::SimParticle make_particle(int id, int parent) {
  SHiP::SimParticle p;
  p.track_id = id;
  p.parent_id = parent;
  return p;
}

// Record a track above the particle_ke_cut, as the tracking action does.
void add_particle(WorkerEventStore& store, int id, int parent) {
  store.track_index.set_particle(id, store.particles.size());
  store.particles.push_back(make_particle(id, parent));
}

// Record a track below the particle_ke_cut, kept for its descendants only.
void add_lineage(WorkerEventStore& store, int id, int parent) {
  store.track_index.set_lineage(id, store.lineage.size());
  store.lineage.push_back(make_particle(id, parent));
}

std::vector<int> written_ids(WorkerEventStore const& store) {
  std::vector<int> ids;
  ids.reserve(store.particles.size());
  for (auto const& p : store.particles) {
    ids.push_back(p.track_id);
  }
  return ids;
}

void test_find_track(Checker& check) {
  WorkerEventStore store;
  add_particle(store, 1, 0);
  add_lineage(store, 2, 1);
  add_particle(store, 3, 2);

  check(store.find_track(1) == store.particles.data(),
        "a written track is found");
  check(store.find_track(2) == store.lineage.data(),
        "a track kept as lineage is found");
  check(store.find_track(3) == &store.particles[1],
        "tracks are found by id, not by position");
  check(store.find_track(4) == nullptr, "an unrecorded track is not found");
  check(store.find_track(0) == nullptr, "track id 0 is not a track");

  WorkerEventStore const empty;
  check(empty.find_track(1) == nullptr, "an empty store finds nothing");
}

void test_nothing_recorded_writes_nothing(Checker& check) {
  WorkerEventStore store;
  add_particle(store, 1, 0);
  add_lineage(store, 2, 1);

  store.persist_ancestry();
  check(written_ids(store) == std::vector{1},
        "without a recorded track the lineage stays unwritten");
}

// 1 (written) -> 2 (lineage) -> 3 (lineage) -> 4 (written, recorded), and an
// unrelated lineage track 5.
void test_the_ancestry_of_a_recorded_track_is_written(Checker& check) {
  WorkerEventStore store;
  add_particle(store, 1, 0);
  add_lineage(store, 2, 1);
  add_lineage(store, 3, 2);
  add_particle(store, 4, 3);
  add_lineage(store, 5, 1);
  store.recorded_tracks.push_back({.track_id = 4, .particle = {}});

  store.persist_ancestry();
  // The walk goes from the recorded track to the primary and continues
  // through tracks that are already written.
  check(written_ids(store) == std::vector{1, 4, 3, 2},
        "the lineage ancestors are appended, nearest first");
  check(store.find_track(3) == &store.particles[2] &&
            store.find_track(2) == &store.particles[3],
        "the track index points at the written copies");
  check(store.find_track(5) == &store.lineage[2],
        "a lineage track outside the ancestry stays unwritten");

  store.persist_ancestry();
  check(written_ids(store).size() == 4,
        "writing the ancestry twice adds nothing");
}

void test_a_recorded_lineage_track_is_written_itself(Checker& check) {
  WorkerEventStore store;
  add_particle(store, 1, 0);
  add_lineage(store, 2, 1);
  store.recorded_tracks.push_back({.track_id = 2, .particle = {}});

  store.persist_ancestry();
  check(written_ids(store) == std::vector{1, 2},
        "a recorded track below the cut is written");
}

// Two recorded tracks, 4 and 5, share the lineage ancestor 2.
void test_shared_ancestors_are_written_once(Checker& check) {
  WorkerEventStore store;
  add_particle(store, 1, 0);
  add_lineage(store, 2, 1);
  add_lineage(store, 4, 2);
  add_lineage(store, 5, 2);
  store.recorded_tracks.push_back({.track_id = 4, .particle = {}});
  store.recorded_tracks.push_back({.track_id = 5, .particle = {}});
  // A track that crosses twice is recorded twice.
  store.recorded_tracks.push_back({.track_id = 4, .particle = {}});

  store.persist_ancestry();
  check(written_ids(store) == std::vector{1, 4, 2, 5},
        "a shared ancestor is written once, in the order it is reached");
}

void test_an_unrecorded_ancestor_ends_the_walk(Checker& check) {
  WorkerEventStore store;
  // Track 2 was never recorded: its child 3 names a parent the store lacks.
  add_lineage(store, 3, 2);
  store.recorded_tracks.push_back({.track_id = 3, .particle = {}});
  store.recorded_tracks.push_back({.track_id = 9, .particle = {}});

  store.persist_ancestry();
  check(written_ids(store) == std::vector{3},
        "the walk stops at a track the store does not hold");
}

SHiP::SimHit make_hit(int track) {
  SHiP::SimHit h;
  h.track_id = track;
  return h;
}

void test_merged_hits_follow_their_first_steps(Checker& check) {
  WorkerEventStore store;
  // A scoring-plane hit written while stepping, then the merged hits two
  // detectors left in turn, numbered by their first steps.
  store.hits.push_back(make_hit(9));
  store.merged.emplace_back(2, make_hit(3));
  store.merged.emplace_back(0, make_hit(1));
  store.merged.emplace_back(1, make_hit(2));
  store.flush_merged_hits();
  std::vector<int> ids;
  for (auto const& h : store.hits) {
    ids.push_back(h.track_id);
  }
  check(ids == std::vector{9, 1, 2, 3},
        "merged hits follow the plane hits, in the order of their first steps");
  check(store.merged.empty(), "the merged buffer is emptied");
}

void test_an_outsized_merged_buffer_is_released(Checker& check) {
  WorkerEventStore store;
  store.merged.reserve(kMaxPreReserve + 1);
  store.merged_seq = 5;
  store.reset_merged_hits();
  check(store.merged.capacity() <= kMaxPreReserve,
        "an outlier event's merged buffer is released");
  check(store.merged_seq == 0, "the numbering starts again");
  store.merged.reserve(16);
  auto const kept = store.merged.capacity();
  store.reset_merged_hits();
  check(store.merged.capacity() == kept, "a small buffer is kept for reuse");
}

}  // namespace

int main() {
  Checker check;
  test_find_track(check);
  test_nothing_recorded_writes_nothing(check);
  test_the_ancestry_of_a_recorded_track_is_written(check);
  test_a_recorded_lineage_track_is_written_itself(check);
  test_shared_ancestors_are_written_once(check);
  test_an_unrecorded_ancestor_ends_the_walk(check);
  test_merged_hits_follow_their_first_steps(check);
  test_an_outsized_merged_buffer_is_released(check);
  if (check.failures != 0) {
    std::println(stderr, "{} check(s) failed", check.failures);
    return 1;
  }
  std::println("worker_event_store_test: all checks passed");
  return 0;
}
