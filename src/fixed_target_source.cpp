// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// fixed_target_source.cpp — Phlex provider plugin for fixed-target collisions
//
// Dual-target Pythia8 source matching FairShip's FixedTargetGenerator:
// - Two Pythia instances (p-p and p-n) selected per-event by Z/A ratio
// - Interaction point sampled from truncated exponential in target material
// - Long-lived particles made stable for G4 decay
// - Multiple physics processes matching FairShip defaults
// - Every random number an event uses is keyed to its event number, so
//   the output does not depend on the order events are processed in

#include <Pythia8/Pythia.h>

#include <SHiP/MCParticle.hpp>
#include <SHiP/random/philox_rng.hpp>
#include <cmath>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "expected_util.hpp"
#include "mc_particle_source.hpp"
#include "pythia_common.hpp"
#include "pythia_philox_engine.hpp"
#include "seed_config.hpp"
#include "units/config_units.hpp"

namespace {

namespace su = SHiP::units;

class FixedTargetSource {
 public:
  FixedTargetSource(std::string const& xml_dir, SHiP::Energy beam_energy,
                    int target_z, int target_a, SHiP::Length target_z_start,
                    SHiP::Length target_z_end, SHiP::Length interaction_length,
                    SHiP::aegir::PythiaTime tau0_threshold,
                    SHiP::aegir::record_mode record, std::uint32_t seed,
                    double dimuon_br_factor)
      : target_z_start_{target_z_start},
        interaction_length_{interaction_length},
        record_{record},
        seed_{seed},
        dimuon_br_factor_{dimuon_br_factor} {
    if (target_a <= 0) {
      throw std::invalid_argument(
          "fixed_target_source: target_a must be > 0, got " +
          std::to_string(target_a));
    }
    if (target_z < 0 || target_z > target_a) {
      throw std::invalid_argument(
          "fixed_target_source: target_z must be in [0, target_a], got " +
          std::to_string(target_z) +
          " with target_a = " + std::to_string(target_a));
    }
    auto const finite = [](SHiP::Length l) {
      return std::isfinite(l.numerical_value_in(su::mm));
    };
    if (!finite(interaction_length) || !finite(target_z_start) ||
        !finite(target_z_end)) {
      throw std::invalid_argument(
          "fixed_target_source: interaction_length, target_z_start and "
          "target_z_end must be finite");
    }
    if (!(interaction_length > SHiP::Length::zero())) {
      throw std::invalid_argument(
          "fixed_target_source: interaction_length must be > 0");
    }
    if (!(target_z_end >= target_z_start)) {
      throw std::invalid_argument(
          "fixed_target_source: target_z_end must be >= target_z_start");
    }

    z_over_a_ = static_cast<double>(target_z) / static_cast<double>(target_a);
    SHiP::Length const target_length = target_z_end - target_z_start;
    one_minus_exp_ = -std::expm1(-(target_length / interaction_length_)
                                      .numerical_value_in(mp_units::one));

    // Both instances draw from Philox engines that generate() re-keys to the
    // event number before every event (see pythia_philox_engine.hpp). Pythia
    // also draws while initialising; distinct init sub-streams keep the two
    // instances apart there.
    auto const attach_engine =
        [seed](Pythia8::Pythia& pythia,
               std::shared_ptr<SHiP::aegir::PhiloxRndmEngine> const& engine,
               std::uint32_t init_substream) {
          engine->reset(seed, SHiP::aegir::kPythiaInitStream, init_substream);
          pythia.setRndmEnginePtr(engine);
        };

    // Proton target (p-p)
    SHiP::aegir::validate_pythia_xml_dir(xml_dir, "FixedTargetSource");
    pythia_pp_ = std::make_unique<Pythia8::Pythia>(xml_dir, false);
    attach_engine(*pythia_pp_, engine_pp_, 0);
    SHiP::aegir::configure_beams(*pythia_pp_, 2212, 2212, beam_energy,
                                 "FixedTargetSource (pp)");
    SHiP::aegir::configure_fairship_processes(*pythia_pp_,
                                              "FixedTargetSource (pp)");
    SHiP::aegir::read_pythia_string(*pythia_pp_, "Print:quiet = on",
                                    "FixedTargetSource (pp)");
    SHiP::aegir::stabilise_long_lived(*pythia_pp_, tau0_threshold);
    SHiP::aegir::boost_dimuon_branching_ratios(*pythia_pp_, dimuon_br_factor_);
    SHiP::aegir::init_pythia(*pythia_pp_, "FixedTargetSource (pp)");

    // Neutron target (p-n)
    pythia_pn_ = std::make_unique<Pythia8::Pythia>(xml_dir, false);
    attach_engine(*pythia_pn_, engine_pn_, 1);
    SHiP::aegir::configure_beams(*pythia_pn_, 2212, 2112, beam_energy,
                                 "FixedTargetSource (pn)");
    SHiP::aegir::configure_fairship_processes(*pythia_pn_,
                                              "FixedTargetSource (pn)");
    SHiP::aegir::read_pythia_string(*pythia_pn_, "Print:quiet = on",
                                    "FixedTargetSource (pn)");
    SHiP::aegir::stabilise_long_lived(*pythia_pn_, tau0_threshold);
    SHiP::aegir::boost_dimuon_branching_ratios(*pythia_pn_, dimuon_br_factor_);
    SHiP::aegir::init_pythia(*pythia_pn_, "FixedTargetSource (pn)");
  }

  std::vector<SHiP::MCParticle> generate(phlex::data_cell_index const& id) {
    auto event_number = static_cast<std::uint32_t>(id.number());
    // 0xF14ED0A7: independent stream from the particle gun (0xBEEFCAFE
    // default).
    SHiP::random::PhiloxRng rng{seed_, 0xF14ED0A7, event_number};

    // Select target: proton with probability Z/A, else neutron
    bool const proton_target = rng.uniform() < z_over_a_;

    // Sample interaction point z from truncated exponential
    double const u = rng.uniform();
    SHiP::Length const z_interaction =
        target_z_start_ - interaction_length_ * std::log1p(-u * one_minus_exp_);

    auto& pythia = proton_target ? *pythia_pp_ : *pythia_pn_;
    // Key Pythia's draws to this event, whatever order events arrive in.
    (proton_target ? engine_pp_ : engine_pn_)
        ->reset(seed_, SHiP::aegir::kPythiaEventStream, event_number);
    SHiP::aegir::next_event(pythia, proton_target ? "FixedTargetSource (pp)"
                                                  : "FixedTargetSource (pn)");

    return SHiP::aegir::extract_particles<SHiP::MCParticle>(
        pythia.event, z_interaction, record_);
  }

 private:
  SHiP::Length target_z_start_;
  SHiP::Length interaction_length_;
  double z_over_a_ = 0.0;
  double one_minus_exp_ = 0.0;
  std::shared_ptr<SHiP::aegir::PhiloxRndmEngine> engine_pp_ =
      std::make_shared<SHiP::aegir::PhiloxRndmEngine>();
  std::shared_ptr<SHiP::aegir::PhiloxRndmEngine> engine_pn_ =
      std::make_shared<SHiP::aegir::PhiloxRndmEngine>();
  std::unique_ptr<Pythia8::Pythia> pythia_pp_;
  std::unique_ptr<Pythia8::Pythia> pythia_pn_;
  SHiP::aegir::record_mode record_;
  std::uint32_t seed_;
  double dimuon_br_factor_;
};

}  // namespace

PHLEX_REGISTER_PROVIDERS(s, config) {
  using namespace phlex;

  auto const xml_dir =
      config.get<std::string>("xml_dir", SHiP::aegir::default_pythia_xml_dir());
  auto const beam_energy =
      SHiP::aegir::get_quantity(config, "beam_energy", 400.0 * su::GeV);
  auto const target_z = config.get<int>("target_z", 74);
  auto const target_a = config.get<int>("target_a", 184);
  auto const target_z_start =
      SHiP::aegir::get_quantity(config, "target_z_start", 0.0 * su::mm);
  auto const target_z_end =
      SHiP::aegir::get_quantity(config, "target_z_end", 1164.0 * su::mm);
  auto const interaction_length =
      SHiP::aegir::get_quantity(config, "interaction_length", 191.9 * su::mm);
  auto const tau0_threshold =
      SHiP::aegir::get_quantity(config, "tau0_threshold", 1.0 * su::mm_per_c);
  auto const record = SHiP::aegir::value_or_throw(
      SHiP::aegir::parse_record_mode(
          config.get<std::string>("record", std::string{"final_state"})),
      "fixed_target");
  auto seed = SHiP::aegir::resolve_seed(config, "fixed_target");
  auto const dimuon_br_factor = config.get<double>("dimuon_br_factor", 1.0);

  if (dimuon_br_factor != 1.0) {
    spdlog::info("fixed_target: dimuon branching ratios boosted by {}",
                 dimuon_br_factor);
  }

  auto const source = std::make_shared<FixedTargetSource>(
      xml_dir, beam_energy, target_z, target_a, target_z_start, target_z_end,
      interaction_length, tau0_threshold, record, seed, dimuon_br_factor);
  SHiP::aegir::provide_mc_particles(
      s, [source](data_cell_index const& id) { return source->generate(id); },
      concurrency::serial);
}
