// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// track_index_test.cpp — TrackIndex, prune_to_hit_ancestry, and take_compact
// unit tests

#include "track_index.hpp"

#include <SHiP/SimHit.hpp>
#include <SHiP/SimParticle.hpp>
#include <cstddef>
#include <print>
#include <vector>

#include "checker.hpp"

namespace {

using SHiP::aegir::g4::prune_to_hit_ancestry;
using SHiP::aegir::g4::release_buffer;
using SHiP::aegir::g4::take_compact;
using SHiP::aegir::g4::TrackIndex;
using SHiP::aegir::test::Checker;

SHiP::SimParticle make_particle(int id, int parent) {
  SHiP::SimParticle p;
  p.track_id = id;
  p.parent_id = parent;
  return p;
}

SHiP::SimHit make_hit(int track_id) {
  SHiP::SimHit h;
  h.track_id = track_id;
  return h;
}

void test_track_index(Checker& check) {
  TrackIndex idx;
  check(idx.get(-5) == TrackIndex::kUnrecorded, "negative id is unrecorded");
  check(idx.get(0) == TrackIndex::kUnrecorded, "zero id is unrecorded");
  check(idx.get(1) == TrackIndex::kUnrecorded, "unseen positive id unrecorded");
  check(!idx.contains(1), "unseen id not contained");
  check(!idx.particle_index(1).has_value(), "unseen particle_index nullopt");
  check(!idx.lineage_index(1).has_value(), "unseen lineage_index nullopt");

  // Non-positive inserts are ignored.
  idx.set_particle(0, 0);
  idx.set_particle(-3, 1);
  idx.set_lineage(0, 0);
  idx.set_lineage(-2, 1);
  check(!idx.contains(0), "set on 0 ignored");
  check(!idx.contains(-3), "set on negative id ignored");

  // Particle and lineage slots coexist without colliding.
  idx.set_particle(1, 0);
  idx.set_particle(10, 5);
  idx.set_lineage(2, 0);
  idx.set_lineage(7, 42);
  auto const p_slot = idx.get(1);
  auto const l_slot = idx.get(7);
  check(TrackIndex::is_particle(p_slot) && !TrackIndex::is_lineage(p_slot) &&
            TrackIndex::decode_particle(p_slot) == 0,
        "particle 1 slot helpers");
  check(TrackIndex::is_lineage(l_slot) && !TrackIndex::is_particle(l_slot) &&
            TrackIndex::decode_lineage(l_slot) == 42,
        "lineage 7 slot helpers");
  check(idx.particle_index(10) == std::size_t{5}, "particle 10 -> 5");
  check(idx.lineage_index(2) == std::size_t{0}, "lineage 2 -> 0");
  check(!idx.contains(5), "gap slot 5 remains unrecorded");

  // Promoting a lineage track to a particle overwrites its slot.
  idx.set_particle(2, 6);
  check(idx.particle_index(2) == std::size_t{6}, "promoted track 2 -> 6");
  check(!idx.lineage_index(2).has_value(), "promoted track 2 leaves lineage");

  // clear() keeps capacity; release() frees it.
  auto const cap_before = idx.capacity();
  idx.clear();
  check(!idx.contains(1) && !idx.contains(7), "cleared index forgets tracks");
  check(idx.capacity() == cap_before && cap_before > 0,
        "clear preserves capacity");
  idx.release();
  check(idx.capacity() == 0, "release frees capacity");
}

void test_prune_to_hit_ancestry(Checker& check) {
  // Tree:
  //   1 (primary) -> 2 -> 4 (hit)
  //               -> 3 (no hit) -> 5 (no hit)
  //   6 (primary, no hit)
  //   7 (primary) -> 8 (hit, twice)
  //   9 (in lineage only, not in particles)
  std::vector<SHiP::SimParticle> particles{
      make_particle(1, 0), make_particle(2, 1), make_particle(3, 1),
      make_particle(4, 2), make_particle(5, 3), make_particle(6, 0),
      make_particle(7, 0), make_particle(8, 7),
  };
  TrackIndex idx;
  for (std::size_t i = 0; i < particles.size(); ++i) {
    idx.set_particle(particles[i].track_id, i);
  }
  idx.set_lineage(9, 0);

  std::vector<SHiP::SimHit> const hits{
      make_hit(4), make_hit(8),  make_hit(8),   make_hit(9),
      make_hit(0), make_hit(-1), make_hit(999),
  };
  prune_to_hit_ancestry(particles, hits, idx);

  std::vector<int> kept_ids;
  kept_ids.reserve(particles.size());
  for (auto const& p : particles) {
    kept_ids.push_back(p.track_id);
  }
  std::vector<int> const expected{1, 2, 4, 7, 8};
  check(kept_ids == expected, "keeps hit tracks and ancestors in order");

  // Empty hits drops all particles (with a fresh index matching the vector).
  std::vector<SHiP::SimParticle> non_empty{make_particle(1, 0)};
  TrackIndex empty_hits_idx;
  empty_hits_idx.set_particle(1, 0);
  prune_to_hit_ancestry(non_empty, {}, empty_hits_idx);
  check(non_empty.empty(), "empty hits clears particles");

  // Self-parent cycle terminates cleanly.
  std::vector<SHiP::SimParticle> cyclic{make_particle(1, 1)};
  TrackIndex cyclic_idx;
  cyclic_idx.set_particle(1, 0);
  prune_to_hit_ancestry(cyclic, {make_hit(1)}, cyclic_idx);
  check(cyclic.size() == 1 && cyclic[0].track_id == 1,
        "self-parent cycle terminates");
}

void test_lineage_promotion_and_prune(Checker& check) {
  // Multi-generation chain spanning particles and lineage:
  //   1 (particle) -> 2 (lineage) -> 3 (lineage) -> 4 (particle, hit)
  //   5 (particle, unhit)
  //   6 (lineage, unhit)
  std::vector<SHiP::SimParticle> particles{
      make_particle(1, 0),
      make_particle(4, 3),
      make_particle(5, 0),
  };
  std::vector<SHiP::SimParticle> const lineage{
      make_particle(2, 1),
      make_particle(3, 2),
      make_particle(6, 5),
  };
  TrackIndex idx;
  for (std::size_t i = 0; i < particles.size(); ++i) {
    idx.set_particle(particles[i].track_id, i);
  }
  for (std::size_t i = 0; i < lineage.size(); ++i) {
    idx.set_lineage(lineage[i].track_id, i);
  }

  // Promote ancestry of track 4 (as persist_ancestry does): 4 -> 3 -> 2 -> 1.
  for (int id = 4; id != 0;) {
    auto const slot = idx.get(id);
    if (TrackIndex::is_particle(slot)) {
      id = particles[TrackIndex::decode_particle(slot)].parent_id;
    } else if (TrackIndex::is_lineage(slot)) {
      auto const lidx = TrackIndex::decode_lineage(slot);
      idx.set_particle(id, particles.size());
      particles.push_back(lineage[lidx]);
      id = particles.back().parent_id;
    } else {
      break;
    }
  }

  check(idx.particle_index(3) == std::size_t{3}, "promoted track 3 in index");
  check(idx.particle_index(2) == std::size_t{4}, "promoted track 2 in index");
  check(idx.lineage_index(6) == std::size_t{2}, "unpromoted 6 stays lineage");

  prune_to_hit_ancestry(particles, {make_hit(4)}, idx);
  std::vector<int> kept_ids;
  kept_ids.reserve(particles.size());
  for (auto const& p : particles) {
    kept_ids.push_back(p.track_id);
  }
  std::vector<int> const expected{1, 4, 3, 2};
  check(kept_ids == expected,
        "prune keeps promoted multi-generation ancestry in order");
}

void test_take_compact(Checker& check) {
  // release_buffer frees heap allocation.
  std::vector<int> buf;
  buf.reserve(512);
  buf.push_back(42);
  release_buffer(buf);
  check(buf.empty() && buf.capacity() == 0, "release_buffer frees capacity");

  // Move-out path: capacity within max(min_oversized, 2 * size) moves buffer.
  std::vector<int> movable(40, 7);
  movable.reserve(64);
  int const* const orig_ptr = movable.data();
  auto const moved = take_compact(movable, /*max_tls_capacity=*/128,
                                  /*min_oversized_capacity=*/32);
  check(moved.size() == 40 && moved.data() == orig_ptr,
        "take_compact moves non-oversized buffer without copy");
  check(movable.empty() && movable.capacity() == 0,
        "moved-from source has zero capacity");

  // Compact path within TLS cap: tight output, source buffer kept warm in TLS.
  std::vector<int> warm(10, 3);
  warm.reserve(100);
  auto const warm_cap = warm.capacity();
  auto const compact_warm = take_compact(warm, /*max_tls_capacity=*/200,
                                         /*min_oversized_capacity=*/32);
  check(compact_warm.size() == 10 && compact_warm.capacity() == 10,
        "take_compact returns exact-size vector when over-provisioned");
  check(warm.empty() && warm.capacity() == warm_cap,
        "take_compact retains warm TLS buffer up to cap");

  // Compact path above TLS cap: tight output, oversized TLS buffer released.
  std::vector<int> outlier(10, 9);
  outlier.reserve(500);
  auto const compact_outlier = take_compact(outlier, /*max_tls_capacity=*/200,
                                            /*min_oversized_capacity=*/32);
  check(compact_outlier.size() == 10 && compact_outlier.capacity() == 10,
        "take_compact returns exact-size vector on outlier");
  check(outlier.empty() && outlier.capacity() == 0,
        "take_compact releases TLS buffer above cap");
}

}  // namespace

int main() {
  Checker check;
  test_track_index(check);
  test_prune_to_hit_ancestry(check);
  test_lineage_promotion_and_prune(check);
  test_take_compact(check);
  if (check.failures > 0) {
    std::println(stderr, "{} check(s) failed", check.failures);
    return 1;
  }
  return 0;
}
