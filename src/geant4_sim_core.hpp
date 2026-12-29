// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// geant4_sim_core.hpp — Shared G4 user action classes and thread-local storage

#pragma once

#include <G4HadronicProcessType.hh>
#include <G4LogicalVolume.hh>
#include <G4Step.hh>
#include <G4StepPoint.hh>
#include <G4SteppingManager.hh>
#include <G4Track.hh>
#include <G4TrackingManager.hh>
#include <G4UserStackingAction.hh>
#include <G4UserSteppingAction.hh>
#include <G4UserTrackingAction.hh>
#include <G4VPhysicalVolume.hh>
#include <G4VProcess.hh>
#include <G4VSensitiveDetector.hh>
#include <G4VTouchable.hh>
#include <SHiP/QuantityView.hpp>
#include <SHiP/SimHit.hpp>
#include <SHiP/SimParticle.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "geometry_node_id.hpp"
#include "plane_particles.hpp"
#include "units/clhep_bridge.hpp"

namespace SHiP::aegir::g4 {

// Thread-local storage for current event data (per G4 worker thread)
inline thread_local std::vector<SimHit> tl_hits;
inline thread_local std::vector<SimParticle> tl_particles;
// When the current event starts, in Geant4 units: its primaries' earliest
// time. Times written may be absolute (beam_spot's keep_time adds the spill
// time), but cuts on time measure from here.
inline thread_local double tl_event_start = 0.0;
inline thread_local std::unordered_map<int, std::size_t> tl_track_map;
// Tracks a record_particles scoring plane marked for replay, with their state
// at the crossing, in crossing order.
inline thread_local std::vector<PlaneCrossing> tl_recorded_tracks;
// Tracks below particle_ke_cut, kept only while a plane records particles so
// that a recorded track's ancestry never breaks. Those in that ancestry are
// moved to tl_particles by persist_ancestry(); the rest are dropped.
inline thread_local std::vector<SimParticle> tl_lineage;
inline thread_local std::unordered_map<int, std::size_t> tl_lineage_map;

// The record of a track, from tl_particles or tl_lineage; nullptr if none.
inline SimParticle const* find_track(int track_id) {
  if (auto const it = tl_track_map.find(track_id); it != tl_track_map.end()) {
    return &tl_particles[it->second];
  }
  if (auto const it = tl_lineage_map.find(track_id);
      it != tl_lineage_map.end()) {
    return &tl_lineage[it->second];
  }
  return nullptr;
}

// Write the whole ancestry of the `recorded` tracks, the tracks themselves
// included: append each one found only in tl_lineage (below
// particle_ke_cut) to tl_particles, so that sim_particles holds the full
// history of every recorded track and every parent_id along it resolves. A
// track above the cut can have a parent below it, so the walk continues
// through tracks that are already written.
inline void persist_ancestry(std::vector<PlaneCrossing> const& recorded) {
  std::unordered_set<int> seen;
  for (auto const& crossing : recorded) {
    auto id = crossing.track_id;
    while (id != 0 && seen.insert(id).second) {
      if (auto const it = tl_track_map.find(id); it != tl_track_map.end()) {
        id = tl_particles[it->second].parent_id;
        continue;
      }
      auto const it = tl_lineage_map.find(id);
      if (it == tl_lineage_map.end()) {
        break;
      }
      tl_track_map.emplace(id, tl_particles.size());
      tl_particles.push_back(tl_lineage[it->second]);
      id = tl_particles.back().parent_id;
    }
  }
}

// Track, particle and pre-step-point kinematics of a hit, under `detector_id`
// and `geometry_node_id`. What the node id means is up to the detector named
// by `detector_id`; the caller chooses it, so that no hit carries a copy
// number by accident.
inline SimHit make_base_hit(G4Step const* step, std::int32_t detector_id,
                            std::int32_t geometry_node_id) {
  auto const* pre = step->GetPreStepPoint();
  auto const pos = pre->GetPosition();
  auto const mom = pre->GetMomentum();

  SimHit hit;
  hit.detector_id = detector_id;
  hit.geometry_node_id = geometry_node_id;
  hit.track_id = step->GetTrack()->GetTrackID();
  hit.pdg_code = step->GetTrack()->GetDefinition()->GetPDGEncoding();
  SHiP::view::set_position(hit, SHiP::aegir::clhep::position(pos));
  SHiP::view::set_momentum(hit, SHiP::aegir::clhep::momentum(mom));
  SHiP::view::set_time(hit, SHiP::aegir::clhep::time(pre->GetGlobalTime()));
  return hit;
}

// A detector hit: the ids of the step's logical volume in `sensitive`, with
// the geometry_node_id read at its id_depth (geometry_node_id.hpp). The
// sensitive detector is attached only to volumes in `sensitive`, so the
// fallback for any other volume, detector id -1 and kNoGeometryNodeId, should
// never be used; it carries no copy number by accident either.
inline SimHit make_base_hit(G4Step const* step,
                            SensitiveVolumeIds const& sensitive) {
  auto const* touchable = step->GetPreStepPoint()->GetTouchable();
  auto* lv = touchable->GetVolume()->GetLogicalVolume();
  auto const it = sensitive.volumes.find(lv);
  if (it == sensitive.volumes.end()) {
    return make_base_hit(step, -1, kNoGeometryNodeId);
  }
  return make_base_hit(step, it->second.detector_id,
                       geometry_node_id(*touchable, it->second.id_depth,
                                        sensitive.untagged_copy_number));
}

// The sensitive detectors read the sensitive volumes through a pointer, not a
// copy per worker thread: the detector construction fills them before any
// worker builds its detectors, never changes them afterwards, and outlives
// every detector.
class ScoringSD : public G4VSensitiveDetector {
 public:
  ScoringSD(G4String const& name, SensitiveVolumeIds const* sensitive)
      : G4VSensitiveDetector(name), sensitive_{sensitive} {}

 protected:
  G4bool ProcessHits(G4Step* step, G4TouchableHistory*) override {
    double const edep = step->GetTotalEnergyDeposit();
    if (edep <= 0) {
      return false;
    }

    auto hit = make_base_hit(step, *sensitive_);
    SHiP::view::set_energy_deposit(hit, SHiP::aegir::clhep::energy(edep));
    SHiP::view::set_path_length(
        hit, SHiP::aegir::clhep::length(step->GetStepLength()));
    tl_hits.push_back(hit);
    return true;
  }

 private:
  SensitiveVolumeIds const* sensitive_;
};

// Like ScoringSD, but merges every step a track takes in one placement of a
// sensitive volume into a single SimHit, emitted at the end of the event: a
// track crossing a straw gives one hit with the total deposit, not one hit
// per Geant4 step.
//
// Position, momentum and time are those of the track's first step in the
// placement, its entry point; energy_deposit and path_length are summed over
// all its steps there, including those that deposit nothing. A placement in
// which the track deposits nothing gives no hit, as in ScoringSD. A track
// that leaves a placement and comes back merges into the same hit.
//
// A placement is the full touchable path, the volume and copy number at
// every level, not geometry_node_id: placements may share an id (only a
// warning unless strict_node_ids), and must still not share a hit. The
// volume pointers never reach the output: hits are written in the order of
// their first step, which is as reproducible as the stepping itself.
//
// merge_across_tracks drops the track from the key: every track that
// deposits energy in a placement adds to one hit. The deposit and path length
// are summed over all of them, and position, momentum and time are those of
// the first step any track takes there. The track id and PDG code are those
// of the track with the largest total deposit there, the lower track id on a
// tie; a track that deposits nothing never names the hit. Which track
// deposited what is lost, hence off by default.
//
// Geant4 builds one sensitive detector per worker thread, so the open hits
// are members, not thread_local.
class MergedScoringSD : public G4VSensitiveDetector {
 public:
  MergedScoringSD(G4String const& name, SensitiveVolumeIds const* sensitive,
                  bool merge_across_tracks = false)
      : G4VSensitiveDetector(name),
        sensitive_{sensitive},
        merge_across_tracks_{merge_across_tracks} {}

  void Initialize(G4HCofThisEvent*) override { clear(); }

  void EndOfEvent(G4HCofThisEvent*) override {
    for (auto& open : open_) {
      if (open.edep <= 0) {
        continue;
      }
      SHiP::view::set_energy_deposit(open.hit,
                                     SHiP::aegir::clhep::energy(open.edep));
      SHiP::view::set_path_length(open.hit,
                                  SHiP::aegir::clhep::length(open.path));
      tl_hits.push_back(open.hit);
    }
    clear();
  }

  // Also called by Geant4 when an event is aborted.
  void clear() override {
    index_.clear();
    open_.clear();
  }

 protected:
  // Protected, as in G4VSensitiveDetector: Geant4 calls it through Hit().
  G4bool ProcessHits(G4Step* step, G4TouchableHistory*) override {
    auto const* touchable = step->GetPreStepPoint()->GetTouchable();
    // Reuse key_'s storage, so that a step in an open placement allocates
    // nothing. The world, at depth GetHistoryDepth(), is the same for all.
    // Across tracks, every key has track id 0, which Geant4 never assigns.
    auto const* track = step->GetTrack();
    key_.track_id = merge_across_tracks_ ? 0 : track->GetTrackID();
    key_.path.clear();
    for (G4int depth = 0; depth < touchable->GetHistoryDepth(); ++depth) {
      key_.path.emplace_back(touchable->GetVolume(depth),
                             touchable->GetCopyNumber(depth));
    }

    auto const [it, inserted] = index_.try_emplace(key_, open_.size());
    if (inserted) {
      open_.push_back({.hit = make_base_hit(step, *sensitive_)});
    }
    auto& open = open_[it->second];
    auto const edep = step->GetTotalEnergyDeposit();
    open.edep += edep;
    open.path += step->GetStepLength();

    // Tracks take turns in a placement, so keep each one's running total
    // and hand the hit to a track when its total takes the lead. Totals only
    // grow, so the last leader has the largest total at the end of the event.
    if (merge_across_tracks_ && edep > 0) {
      auto const id = track->GetTrackID();
      auto const total = (open.per_track[id] += edep);
      if (total > open.lead || (total == open.lead && id < open.hit.track_id)) {
        open.lead = total;
        open.hit.track_id = id;
        open.hit.pdg_code = track->GetDefinition()->GetPDGEncoding();
      }
    }
    return true;
  }

 private:
  struct Placement {
    int track_id = 0;
    std::vector<std::pair<G4VPhysicalVolume const*, G4int>> path;

    bool operator==(Placement const&) const = default;
  };

  struct PlacementHash {
    std::size_t operator()(Placement const& p) const noexcept {
      auto h = std::hash<int>{}(p.track_id);
      auto const combine = [&h](std::size_t v) {
        h ^= v + 0x9e3779b97f4a7c15U + (h << 6U) + (h >> 2U);
      };
      for (auto const& [volume, copy] : p.path) {
        combine(std::hash<G4VPhysicalVolume const*>{}(volume));
        combine(std::hash<G4int>{}(copy));
      }
      return h;
    }
  };

  struct OpenHit {
    SimHit hit;       // from the first step in the placement
    double edep = 0;  // Geant4 internal units, summed
    double path = 0;  // Geant4 internal units, summed
    // merge_across_tracks only: each track's deposit here, and the largest.
    std::unordered_map<int, double> per_track;
    double lead = 0;  // Geant4 internal units
  };

  SensitiveVolumeIds const* sensitive_;
  bool merge_across_tracks_;
  Placement key_;
  std::unordered_map<Placement, std::size_t, PlacementHash> index_;
  std::vector<OpenHit> open_;  // in the order of their first step
};

// Records a SimHit when a track first enters the volume, regardless of
// energy deposit. Optionally filters on kinetic energy threshold.
// Matches FairShip's exitHadronAbsorber scoring behaviour.
class CrossingSD : public G4VSensitiveDetector {
 public:
  CrossingSD(G4String const& name, SensitiveVolumeIds const* sensitive,
             SHiP::Energy ke_threshold = SHiP::Energy::zero())
      : G4VSensitiveDetector(name),
        sensitive_{sensitive},
        ke_threshold_{SHiP::aegir::clhep::g4(ke_threshold)} {}

 protected:
  G4bool ProcessHits(G4Step* step, G4TouchableHistory*) override {
    if (!step->IsFirstStepInVolume()) {
      return false;
    }

    if (step->GetPreStepPoint()->GetKineticEnergy() < ke_threshold_) {
      return false;
    }

    auto const* track = step->GetTrack();

    auto hit = make_base_hit(step, *sensitive_);
    hit.energy_deposit = 0;
    // Mass-world SDs run after the stepping manager adds this step to the
    // track length, so subtract the step length to match the pre-step entry
    // point (consistent with ScoringPlaneSD).
    SHiP::view::set_path_length(
        hit, SHiP::aegir::clhep::length(track->GetTrackLength() -
                                        step->GetStepLength()));
    tl_hits.push_back(hit);
    return true;
  }

 private:
  SensitiveVolumeIds const* sensitive_;
  double ke_threshold_;  // Geant4 internal units
};

// Drops secondaries created below the kinetic energy threshold before they
// are tracked, as FairShip's PreTrack() does: they take no step, produce no
// secondaries of their own and are not recorded. Most tracks of a hadronic
// shower start below a threshold of a few hundred MeV, so this is where the
// energy cut saves its time. Primaries are left to EnergyCutAction, which
// stops them after their first step, so that every primary is recorded.
//
// It also drops the products of radioactive decays later than `latest_decay`
// after the start of the event (tl_event_start).
// Geant4's own ways to do that change other physics: removing
// G4RadioactiveDecayPhysics lets atomic de-excitation respect the production
// cuts again, and with G4HadronicParameters' time threshold, isomers that live
// longer than the threshold decay at once instead of not at all.
class SecondaryStackingAction : public G4UserStackingAction {
 public:
  // Without a value, the respective cut is off.
  SecondaryStackingAction(std::optional<SHiP::Energy> ke_threshold,
                          std::optional<SHiP::Time> latest_decay) {
    if (ke_threshold) {
      ke_threshold_ = SHiP::aegir::clhep::g4(*ke_threshold);
    }
    if (latest_decay) {
      latest_decay_ = SHiP::aegir::clhep::g4(*latest_decay);
    }
  }

  G4ClassificationOfNewTrack ClassifyNewTrack(const G4Track* track) override {
    if (track->GetParentID() == 0) {
      return fUrgent;
    }
    if (track->GetKineticEnergy() < ke_threshold_) {
      return fKill;
    }
    if (track->GetGlobalTime() - tl_event_start > latest_decay_) {
      auto const* creator = track->GetCreatorProcess();
      if (creator != nullptr &&
          creator->GetProcessSubType() == fRadioactiveDecay) {
        return fKill;
      }
    }
    return fUrgent;
  }

 private:
  // Geant4 internal units
  double ke_threshold_ = 0.0;
  double latest_decay_ = std::numeric_limits<double>::infinity();
};

// Kills tracks that fall below the kinetic energy threshold while they are
// tracked. It runs after each step, so on its own it would still give every
// track one step; SecondaryStackingAction stops the secondaries that start
// below the threshold before that.
class EnergyCutAction : public G4UserSteppingAction {
 public:
  explicit EnergyCutAction(SHiP::Energy ke_threshold)
      : ke_threshold_{SHiP::aegir::clhep::g4(ke_threshold)} {}

  void UserSteppingAction(const G4Step* step) override {
    auto* track = step->GetTrack();
    if (track->GetKineticEnergy() < ke_threshold_ &&
        track->GetTrackStatus() != fKillTrackAndSecondaries) {
      track->SetTrackStatus(fStopAndKill);
    }
  }

 private:
  double ke_threshold_;  // Geant4 internal units
};

class TrackingAction : public G4UserTrackingAction {
 public:
  // keep_lineage: record the tracks below particle_ke_cut in tl_lineage
  // instead of dropping them, for the ancestry of recorded plane particles.
  // mumu_prod_factor: the factor the gamma -> mu+ mu- and e+ e- -> mu+ mu-
  // cross-sections were scaled by; the muons they produce are weighted by
  // its inverse.
  explicit TrackingAction(SHiP::Energy particle_ke_cut = SHiP::Energy::zero(),
                          bool keep_lineage = false,
                          double mumu_prod_factor = 1.0)
      : particle_ke_cut_{SHiP::aegir::clhep::g4(particle_ke_cut)},
        keep_lineage_{keep_lineage},
        mumu_prod_factor_{mumu_prod_factor} {}

  void PreUserTrackingAction(const G4Track* track) override {
    // Geant4 scales these cross-sections without weighting the products, so
    // weight the muons back here, before anything records the weight. Their
    // own secondaries then inherit it. 1/factor undoes the boost as long as
    // the process stays rare, which it is by a wide margin for muon pairs.
    if (mumu_prod_factor_ != 1.0) {
      if (auto const* creator = track->GetCreatorProcess();
          creator != nullptr &&
          (creator->GetProcessName() == "GammaToMuPair" ||
           creator->GetProcessName() == "AnnihiToMuPair")) {
        double const weight = track->GetWeight() / mumu_prod_factor_;
        fpTrackingManager->GetTrack()->SetWeight(weight);
        // The stepping manager has already copied the old weight into the
        // step points, and copies it back to the track after the first step,
        // so set it there too.
        if (auto const* step =
                fpTrackingManager->GetSteppingManager()->GetStep()) {
          step->GetPreStepPoint()->SetWeight(weight);
          step->GetPostStepPoint()->SetWeight(weight);
        }
      }
    }

    auto* particles = &tl_particles;
    auto* index = &tl_track_map;
    if (particle_ke_cut_ > 0 && track->GetParentID() != 0 &&
        track->GetKineticEnergy() < particle_ke_cut_) {
      if (!keep_lineage_) {
        return;
      }
      particles = &tl_lineage;
      index = &tl_lineage_map;
    }

    SimParticle p;
    p.track_id = track->GetTrackID();
    p.parent_id = track->GetParentID();
    p.pdg_code = track->GetDefinition()->GetPDGEncoding();
    p.weight = track->GetWeight();

    SHiP::view::set_vertex(p,
                           SHiP::aegir::clhep::position(track->GetPosition()));
    SHiP::view::set_momentum(
        p, SHiP::aegir::clhep::momentum(track->GetMomentum()));
    SHiP::view::set_energy(
        p, SHiP::aegir::clhep::energy(track->GetKineticEnergy()));
    SHiP::view::set_time(p, SHiP::aegir::clhep::time(track->GetGlobalTime()));

    const auto* creator = track->GetCreatorProcess();
    p.creator_process = creator ? creator->GetProcessSubType() : 0;

    (*index)[p.track_id] = particles->size();
    particles->push_back(p);
  }

  void PostUserTrackingAction(const G4Track* track) override {
    auto const endpoint = SHiP::aegir::clhep::position(track->GetPosition());
    if (auto const it = tl_track_map.find(track->GetTrackID());
        it != tl_track_map.end()) {
      SHiP::view::set_endpoint(tl_particles[it->second], endpoint);
    } else if (auto const lit = tl_lineage_map.find(track->GetTrackID());
               lit != tl_lineage_map.end()) {
      SHiP::view::set_endpoint(tl_lineage[lit->second], endpoint);
    }
  }

 private:
  double particle_ke_cut_;  // Geant4 internal units
  bool keep_lineage_;
  double mumu_prod_factor_;
};

// Keep only the particles that left a hit and every ancestor of those, as
// FairShip's stack does (SetMinPoints(1), mothers stored). Order is kept.
// The parent ids of what is kept resolve only if every ancestor was
// recorded, i.e. without a particle_ke_cut.
inline void prune_to_hit_ancestry(std::vector<SimParticle>& particles,
                                  std::vector<SimHit> const& hits) {
  std::unordered_map<int, std::size_t> index;
  index.reserve(particles.size());
  for (std::size_t i = 0; i < particles.size(); ++i) {
    index.emplace(particles[i].track_id, i);
  }
  std::vector<bool> keep(particles.size(), false);
  for (auto const& hit : hits) {
    // Walk up until the primaries (parent 0) or a chain already marked.
    for (auto it = index.find(hit.track_id);
         it != index.end() && !keep[it->second];
         it = index.find(particles[it->second].parent_id)) {
      keep[it->second] = true;
    }
  }
  std::size_t kept = 0;
  for (std::size_t i = 0; i < particles.size(); ++i) {
    if (keep[i]) {
      if (kept != i) {
        particles[kept] = std::move(particles[i]);
      }
      ++kept;
    }
  }
  particles.resize(kept);
}

}  // namespace SHiP::aegir::g4
