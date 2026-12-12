// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// eventcalc_reader.hpp — parser for EventCalc-SHiP `*_data.dat` event records
//
// Header-only, so eventcalc_source.cpp stays the single translation unit
// aegir_add_plugin() compiles, and so the parser can be exercised without
// Phlex, ROOT or Geant4 in the picture.
//
// Per docs/units.md a raw double acquires its unit on the line it enters —
// here that is the parse line, so the structs below carry the canonical
// quantity types. EventCalc's "GeV" momentum columns are natural units,
// i.e. GeV/c; the decay vertex is written in metres with the origin at the
// centre of the SHiP target and is stored as SHiP::Length (mm, a ×1000
// rescale). The mass columns are not read: an MCParticle has no mass, and
// Geant4 takes it from the particle definition.

#pragma once

#include <SHiP/Units.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "math_utils.hpp"

namespace SHiP::aegir::eventcalc {

namespace su = SHiP::units;

// One particle of the record: the LLP or one of its decay products.
// (Explicit zero() initialisers: a default-constructed mp-units quantity
// leaves its double representation uninitialised.)
struct Particle {
  SHiP::Vec3<SHiP::Momentum> momentum = {
      SHiP::Momentum::zero(), SHiP::Momentum::zero(), SHiP::Momentum::zero()};
  SHiP::Energy energy = SHiP::Energy::zero();  // total energy
  std::int32_t pdg = 0;
};

// One sampled LLP decay.
struct DecayEvent {
  Particle llp;
  // Decay vertex, from the centre of the SHiP target.
  SHiP::Vec3<SHiP::Length> vertex = {SHiP::Length::zero(), SHiP::Length::zero(),
                                     SHiP::Length::zero()};
  double decay_probability = 0;     // P_decay,LLP — per-event weight
  std::vector<Particle> daughters;  // padding groups stripped
};

// EventCalc records no time, so it is reconstructed from the LLP kinematics:
// the LLP leaves the target (the EventCalc origin) at t = 0 and reaches the
// decay vertex after a path length s at speed beta*c. s/(beta*c) lands in
// mm/c and converts to ns through the exact SI definition of c — the same
// derived route Pythia's tProd() takes. Neglecting the flight of the parent
// meson is a sub-ns approximation.
//
// Rounding in the input can leave E a hair below |p|c for a light, fast LLP,
// which would put beta above 1 and the arrival ahead of light. beta is capped
// at 1 instead: such an LLP is ultra-relativistic, so s/c is the right time.
[[nodiscard]] inline SHiP::Time flight_time(
    SHiP::Vec3<SHiP::Length> const& vertex_from_target, Particle const& llp) {
  auto const p = SHiP::aegir::magnitude(llp.momentum);
  if (p <= SHiP::Momentum::zero() || llp.energy <= SHiP::Energy::zero()) {
    return SHiP::Time::zero();
  }
  auto const beta = std::min((p * su::c / llp.energy).in(mp_units::one),
                             1.0 * mp_units::one);  // v/c
  return (SHiP::aegir::magnitude(vertex_from_target) / (beta * su::c))
      .in(su::ns);
}

namespace detail {

// Leading columns describing the LLP itself.
inline constexpr std::size_t kMotherColumns = 10;
// Columns per decay product.
inline constexpr std::size_t kDaughterColumns = 6;
// EventCalc pads short rows with `0. 0. 0. 0. 0. -999.` so that channels of
// differing multiplicity stack into one flat array. Tested for equality, not
// as a threshold: anti-baryons and nuclei have PDG codes far below -999
// (anti-proton -2212, anti-deuteron -1000010020) and a `< -900` test would
// silently truncate the daughter list at the first one.
inline constexpr double kPaddingSentinel = -999.0;
inline constexpr double kSentinelTolerance = 0.5;

inline bool is_padding(double pdg_column) {
  return std::abs(pdg_column - kPaddingSentinel) < kSentinelTolerance;
}

inline void parse_row(std::string const& line, std::vector<double>* out) {
  out->clear();
  char const* cursor = line.c_str();
  while (true) {
    char* next = nullptr;
    double const value = std::strtod(cursor, &next);
    if (next == cursor) {
      break;
    }
    out->push_back(value);
    cursor = next;
  }
}

}  // namespace detail

// Parses an EventCalc file eagerly and serves events by index.
//
// Every accessor is const and the state is fixed after construction, so one
// instance is safe to share across Phlex worker threads without locking —
// unlike genie_reader_source, whose TTree forces concurrency::serial.
class Reader {
 public:
  explicit Reader(std::string const& file) : file_name_{file} {
    std::ifstream in{file};
    if (!in.is_open()) {
      throw std::runtime_error("eventcalc_source: cannot open '" + file + "'");
    }

    std::string line;
    std::vector<double> values;
    values.reserve(64);

    // The summary line and the `#<process=...>` block headers are not decay
    // rows; neither are blank lines. Keep these rules in step with
    // scripts/count_eventcalc_events.py. A CRLF line ending needs no care:
    // strtod skips the '\r' like any other whitespace.
    while (std::getline(in, line)) {
      if (line.starts_with('#') || line.starts_with("Sampled")) {
        continue;
      }

      detail::parse_row(line, &values);
      if (values.size() < detail::kMotherColumns + detail::kDaughterColumns) {
        continue;
      }

      DecayEvent event;
      event.llp.momentum = {values[0] * su::GeV_per_c,
                            values[1] * su::GeV_per_c,
                            values[2] * su::GeV_per_c};
      event.llp.energy = values[3] * su::GeV;
      event.llp.pdg = to_pdg(values[5]);
      event.decay_probability = values[6];
      event.vertex = {values[7] * su::m, values[8] * su::m, values[9] * su::m};

      // Decay products come in groups of six; trailing groups are padding,
      // marked by a PDG code of -999. Test the whole group, never the
      // individual value — dropping only the sentinel leaves five zeros
      // behind and shifts every later group by one column.
      for (std::size_t i = detail::kMotherColumns;
           i + detail::kDaughterColumns - 1 < values.size();
           i += detail::kDaughterColumns) {
        if (detail::is_padding(values[i + 5])) {
          break;
        }
        Particle daughter;
        daughter.momentum = {values[i] * su::GeV_per_c,
                             values[i + 1] * su::GeV_per_c,
                             values[i + 2] * su::GeV_per_c};
        daughter.energy = values[i + 3] * su::GeV;
        daughter.pdg = to_pdg(values[i + 5]);
        event.daughters.push_back(daughter);
      }

      events_.push_back(std::move(event));
    }

    if (events_.empty()) {
      throw std::runtime_error("eventcalc_source: no decay rows in '" + file +
                               "' — is this an EventCalc <LLP>_..._data.dat "
                               "file?");
    }
  }

  [[nodiscard]] std::string const& file_name() const { return file_name_; }
  [[nodiscard]] std::size_t size() const { return events_.size(); }
  [[nodiscard]] DecayEvent const& at(std::size_t i) const {
    return events_.at(i);
  }

 private:
  static std::int32_t to_pdg(double value) {
    return static_cast<std::int32_t>(std::lround(value));
  }

  std::string file_name_;
  std::vector<DecayEvent> events_;
};

}  // namespace SHiP::aegir::eventcalc
