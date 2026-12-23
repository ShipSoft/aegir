// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// pythia_common.hpp — helpers shared by the Pythia8-based generators
//
// Header-only and free of Phlex/data-model dependencies so the standalone
// benchmark can share the same code. extract_particles() is templated on the
// output particle type (any struct exposing the MCParticle fields), letting
// the plugins emit SHiP::MCParticle while the benchmark keeps its local
// stand-in.

#pragma once

#include <Pythia8/Pythia.h>

#include <SHiP/Units.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "record_mode.hpp"

namespace SHiP::aegir {

// Pythia8's native units: energies/momenta in GeV, positions in mm,
// production times in mm/c.
using PythiaTime = mp_units::quantity<SHiP::units::mm_per_c, double>;

// Map a 32-bit base seed into Pythia's valid Random:seed range
// [1, 900000000]. extra_streams reserves headroom for consecutive
// per-instance seeds (PythiaParallel seeds helper i with Random:seed + i).
inline int pythia_seed(std::uint32_t base, int extra_streams = 0) {
  if (extra_streams < 0 || extra_streams >= 900000000) {
    throw std::invalid_argument("pythia_seed: extra_streams " +
                                std::to_string(extra_streams) +
                                " must be in [0, 900000000)");
  }
  auto const range = static_cast<std::uint32_t>(900000000 - extra_streams);
  return static_cast<int>(base % range) + 1;
}

// Configure a fixed-target beam: beam A on a stationary target B (frameType 2,
// eB = 0). Templated so it works for both Pythia8::Pythia and PythiaParallel.
template <typename Pythia>
void configure_beams(Pythia& pythia, int idA, int idB,
                     SHiP::Energy beam_energy) {
  pythia.readString("Beams:idA = " + std::to_string(idA));
  pythia.readString("Beams:idB = " + std::to_string(idB));
  pythia.readString("Beams:frameType = 2");
  pythia.readString(
      "Beams:eA = " +
      std::to_string(beam_energy.numerical_value_in(SHiP::units::GeV)));
  pythia.readString("Beams:eB = 0.");
}

// Make long-lived particles (tau0 above threshold) stable so a downstream
// simulation (e.g. Geant4) handles their decay. Guards against null
// particleData entries.
template <typename Pythia>
void stabilise_long_lived(Pythia& pythia, PythiaTime tau0_threshold) {
  double const threshold =
      tau0_threshold.numerical_value_in(SHiP::units::mm_per_c);
  for (auto it = pythia.particleData.begin(); it != pythia.particleData.end();
       ++it) {
    auto const& entry = it->second;  // ParticleDataEntryPtr (shared_ptr-like)
    if (entry && entry->tau0() > threshold) {
      entry->setMayDecay(false);
    }
  }
}

template <typename Entry>
std::pair<double, double> open_and_dimuon_br(Entry& entry) {
  double br_open = 0.0;
  double br_mumu = 0.0;
  for (int i = 0; i < entry.sizeChannels(); ++i) {
    const auto& ch = entry.channel(i);
    if (ch.onMode() > 0) {
      br_open += ch.bRatio();
      if (ch.contains(13, -13)) {
        br_mumu += ch.bRatio();
      }
    }
  }
  return {br_open, br_mumu};
}

/// What boost_dimuon_branching_ratios() changed, to weight the particles of
/// an event back: a boosted meson's mu+ mu- channels were scaled by `factor`
/// and its other open channels by `other_scale[pdg]`, so that they still sum
/// to the same total.
struct DimuonBoost {
  double factor = 1.0;
  std::map<int, double> other_scale;

  /// Weight of the products of a decay of `pdg`, 1 for a meson that was not
  /// boosted: the inverse of the scale its channel was given.
  [[nodiscard]] double decay_weight(int pdg, bool to_mumu) const {
    auto const it = other_scale.find(pdg);
    if (it == other_scale.end()) {
      return 1.0;
    }
    return 1.0 / (to_mumu ? factor : it->second);
  }
};

/// Scale the mu+ mu- branching ratios of the light vector and pseudoscalar
/// mesons by `boost`, and their other open channels so that the total stays
/// the same. Returns the scales, from which dimuon_boost_weights() weights
/// the decay products back.
template <typename Pythia>
DimuonBoost boost_dimuon_branching_ratios(Pythia& pythia, double boost) {
  DimuonBoost applied{.factor = boost, .other_scale = {}};
  if (boost == 1.0) {
    return applied;
  }
  if (boost <= 0.0) {
    throw std::runtime_error(
        "boost_dimuon_branching_ratios: "
        "the boost in branching ratios must be higher than 0");
  }

  static constexpr std::array pdgs = {221, 223, 113, 331, 333};
  for (const int pdg : pdgs) {
    const auto entry = pythia.particleData.particleDataEntryPtr(pdg);
    if (!entry) {
      throw std::runtime_error("Unknown PDG: " + std::to_string(pdg));
    }
    const auto [br_open, br_mumu] = open_and_dimuon_br(*entry);
    if (br_mumu == 0.0) {
      continue;
    }
    if (boost * br_mumu >= br_open) {
      throw std::runtime_error(
          "Boosted branching ratio is higher than total "
          "branching ratio for PDG " +
          std::to_string(pdg));
    }

    const double other_scale =
        (br_open - (boost * br_mumu)) / (br_open - br_mumu);
    for (int i = 0; i < entry->sizeChannels(); ++i) {
      auto& ch = entry->channel(i);
      if (ch.onMode() > 0) {
        ch.bRatio(ch.bRatio() * (ch.contains(13, -13) ? boost : other_scale));
      }
    }
    applied.other_scale.emplace(pdg, other_scale);
  }
  return applied;
}

/// Per entry of a Pythia event record, the weight that undoes `boost`: the
/// products of a boosted meson's decay, and everything descending from them,
/// get the inverse of the scale of the channel the meson took (1/factor for a
/// mu+ mu- channel, 1/other_scale for any other), so that every distribution
/// built with the weights is that of the unboosted sample. Everything else
/// keeps weight 1. A channel counts as mu+ mu- when the decay products include
/// both, as for the branching ratios (mu+ mu- gamma does too).
[[nodiscard]] inline std::vector<double> dimuon_boost_weights(
    Pythia8::Event const& event, DimuonBoost const& boost) {
  std::vector<double> weights(static_cast<std::size_t>(event.size()), 1.0);
  if (boost.other_scale.empty()) {
    return weights;
  }
  // Pythia appends the products of a decay after the decaying particle, so
  // the mother's weight is known when its products are reached.
  for (int i = 1; i < event.size(); ++i) {
    auto const& p = event[i];
    int const m = p.mother1();
    if (m <= 0 || m >= i) {
      continue;
    }
    auto const& mother = event[m];
    double w = weights[static_cast<std::size_t>(m)];
    // Status 91: a product of a normal particle decay.
    if (p.statusAbs() == 91) {
      auto const daughters = mother.daughterList();
      auto const has = [&](int id) {
        return std::ranges::any_of(daughters,
                                   [&](int d) { return event[d].id() == id; });
      };
      w *= boost.decay_weight(mother.id(), has(13) && has(-13));
    }
    weights[static_cast<std::size_t>(i)] = w;
  }
  return weights;
}

// Advance the generator to its next event, retrying transient failures.
// Pythia8::next() can occasionally reject a trial event; persistent failure
// is a hard error rather than a silently-empty event, so it cannot leak
// empty entries into the output (same convention as Pythia8MTSource
// exhaustion).
template <typename Pythia>
void next_event(Pythia& pythia, std::string_view source_name,
                int max_attempts = 10) {
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    if (pythia.next()) {
      return;
    }
  }
  throw std::runtime_error(std::string(source_name) +
                           ": Pythia8 event generation failed " +
                           std::to_string(max_attempts) + " times in a row");
}

// Extract particles from a Pythia event record into a vector of MCParticle
// (any type exposing pdg_code/vertex/momentum/energy/time/mother_id/status).
// vertex z is shifted by z_offset.
//
// In final_state mode only undecayed particles are emitted; in full mode the
// whole record is, so beam particles, decayed mothers and intermediate
// entries appear too. The emitted `status` is the HepMC status
// (Pythia8's statusHepMC(); see hepmc_status.hpp for the code set), so a
// consumer can tell the two apart — geant4_module tracks exactly status 1.
// Pythia's entry 0, the "system" pseudo-particle, is never emitted.
//
// `mothers` is the complete mother list, taken from Pythia's motherList().
// That accessor is derived from mother1, mother2 *and* the native status, so
// it already resolves the six mother1/mother2 combinations — a carbon copy, a
// single mother, an inclusive range of string-fragmentation mothers, two
// genuinely distinct mothers — into one uniform list. It is empty for the
// beam particles, whose history Pythia does not record.
//
// Indices are remapped from the Pythia record to the returned vector.
// Mothers that were not themselves written out are dropped rather than
// recorded as -1, because the data model reserves -1 for mother_id alone and
// requires every element of `mothers` to be a valid index. In final_state
// mode most mothers are dropped, since mothers of final-state particles
// generally are not final state themselves; in full mode the map degenerates
// to "record index minus one" and the whole chain survives.
//
// mother_id is then the first surviving mother, or -1 when none survived,
// which keeps it equal to mothers.front() as the data model requires.
//
// `weights`, if given, holds a weight per entry of the record (see
// dimuon_boost_weights()) and becomes MCParticle::weight, where the
// MCParticle type has one.
template <typename MCParticle>
std::vector<MCParticle> extract_particles(
    Pythia8::Event const& event, SHiP::Length z_offset = SHiP::Length::zero(),
    record_mode mode = record_mode::final_state,
    std::span<double const> weights = {}) {
  namespace su = SHiP::units;
  std::vector<MCParticle> particles;
  particles.reserve(event.size());

  // Pythia-record index -> output index for written particles. Entry 0 is
  // never written, so out_index[0] stays -1 and mother1() == 0 ("no mother"
  // in Pythia) maps onto MCParticle's -1 without a special case.
  std::vector<int> out_index(static_cast<std::size_t>(event.size()), -1);

  for (int i = 1; i < event.size(); ++i) {
    auto const& p = event[i];
    if (mode == record_mode::final_state && !p.isFinal()) {
      continue;
    }

    out_index[static_cast<std::size_t>(i)] = static_cast<int>(particles.size());

    MCParticle mc;
    mc.pdg_code = p.id();
    // Each Pythia accessor acquires its unit on the read line; SHiP::raw is
    // the single bitwise unwrap into the storage units. The SHiP::view
    // setters are unavailable here because MCParticle is a template parameter
    // (the benchmark instantiates a local struct without the data model).
    mc.vertex = SHiP::raw(SHiP::Vec3<SHiP::Length>{
        p.xProd() * su::mm, p.yProd() * su::mm, p.zProd() * su::mm + z_offset});
    mc.momentum = SHiP::raw(SHiP::Vec3<SHiP::Momentum>{p.px() * su::GeV_per_c,
                                                       p.py() * su::GeV_per_c,
                                                       p.pz() * su::GeV_per_c});
    mc.energy = SHiP::raw(p.e() * su::GeV);
    // mm/c -> ns via the exact definition of c (no hand-typed constant).
    mc.time = (p.tProd() * su::mm_per_c).numerical_value_in(su::ns);
    mc.status = p.statusHepMC();
    if constexpr (requires { mc.weight; }) {
      if (!weights.empty()) {
        mc.weight = weights[static_cast<std::size_t>(i)];
      }
    }
    // Record indices for now; remapped below, once out_index is complete.
    for (int const m : p.motherList()) {
      mc.mothers.push_back(m);
    }
    particles.push_back(mc);
  }

  for (auto& mc : particles) {
    std::vector<std::int32_t> mapped;
    mapped.reserve(mc.mothers.size());
    for (int const m : mc.mothers) {
      if (m < 0 || std::cmp_greater_equal(m, out_index.size())) {
        continue;
      }
      if (int const out = out_index[static_cast<std::size_t>(m)]; out >= 0) {
        mapped.push_back(out);
      }
    }
    mc.mothers = std::move(mapped);
    mc.mother_id = mc.mothers.empty() ? -1 : mc.mothers.front();
  }
  return particles;
}

}  // namespace SHiP::aegir
