// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// test_eventcalc_reader.cpp — unit test for the EventCalc .dat parser
//
// The parser links only the header-only unit vocabulary (SHiP::Units): no
// Phlex, ROOT or Geant4. Run with the fixture, and a path to write a CRLF
// copy of it to:
//   ./test_eventcalc_reader tests/data/eventcalc_sample.dat crlf_copy.dat
//
// The fixture deliberately covers the cases that have bitten this parser:
// a summary line and block headers that are not decays, block headers with
// and without sample_points, channels of differing multiplicity, rows padded
// with one and with two `0. 0. 0. 0. 0. -999.` groups, an anti-proton
// daughter whose PDG code sits far below the padding sentinel, and a final
// row that ends mid-group — truncated on purpose, so do not "repair" it.
// The fixture itself has LF line endings; the CRLF copy is written here, so
// that no tool on the way can normalise it.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <format>
#include <fstream>
#include <print>
#include <string>

#include "checker.hpp"
#include "eventcalc_reader.hpp"

namespace {

namespace su = SHiP::units;
using SHiP::aegir::eventcalc::Particle;
using SHiP::aegir::eventcalc::Reader;
using SHiP::aegir::test::Checker;

template <typename A, typename B>
void check_equal(Checker& check, std::string const& what, A const& got,
                 B const& expected) {
  check(got == expected,
        std::format("{} = {}, expected {}", what, got, expected));
}

void check_close(Checker& check, std::string const& what, double got,
                 double expected, double rel_tol) {
  check(std::abs(got - expected) <= rel_tol * std::abs(expected),
        std::format("{} = {}, expected {} (rel_tol {})", what, got, expected,
                    rel_tol));
}

// Indexed access guarded by the daughter count: a regression that shortened
// the list would otherwise be undefined behaviour rather than a reported
// failure.
void check_daughter(Checker& check, std::string const& what, Reader const& r,
                    std::size_t event, std::size_t daughter,
                    std::int32_t expected) {
  auto const& daughters = r.at(event).daughters;
  if (daughter >= daughters.size()) {
    check(false, std::format("{}: event {} has only {} daughters", what, event,
                             daughters.size()));
    return;
  }
  check_equal(check, what, daughters[daughter].pdg, expected);
}

// Copy `from` to `to` with every line ending in "\r\n".
void write_crlf_copy(std::string const& from, std::string const& to) {
  std::ifstream in{from};
  std::ofstream out{to, std::ios::binary};
  std::string line;
  while (std::getline(in, line)) {
    out << line << "\r\n";
  }
}

// The CRLF copy must read exactly like the original.
void check_same_events(Checker& check, Reader const& lf, Reader const& crlf) {
  check_equal(check, "event count of the CRLF copy", crlf.size(), lf.size());
  for (std::size_t i = 0; i < lf.size() && i < crlf.size(); ++i) {
    auto const& a = lf.at(i);
    auto const& b = crlf.at(i);
    check(a.llp.pdg == b.llp.pdg &&
              a.decay_probability == b.decay_probability &&
              a.vertex == b.vertex && a.daughters.size() == b.daughters.size(),
          std::format("event {} of the CRLF copy differs", i));
    for (std::size_t d = 0; d < a.daughters.size() && d < b.daughters.size();
         ++d) {
      check(a.daughters[d].pdg == b.daughters[d].pdg &&
                a.daughters[d].energy == b.daughters[d].energy,
            std::format("daughter {} of event {} of the CRLF copy differs", d,
                        i));
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::println(stderr, "usage: {} <eventcalc_sample.dat> <crlf copy>",
                 argv[0]);
    return 2;
  }
  Checker check;
  Reader const reader{argv[1]};

  // The summary line and the three block headers are not decays.
  check_equal(check, "event count", reader.size(), std::size_t{6});

  // Padding groups must be dropped whole. Testing the sentinel value instead
  // of the group leaves five zeros behind and shifts every later group.
  check_equal(check, "daughters of event 0", reader.at(0).daughters.size(),
              std::size_t{3});
  check_equal(check, "daughters of event 2", reader.at(2).daughters.size(),
              std::size_t{2});
  check_equal(check, "daughters of event 3", reader.at(3).daughters.size(),
              std::size_t{1});
  check_equal(check, "daughters of event 4", reader.at(4).daughters.size(),
              std::size_t{1});
  // A trailing group with fewer than six columns is dropped, but the event is
  // kept and its weight still counts: aborting a run over one malformed line
  // would be worse than losing the incomplete particle.
  check_equal(check, "daughters of event 5 (partial group dropped)",
              reader.at(5).daughters.size(), std::size_t{1});

  check_equal(check, "event 0 LLP PDG", reader.at(0).llp.pdg, 9900015);
  check_equal(check, "event 0 weight", reader.at(0).decay_probability, 0.001);
  // The file writes 45 m, which converts to the canonical mm exactly because
  // 45 and 45000 are both representable. That is why this can be an equality
  // check; don't copy the pattern for arbitrary values, where m -> mm can land
  // an ulp away.
  check_equal(check, "event 0 vertex z [mm]",
              reader.at(0).vertex[2].numerical_value_in(su::mm), 45000.0);
  check_equal(check, "event 0 LLP energy [GeV]",
              reader.at(0).llp.energy.numerical_value_in(su::GeV), 40.0);
  check_equal(check, "event 0 LLP pz [GeV/c]",
              reader.at(0).llp.momentum[2].numerical_value_in(su::GeV_per_c),
              30.0);
  // Anti-baryons sit far below the -999 padding sentinel, so a threshold test
  // would truncate the daughter list here rather than keep this particle.
  check_daughter(check, "event 0 daughter 2 PDG (anti-proton)", reader, 0, 2,
                 -2212);
  check_daughter(check, "event 2 daughter 1 PDG", reader, 2, 1, -13);
  check_equal(check, "event 3 weight", reader.at(3).decay_probability, 0.004);

  // Files moved between machines may end their lines in CRLF.
  write_crlf_copy(argv[1], argv[2]);
  check_same_events(check, reader, Reader{argv[2]});

  // flight_time at a known kinematic point: p = 0.6 GeV/c, E = 1 GeV gives
  // beta = 0.6, and a straight 50 m path then takes 277.97008 ns. The code
  // never hand-types c; the expected value is computed independently.
  Particle llp;
  llp.momentum = {SHiP::Momentum::zero(), SHiP::Momentum::zero(),
                  0.6 * su::GeV_per_c};
  llp.energy = 1.0 * su::GeV;
  auto const t = SHiP::aegir::eventcalc::flight_time(
      {SHiP::Length::zero(), SHiP::Length::zero(), 50.0 * su::m}, llp);
  check_close(check, "flight time at beta = 0.6 [ns]",
              t.numerical_value_in(su::ns), 277.97008, 1e-6);

  // E below |p|c (input rounding) would give beta > 1; it is capped at 1, so
  // the time is s/c: 50 m takes 166.782048 ns, computed independently.
  Particle superluminal;
  superluminal.momentum = {SHiP::Momentum::zero(), SHiP::Momentum::zero(),
                           1.0 * su::GeV_per_c};
  superluminal.energy = 0.5 * su::GeV;
  auto const t_capped = SHiP::aegir::eventcalc::flight_time(
      {SHiP::Length::zero(), SHiP::Length::zero(), 50.0 * su::m}, superluminal);
  check_close(check, "flight time at beta capped to 1 [ns]",
              t_capped.numerical_value_in(su::ns), 166.782048, 1e-6);

  // Unphysical kinematics fall back to t = 0: zero momentum, and separately
  // zero energy with non-zero momentum, so each guard condition is exercised.
  Particle const stopped;
  check_equal(
      check, "flight time guard, p = 0 [ns]",
      SHiP::aegir::eventcalc::flight_time(
          {SHiP::Length::zero(), SHiP::Length::zero(), 1.0 * su::m}, stopped)
          .numerical_value_in(su::ns),
      0.0);
  Particle no_energy;
  no_energy.momentum = {SHiP::Momentum::zero(), SHiP::Momentum::zero(),
                        1.0 * su::GeV_per_c};
  check_equal(
      check, "flight time guard, E = 0 [ns]",
      SHiP::aegir::eventcalc::flight_time(
          {SHiP::Length::zero(), SHiP::Length::zero(), 1.0 * su::m}, no_energy)
          .numerical_value_in(su::ns),
      0.0);

  if (check.failures == 0) {
    std::println("test_eventcalc_reader: all checks passed");
  }
  return check.failures == 0 ? 0 : 1;
}
