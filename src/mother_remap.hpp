// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// mother_remap.hpp — in-place mother-index remapping for MCParticle records
//
// Header-only and free of Phlex/data-model dependencies. Used by the
// Pythia8-based generators and standalone benchmark, and ready for reuse by
// other generator sources.

#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace SHiP::aegir {

// Remap each particle's `mothers` indices from a generator's full event record
// into the emitted `particles` vector using `out_index` (record index -> output
// index, or -1 if that record entry was not emitted).
//
// Mothers that were not written out (or are out of range) are dropped in place
// rather than recorded as -1, because the data model reserves -1 for mother_id
// alone and requires every element of `mothers` to be a valid output index.
// `mother_id` is set to the first surviving mother, or -1 if none survived,
// keeping it equal to `mothers.front()`.
template <typename MCParticle>
void remap_mothers_in_place(std::vector<MCParticle>& particles,
                            std::vector<int> const& out_index) {
  for (auto& mc : particles) {
    std::size_t write = 0;
    for (auto const m : mc.mothers) {
      if (m < 0 || std::cmp_greater_equal(m, out_index.size())) {
        continue;
      }
      if (int const out = out_index[static_cast<std::size_t>(m)]; out >= 0) {
        mc.mothers[write++] = static_cast<std::int32_t>(out);
      }
    }
    mc.mothers.resize(write);
    mc.mother_id = mc.mothers.empty() ? -1 : mc.mothers.front();
  }
}

}  // namespace SHiP::aegir
