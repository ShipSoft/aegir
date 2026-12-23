// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// dimuon_boost_test.cpp — weighting the products of boosted dimuon decays
//
// Two parts:
//   - dimuon_boost_weights() on a hand-made Pythia event record: the products
//     of a boosted meson's mu+ mu- decay get 1/factor, those of its other
//     decays 1/other_scale, their own decay products inherit the weight, and
//     everything else keeps 1. extract_particles() hands the weights on to
//     MCParticle::weight.
//   - boost_dimuon_branching_ratios() on a real Pythia: for each boosted
//     meson, the open branching ratios still sum to the same total, and each
//     scaled ratio times the weight of its products gives the original ratio
//     back.

#include <Pythia8/Pythia.h>

#include <SHiP/MCParticle.hpp>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <format>
#include <map>
#include <print>
#include <string>
#include <utility>
#include <vector>

#include "checker.hpp"
#include "pythia_common.hpp"

namespace {

using SHiP::aegir::test::Checker;

bool near(double a, double b) { return std::abs(a - b) <= 1e-12 * std::abs(b); }

// The open branching ratios of `pdg`, by channel index.
std::vector<double> open_ratios(Pythia8::Pythia& pythia, int pdg) {
  std::vector<double> ratios;
  auto const entry = pythia.particleData.particleDataEntryPtr(pdg);
  for (int i = 0; i < entry->sizeChannels(); ++i) {
    auto const& ch = entry->channel(i);
    ratios.push_back(ch.onMode() > 0 ? ch.bRatio() : 0.0);
  }
  return ratios;
}

// dimuon_boost_weights() and extract_particles() on a hand-made record.
void check_record_weights(Checker& ok) {
  // A record with an eta -> mu- mu+, an omega -> pi+ pi- pi0 whose pi0 decays
  // on to two photons, and a pion from the hadronisation.
  Pythia8::Event event;
  event.reset();  // entry 0, the system
  event.append(221, -83, 0, 0, 2, 3, 0, 0, 0., 0., 1., 1.2, 0.548);   // 1
  event.append(13, 91, 1, 0, 0, 0, 0, 0, 0., 0.1, 0.5, 0.52, 0.106);  // 2
  event.append(-13, 91, 1, 0, 0, 0, 0, 0, 0., -0.1, 0.5, 0.52, 0.106);
  event.append(223, -83, 0, 0, 5, 7, 0, 0, 0., 0., 2., 2.2, 0.783);  // 4
  event.append(211, 91, 4, 0, 0, 0, 0, 0, 0.1, 0., 0.7, 0.72, 0.140);
  event.append(-211, 91, 4, 0, 0, 0, 0, 0, -0.1, 0., 0.7, 0.72, 0.140);
  event.append(111, -91, 4, 0, 8, 9, 0, 0, 0., 0.1, 0.6, 0.62, 0.135);  // 7
  event.append(22, 91, 7, 0, 0, 0, 0, 0, 0., 0.05, 0.3, 0.30, 0.);
  event.append(22, 91, 7, 0, 0, 0, 0, 0, 0., 0.05, 0.3, 0.30, 0.);
  event.append(211, 83, 0, 0, 0, 0, 0, 0, 0.2, 0., 3., 3.01, 0.140);  // 10

  SHiP::aegir::DimuonBoost const boost{
      .factor = 10.0, .other_scale = {{221, 0.9}, {223, 0.95}}};
  auto const w = SHiP::aegir::dimuon_boost_weights(event, boost);
  ok(w.size() == static_cast<std::size_t>(event.size()),
     "one weight per entry");
  ok(near(w[2], 0.1) && near(w[3], 0.1), "eta -> mu mu: 1/factor");
  ok(near(w[1], 1.0) && near(w[4], 1.0), "the boosted mesons themselves: 1");
  ok(near(w[5], 1 / 0.95) && near(w[6], 1 / 0.95) && near(w[7], 1 / 0.95),
     "omega -> pi pi pi0: 1/other_scale");
  ok(near(w[8], 1 / 0.95) && near(w[9], 1 / 0.95),
     "the pi0's photons inherit the omega decay's weight");
  ok(near(w[10], 1.0), "a particle from the hadronisation: 1");

  auto const none =
      SHiP::aegir::dimuon_boost_weights(event, SHiP::aegir::DimuonBoost{});
  ok(std::ranges::all_of(none, [](double x) { return x == 1.0; }),
     "no boost: every weight is 1");

  auto const particles = SHiP::aegir::extract_particles<SHiP::MCParticle>(
      event, SHiP::Length::zero(), SHiP::aegir::record_mode::final_state, w);
  std::map<int, std::vector<double>> by_pdg;
  for (auto const& p : particles) {
    by_pdg[p.pdg_code].push_back(p.weight);
  }
  ok(particles.size() == 7, "7 final-state particles");
  ok(by_pdg[13] == std::vector{w[2]} && by_pdg[22] == std::vector{w[8], w[9]} &&
         by_pdg[211] == std::vector{w[5], w[10]},
     "extract_particles: MCParticle::weight is the entry's weight");
}

// boost_dimuon_branching_ratios() on the real branching ratios, read from
// `xml`.
void check_branching_ratios(Checker& ok, char const* xml) {
  Pythia8::Pythia reference{xml, false};
  Pythia8::Pythia boosted{xml, false};
  auto const applied =
      SHiP::aegir::boost_dimuon_branching_ratios(boosted, 20.0);
  ok(applied.factor == 20.0 && applied.other_scale.size() == 5,
     "eta, omega, rho0, eta' and phi are boosted");
  for (auto const& [pdg, other] : applied.other_scale) {
    auto const before = open_ratios(reference, pdg);
    auto const after = open_ratios(boosted, pdg);
    double sum_before = 0;
    double sum_after = 0;
    bool restored = true;
    auto const entry = boosted.particleData.particleDataEntryPtr(pdg);
    for (std::size_t i = 0; i < before.size(); ++i) {
      sum_before += before[i];
      sum_after += after[i];
      bool const to_mumu =
          entry->channel(static_cast<int>(i)).contains(13, -13);
      restored = restored &&
                 near((after[i] * applied.decay_weight(pdg, to_mumu)) + 1.0,
                      before[i] + 1.0);
    }
    ok(near(sum_after, sum_before),
       std::format("{}: open branching ratios keep their sum", pdg));
    ok(restored,
       std::format("{}: weight times boosted ratio is the original", pdg));
  }
}

}  // namespace

int main() {
  Checker ok;
  check_record_weights(ok);

  // PYTHIA8DATA is set in the pixi environment.
  char const* xml =
      std::getenv("PYTHIA8DATA");  // NOLINT(concurrency-mt-unsafe)
  if (xml == nullptr) {
    std::println(stderr, "FAILED: PYTHIA8DATA is not set");
    return 1;
  }
  check_branching_ratios(ok, xml);

  if (ok.failures == 0) {
    std::println("dimuon_boost: all checks passed");
  }
  return ok.failures == 0 ? 0 : 1;
}
