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
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "mother_remap.hpp"
#include "record_mode.hpp"

namespace SHiP::aegir {

// Pythia8's native units: energies/momenta in GeV, positions in mm,
// production times in mm/c.
using PythiaTime = mp_units::quantity<SHiP::units::mm_per_c, double>;

// Default Pythia8 XML data directory: honour PYTHIA8DATA when set, otherwise
// fall back to Pythia8's standard relative installation path. Called during
// single-threaded provider registration / startup before worker threads start.
inline std::string default_pythia_xml_dir() {
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  if (auto const* env = std::getenv("PYTHIA8DATA")) {
    return std::string{env};
  }
  return std::string{"../share/Pythia8/xmldoc"};
}

// Verify that the Pythia8 XML data directory contains Index.xml before
// constructing Pythia8::Pythia, which otherwise silently enters an
// unconstructed state and fails on the first readString() call.
inline void validate_pythia_xml_dir(std::string_view xml_dir,
                                    std::string_view source_name = "Pythia8") {
  std::error_code ec;
  auto const index = std::filesystem::path{xml_dir} / "Index.xml";
  if (!std::filesystem::exists(index, ec)) {
    throw std::runtime_error(std::string(source_name) +
                             ": Pythia8 XML data directory '" +
                             std::string(xml_dir) +
                             "' is missing Index.xml (check xml_dir / "
                             "PYTHIA8DATA)");
  }
}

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

// Forward a configuration line to Pythia8 and throw if it is rejected (e.g.
// unknown setting or process name). Works for both Pythia8::Pythia and
// Pythia8::PythiaParallel.
template <typename Pythia>
void read_pythia_string(Pythia& pythia, std::string const& setting,
                        std::string_view source_name = "Pythia8") {
  if (!pythia.readString(setting)) {
    throw std::runtime_error(std::string(source_name) +
                             ": Pythia8 rejected setting '" + setting + "'");
  }
}

// Configure a fixed-target beam: beam A on a stationary target B (frameType 2,
// eB = 0). Templated so it works for both Pythia8::Pythia and PythiaParallel.
template <typename Pythia>
void configure_beams(Pythia& pythia, int idA, int idB, SHiP::Energy beam_energy,
                     std::string_view source_name = "Pythia8") {
  read_pythia_string(pythia, "Beams:idA = " + std::to_string(idA), source_name);
  read_pythia_string(pythia, "Beams:idB = " + std::to_string(idB), source_name);
  read_pythia_string(pythia, "Beams:frameType = 2", source_name);
  read_pythia_string(
      pythia,
      "Beams:eA = " +
          std::to_string(beam_energy.numerical_value_in(SHiP::units::GeV)),
      source_name);
  read_pythia_string(pythia, "Beams:eB = 0.", source_name);
}

// Enable the standard FairShip fixed-target physics processes.
template <typename Pythia>
void configure_fairship_processes(Pythia& pythia,
                                  std::string_view source_name = "Pythia8") {
  read_pythia_string(pythia, "SoftQCD:inelastic = on", source_name);
  read_pythia_string(pythia, "PhotonCollision:gmgm2mumu = on", source_name);
  read_pythia_string(pythia, "PromptPhoton:all = on", source_name);
  read_pythia_string(pythia, "WeakBosonExchange:all = on", source_name);
  read_pythia_string(pythia, "WeakSingleBoson:all = on", source_name);
}

// Initialise a Pythia8 (or PythiaParallel) instance and throw on failure.
template <typename Pythia>
void init_pythia(Pythia& pythia, std::string_view source_name = "Pythia8") {
  if (!pythia.init()) {
    throw std::runtime_error(std::string(source_name) +
                             ": Pythia8 initialisation failed");
  }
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

template <typename Pythia>
void boost_dimuon_branching_ratios(Pythia& pythia, double boost) {
  if (boost == 1.0) {
    return;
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
  }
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
template <typename MCParticle>
std::vector<MCParticle> extract_particles(
    Pythia8::Event const& event, SHiP::Length z_offset = SHiP::Length::zero(),
    record_mode mode = record_mode::final_state) {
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
    // Record indices for now; remapped below, once out_index is complete.
    for (int const m : p.motherList()) {
      mc.mothers.push_back(m);
    }
    particles.push_back(std::move(mc));
  }

  remap_mothers_in_place(particles, out_index);
  return particles;
}

}  // namespace SHiP::aegir
