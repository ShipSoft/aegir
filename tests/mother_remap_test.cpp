// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// mother_remap_test.cpp — unit tests for SHiP::aegir::remap_mothers_in_place

#include "mother_remap.hpp"

#include <cstdint>
#include <limits>
#include <print>
#include <vector>

#include "checker.hpp"

namespace {

using SHiP::aegir::remap_mothers_in_place;
using SHiP::aegir::test::Checker;

struct FakeParticle {
  std::int32_t mother_id = 99;
  std::vector<std::int32_t> mothers;
};

void check_invariants(Checker& check,
                      std::vector<FakeParticle> const& particles,
                      char const* label) {
  for (auto const& p : particles) {
    std::int32_t const expected_id = p.mothers.empty() ? -1 : p.mothers.front();
    check(p.mother_id == expected_id, label);
    for (auto const m : p.mothers) {
      check(m >= 0 && std::cmp_less(m, particles.size()), label);
    }
  }
}

void test_empty(Checker& check) {
  std::vector<FakeParticle> empty_particles;
  std::vector<int> const out_index{-1, 0};
  remap_mothers_in_place(empty_particles, out_index);
  check(empty_particles.empty(), "empty particle list stays empty");

  std::vector<FakeParticle> one{FakeParticle{.mother_id = 42, .mothers = {}}};
  remap_mothers_in_place(one, out_index);
  check(one[0].mothers.empty(), "empty mothers stay empty");
  check(one[0].mother_id == -1, "empty mothers yield mother_id == -1");
}

void test_dropped_and_mixed_mothers(Checker& check) {
  // Record entries 0..5 -> emitted indices: 2 -> 0, 4 -> 1, 5 -> 2.
  std::vector<int> const out_index{-1, -1, 0, -1, 1, 2};
  std::vector<FakeParticle> particles{
      FakeParticle{.mothers = {0, 1}},        // all dropped
      FakeParticle{.mothers = {1, 2, 3}},     // only 2 -> 0 survives
      FakeParticle{.mothers = {3, 4, 2, 0}},  // 4 -> 1, 2 -> 0 survive
  };

  remap_mothers_in_place(particles, out_index);
  check_invariants(check, particles, "dropped/mixed invariant");

  check(particles[0].mothers.empty(), "all-dropped mothers become empty");
  check(particles[0].mother_id == -1, "all-dropped mother_id is -1");
  check(particles[1].mothers == std::vector<std::int32_t>{0},
        "single surviving mother remapped");
  check(particles[2].mothers == std::vector<std::int32_t>{1, 0},
        "multiple surviving mothers keep order");
  check(particles[2].mother_id == 1, "mother_id equals first survivor");
}

void test_out_of_range_indices(Checker& check) {
  std::vector<int> const out_index{-1, 0, -1, 1};
  std::vector<FakeParticle> particles{
      FakeParticle{.mothers = {-5, -1, 4, 100,
                               std::numeric_limits<std::int32_t>::max()}},
      FakeParticle{.mothers = {-1, 3, 4, 1, -2}},
  };

  remap_mothers_in_place(particles, out_index);
  check_invariants(check, particles, "out-of-range invariant");

  check(particles[0].mothers.empty(),
        "negative and >= size indices are dropped");
  check(particles[1].mothers == std::vector<std::int32_t>{1, 0},
        "valid indices survive alongside out-of-range indices");
}

void test_full_mode_chain(Checker& check) {
  // Pythia full mode: entry 0 (system) is skipped; entries 1..4 map to 0..3.
  std::vector<int> const out_index{-1, 0, 1, 2, 3};
  std::vector<FakeParticle> particles{
      FakeParticle{.mothers = {}},      // record 1 -> 0 (beam)
      FakeParticle{.mothers = {1}},     // record 2 -> 1 (from beam)
      FakeParticle{.mothers = {1, 2}},  // record 3 -> 2 (two mothers)
      FakeParticle{.mothers = {3}},     // record 4 -> 3 (daughter of 3)
  };

  remap_mothers_in_place(particles, out_index);
  check_invariants(check, particles, "full-mode chain invariant");

  check(particles[0].mothers.empty() && particles[0].mother_id == -1,
        "full mode: beam has no mother");
  check(particles[1].mothers == std::vector<std::int32_t>{0},
        "full mode: entry 1 -> mother 0");
  check(particles[2].mothers == std::vector<std::int32_t>{0, 1},
        "full mode: entry 2 -> mothers {0, 1}");
  check(particles[3].mothers == std::vector<std::int32_t>{2},
        "full mode: entry 3 -> mother 2");
}

}  // namespace

int main() {
  Checker check;
  test_empty(check);
  test_dropped_and_mixed_mothers(check);
  test_out_of_range_indices(check);
  test_full_mode_chain(check);

  if (check.failures != 0) {
    std::println(stderr, "{} check(s) failed", check.failures);
    return 1;
  }
  std::println("mother_remap_test passed");
  return 0;
}
