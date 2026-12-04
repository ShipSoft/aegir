// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// particle_gun_source.cpp — Phlex provider plugin
//
// Provides MCParticle vectors from a configurable particle gun.
// Each event generates a single particle with fixed or randomised kinematics.

#include <SHiP/MCParticle.hpp>
#include <SHiP/QuantityView.hpp>
#include <SHiP/random/philox_rng.hpp>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <vector>

#include "hepmc_status.hpp"
#include "mc_particle_source.hpp"
#include "seed_config.hpp"
#include "units/config_units.hpp"

namespace {

namespace su = SHiP::units;

class ParticleGun {
 public:
  ParticleGun(int pdg, SHiP::Momentum p_min, SHiP::Momentum p_max,
              SHiP::Angle max_theta, SHiP::Vec3<SHiP::Length> vertex,
              std::uint32_t seed)
      : pdg_{pdg},
        p_min_{p_min},
        p_max_{p_max},
        max_theta_{max_theta},
        vertex_{vertex},
        seed_{seed} {
    if (!(p_min_ >= SHiP::Momentum::zero())) {
      throw std::invalid_argument("particle_gun_source: p_min must be >= 0");
    }
    if (!(p_max_ >= p_min_)) {
      throw std::invalid_argument(
          "particle_gun_source: p_max must be >= p_min");
    }
    if (!(max_theta_ >= SHiP::Angle::zero())) {
      throw std::invalid_argument(
          "particle_gun_source: max_theta must be >= 0");
    }
  }

  std::vector<SHiP::MCParticle> generate(phlex::data_cell_index const& id) {
    auto event_number = static_cast<std::uint32_t>(id.number());
    // 0xBEEFCAFE: the gun's stream, independent of fixed_target (0xF14ED0A7)
    // and geant4 (0x47345EED); the event number selects the counter
    // sub-stream so events stay decorrelated for any base seed.
    SHiP::random::PhiloxRng rng{seed_, 0xBEEFCAFE, event_number};

    // Sampling stays on raw numbers so the Philox stream is bit-identical;
    // the bounds are unwrapped in the canonical units on the same lines.
    double const p = rng.uniform(p_min_.numerical_value_in(su::GeV_per_c),
                                 p_max_.numerical_value_in(su::GeV_per_c));
    double const theta =
        rng.uniform(0.0, max_theta_.numerical_value_in(su::rad));
    double const phi = rng.uniform(0.0, 2.0 * std::numbers::pi);
    double const pt = p * std::sin(theta);

    SHiP::MCParticle mc;
    mc.pdg_code = pdg_;
    SHiP::view::set_vertex(mc, vertex_);
    SHiP::view::set_momentum(
        mc, SHiP::vec_of<SHiP::Momentum>(
                {pt * std::cos(phi), pt * std::sin(phi), p * std::cos(theta)}));
    // Assume massless, E = |p|c (good enough for muons at high p).
    SHiP::view::set_energy(mc, (p * su::GeV_per_c * su::c).in(su::GeV));
    SHiP::view::set_time(mc, SHiP::Time::zero());
    mc.mother_id = -1;
    mc.status = SHiP::aegir::hepmc::final_state;

    return {mc};
  }

 private:
  int pdg_;
  SHiP::Momentum p_min_, p_max_;
  SHiP::Angle max_theta_;
  SHiP::Vec3<SHiP::Length> vertex_;
  std::uint32_t seed_;
};

}  // namespace

PHLEX_REGISTER_PROVIDERS(s, config) {
  using namespace phlex;

  auto const pdg = config.get<int>("pdg", 13);  // muon
  auto const p_min =
      SHiP::aegir::get_quantity(config, "p_min", 10.0 * su::GeV_per_c);
  auto const p_max =
      SHiP::aegir::get_quantity(config, "p_max", 100.0 * su::GeV_per_c);
  auto const max_theta =
      SHiP::aegir::get_quantity(config, "max_theta", 0.1 * su::rad);
  auto const vx = SHiP::aegir::get_quantity(config, "vertex_x", 0.0 * su::mm);
  auto const vy = SHiP::aegir::get_quantity(config, "vertex_y", 0.0 * su::mm);
  // Default: upstream of the target.
  auto const vz =
      SHiP::aegir::get_quantity(config, "vertex_z", -500.0 * su::mm);
  auto seed = SHiP::aegir::resolve_seed(config, "particle_gun");

  auto const gun = std::make_shared<ParticleGun>(
      pdg, p_min, p_max, max_theta, SHiP::Vec3<SHiP::Length>{vx, vy, vz}, seed);
  SHiP::aegir::provide_mc_particles(
      s, [gun](data_cell_index const& id) { return gun->generate(id); },
      concurrency::unlimited);
}
