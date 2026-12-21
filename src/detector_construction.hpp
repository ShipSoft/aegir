// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// detector_construction.hpp — Bridges IGeometrySource to
// G4VUserDetectorConstruction
//
// Delegates Construct() to IGeometrySource::construct() and assigns the
// configured SD type to volumes matching IGeometrySource::sensitiveVolumes(),
// whose hits carry that entry's detector id.
// Registers the configured scoring planes as a parallel world
// (ScoringParallelWorld, see scoring_planes.hpp).

#pragma once

#include <spdlog/spdlog.h>

#include <G4FieldManager.hh>
#include <G4LogicalVolumeStore.hh>
#include <G4ProductionCuts.hh>
#include <G4Region.hh>
#include <G4SDManager.hh>
#include <G4String.hh>
#include <G4VUserDetectorConstruction.hh>
#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "SHiP/FieldService/G4MagFieldAdapter.h"
#include "SHiP/FieldService/IFieldSource.h"
#include "geant4_sim_core.hpp"
#include "geometry_node_id.hpp"
#include "geometry_source.hpp"
#include "scoring_planes.hpp"

namespace SHiP::aegir::g4 {

enum class SDMode : std::uint8_t { scoring, merged, crossing };

class ConfigurableDetectorConstruction : public G4VUserDetectorConstruction {
  IGeometrySource const*
      source_;  // non-owning; Job-layer product outlives the G4 run
  SHiP::IFieldSource const* field_source_;  // non-owning; may have no regions
  SDMode sd_mode_;
  SHiP::Energy ke_threshold_;  // used by CrossingSD
  std::vector<std::pair<std::string, SHiP::Length>>
      regions_;  // pattern -> production cut
  // strict_node_ids: placements sharing a geometry_node_id stop the job
  // instead of logging a warning.
  bool strict_node_ids_;
  // Used by MergedScoringSD: one hit per placement, not per track and
  // placement.
  bool merge_across_tracks_;
  // The sensitive volumes and their ids, matched once in Construct() and
  // read by every thread's construct_worker.
  SensitiveVolumeIds sensitive_;
  // Field regions and their matched logical volumes, matched once in
  // Construct() and read by every thread's construct_worker.
  struct MatchedFieldRegion {
    std::shared_ptr<SHiP::IFieldEvaluator> field;
    std::vector<G4LogicalVolume*> volumes;
  };
  std::vector<MatchedFieldRegion> field_regions_;
  // The scoring planes' parallel world, or null without planes. Owned by
  // G4VUserDetectorConstruction once registered (leaked with it, like the
  // rest of the Geant4 setup).
  ScoringParallelWorld* scoring_world_ = nullptr;

  // The detector geometry's logical volumes: the volume store without the
  // scoring planes' parallel world, which the sensitive-volume and field
  // patterns must not match.
  [[nodiscard]] std::vector<G4LogicalVolume*> detector_volumes() const {
    std::vector<G4LogicalVolume*> volumes;
    for (auto* lv : *G4LogicalVolumeStore::GetInstance()) {
      if (scoring_world_ == nullptr || !scoring_world_->contains(lv)) {
        volumes.push_back(lv);
      }
    }
    return volumes;
  }

  // Fails if a sensitive_volumes entry gives its detector id to no volume:
  // its pattern matches no detector volume, or every volume it matches goes
  // to an earlier entry, since the first match wins. The run would otherwise
  // complete with no hits for that detector, which looks the same as the
  // particles having missed it. Unmatched production-cut and field patterns
  // are errors for the same reason.
  void check_sensitive_volumes() const {
    auto const& sensitive_volumes = source_->sensitiveVolumes();
    std::vector<bool> matches_any(sensitive_volumes.size(), false);
    std::vector<bool> labels_any(sensitive_volumes.size(), false);
    for (auto const* lv : detector_volumes()) {
      bool labelled = false;
      for (std::size_t i = 0; i < sensitive_volumes.size(); ++i) {
        std::string_view const pattern{sensitive_volumes[i].pattern};
        if (G4StrUtil::contains(lv->GetName(), pattern)) {
          matches_any[i] = true;
          if (!labelled) {
            labels_any[i] = true;
            labelled = true;
          }
        }
      }
    }
    for (std::size_t i = 0; i < sensitive_volumes.size(); ++i) {
      if (labels_any[i]) {
        continue;
      }
      // One error per entry: one that labels nothing either matches nothing
      // or matches only volumes that an earlier entry labels.
      auto const& pattern = sensitive_volumes[i].pattern;
      sensitive_volume_error(
          i, matches_any[i]
                 ? std::format("pattern '{}' matches only volumes that an "
                               "earlier entry already labels",
                               pattern)
                 : std::format("pattern '{}' matches no logical volumes",
                               pattern));
    }
  }

  // The `sensitive_volumes` entry of `lv`: the first one whose pattern its
  // name contains, or null.
  [[nodiscard]] SensitiveVolume const* sensitive_entry(
      G4LogicalVolume const* lv) const {
    for (auto const& sv : source_->sensitiveVolumes()) {
      if (G4StrUtil::contains(lv->GetName(), std::string_view{sv.pattern})) {
        return &sv;
      }
    }
    return nullptr;
  }

  // Matches the sensitive_volumes patterns against the detector volumes.
  // The detector ids were resolved when the geometry provider read its
  // configuration (read_sensitive_volumes), so nothing here can fail.
  void match_sensitive_volumes() {
    sensitive_.volumes.clear();
    sensitive_.untagged_copy_number = source_->untaggedCopyNumber();
    for (auto* lv : detector_volumes()) {
      if (auto const* sv = sensitive_entry(lv)) {
        sensitive_.volumes.emplace(lv,
                                   SensitiveIds{.detector_id = sv->detector_id,
                                                .id_depth = sv->id_depth});
      }
    }
  }

  // Fails if a sensitive volume's id_depth reaches above the world in some
  // placement. Placements that share a geometry_node_id get a warning, or,
  // with strict_node_ids, fail too, so that a wrong id_depth shows before
  // the run rather than in the output.
  void check_sensitive_ids(G4VPhysicalVolume const* world) const {
    std::string fatal;
    for (auto const& f : check_id_depths(world, sensitive_)) {
      std::string const name = f.volume->GetName();
      // Only for the message: the findings are few, so match again.
      auto const* sv = sensitive_entry(f.volume);
      auto const pattern = sv != nullptr ? sv->pattern : std::string{};
      if (f.kind == IdDepthFinding::Kind::too_deep) {
        fatal += std::format(
            "\n  '{}' (pattern '{}'): id_depth {} reaches above the world",
            name, pattern, f.id_depth);
        continue;
      }
      // check_id_depths() gives every shared finding an id.
      if (!f.id) {
        throw std::logic_error("check_id_depths: shared finding without an id");
      }
      auto const message = std::format(
          "'{}' (pattern '{}'): {} of its {} placements share an id at "
          "id_depth {}, e.g. {} get geometry_node_id {}",
          name, pattern, f.sharing, f.placements, f.id_depth, f.id_placements,
          *f.id);
      if (strict_node_ids_) {
        fatal += "\n  " + message;
      } else {
        spdlog::warn(
            "geant4: sensitive volume {}, so their hits cannot be told "
            "apart; set id_depth to the level whose copy number identifies "
            "them (strict_node_ids makes this an error)",
            message);
      }
    }
    if (!fatal.empty()) {
      throw std::runtime_error(
          "sensitive_volumes: geometry_node_id cannot identify the "
          "placements of" +
          fatal);
    }
  }

  // Matches each configured field region's volume_pattern against the detector
  // volumes once during Construct(). Empty or unmatched patterns fail here
  // (caught as a sticky init error on the master) rather than per worker.
  void match_field_regions() {
    field_regions_.clear();
    auto const volumes = detector_volumes();
    for (auto const& fr : field_source_->regions()) {
      if (fr.volume_pattern.empty()) {
        throw std::invalid_argument("Field region '" + fr.name +
                                    "': volume_pattern must not be empty");
      }
      MatchedFieldRegion matched{.field = fr.field};
      for (auto* lv : volumes) {
        if (G4StrUtil::contains(lv->GetName(),
                                std::string_view{fr.volume_pattern})) {
          matched.volumes.push_back(lv);
        }
      }
      if (matched.volumes.empty()) {
        throw std::runtime_error("Field region '" + fr.name +
                                 "': volume_pattern '" + fr.volume_pattern +
                                 "' matches no logical volumes");
      }
      field_regions_.push_back(std::move(matched));
    }
  }

  // Validate and create the configured production-cut regions on the
  // geometry-creating thread before any worker builds its physics tables.
  void create_regions() const {
    for (auto const& [pattern, cut] : regions_) {
      if (pattern.empty()) {
        throw std::invalid_argument(
            "Production-cut region pattern must not be empty");
      }
      if (!(cut > SHiP::Length::zero())) {
        throw std::invalid_argument("Production-cut region '" + pattern +
                                    "': production cut must be positive");
      }
    }
    struct MatchedRegion {
      std::string const* pattern = nullptr;
      SHiP::Length cut = SHiP::Length::zero();
      std::vector<G4LogicalVolume*> volumes;
    };
    std::vector<MatchedRegion> matched;
    matched.reserve(regions_.size());
    for (auto const& [pattern, cut] : regions_) {
      std::vector<G4LogicalVolume*> volumes;
      for (auto* lv : *G4LogicalVolumeStore::GetInstance()) {
        if (G4StrUtil::contains(lv->GetName(), std::string_view{pattern})) {
          volumes.push_back(lv);
        }
      }
      if (volumes.empty()) {
        throw std::runtime_error("Production-cut region '" + pattern +
                                 "' matches no logical volumes");
      }
      matched.push_back(
          {.pattern = &pattern, .cut = cut, .volumes = std::move(volumes)});
    }
    for (auto const& r : matched) {
      auto* region = new G4Region(*r.pattern);
      auto* cuts = new G4ProductionCuts();
      cuts->SetProductionCut(SHiP::aegir::clhep::g4(r.cut));
      region->SetProductionCuts(cuts);
      for (auto* lv : r.volumes) {
        region->AddRootLogicalVolume(lv);
      }
    }
  }

 public:
  ConfigurableDetectorConstruction(
      IGeometrySource const& source, SHiP::IFieldSource const& field_source,
      SDMode sd_mode = SDMode::scoring,
      SHiP::Energy ke_threshold = SHiP::Energy::zero(),
      std::vector<std::pair<std::string, SHiP::Length>> regions = {},
      std::vector<ScoringPlaneConfig> scoring_planes = {},
      bool strict_node_ids = false, bool merge_across_tracks = false)
      : source_{&source},
        field_source_{&field_source},
        sd_mode_{sd_mode},
        ke_threshold_{ke_threshold},
        regions_{std::move(regions)},
        strict_node_ids_{strict_node_ids},
        merge_across_tracks_{merge_across_tracks} {
    if (!scoring_planes.empty()) {
      scoring_world_ = new ScoringParallelWorld(std::move(scoring_planes));
      RegisterParallelWorld(scoring_world_);
    }
  }

  /// Whether scoring planes are configured, i.e. the run needs
  /// G4ParallelWorldPhysics(kScoringWorldName).
  [[nodiscard]] bool has_scoring_planes() const {
    return scoring_world_ != nullptr;
  }

  // Called once, on SHiP::geometry_thread() (the run manager is initialised
  // there — the process's single Geant4 geometry-creating thread)
  G4VPhysicalVolume* Construct() override {
    auto* world = source_->construct();

    // Create the configured production-cut regions here, not in
    // construct_worker: G4Region is a split class, so regions must be
    // created on the process's single geometry-creating thread — this one —
    // while construct_worker runs on worker threads (#80). Construct()
    // is also the canonical Geant4 place: the regions exist before any
    // worker builds its per-region physics tables.
    create_regions();

    // Here rather than in construct_worker, which runs once per worker
    // thread: the geometry is the same for all of them, so match and check
    // it once. check_sensitive_volumes() comes first, so that an entry
    // labelling no volume fails with its own message, before the id checks.
    check_sensitive_volumes();
    match_sensitive_volumes();
    check_sensitive_ids(world);
    match_field_regions();

    return world;
  }

  // Build this worker's sensitive detectors, which record into `store`, and
  // its field managers. Called once on every thread that tracks, in place of
  // Geant4's ConstructSDandField() and ConstructParallelSD() hooks: those
  // take no arguments, so they could not hand the detectors their store, and
  // are left as the base class's no-ops.
  void construct_worker(WorkerEventStore& store) {
    // Construct() matched and checked the sensitive volumes and field regions
    // before any worker thread runs this; nothing here can fail.
    // Create one SD per unique (detector_id, id_depth) pair so ProcessHits
    // reads scalar fields directly without a per-step hash-map lookup.
    std::map<std::pair<std::int32_t, int>, G4VSensitiveDetector*> sds;
    for (auto const& [lv, ids] : sensitive_.volumes) {
      auto& sd = sds[{ids.detector_id, ids.id_depth}];
      if (sd == nullptr) {
        if (sd_mode_ == SDMode::crossing) {
          sd = new CrossingSD(
              std::format("CrossingSD_{}_{}", ids.detector_id, ids.id_depth),
              store, ids.detector_id, ids.id_depth,
              sensitive_.untagged_copy_number, ke_threshold_);
        } else if (sd_mode_ == SDMode::merged) {
          sd = new MergedScoringSD(std::format("MergedScoringSD_{}_{}",
                                               ids.detector_id, ids.id_depth),
                                   store, ids.detector_id, ids.id_depth,
                                   sensitive_.untagged_copy_number,
                                   merge_across_tracks_);
        } else {
          sd = new ScoringSD(
              std::format("ScoringSD_{}_{}", ids.detector_id, ids.id_depth),
              store, ids.detector_id, ids.id_depth,
              sensitive_.untagged_copy_number);
        }
        G4SDManager::GetSDMpointer()->AddNewDetector(sd);
      }
      lv->SetSensitiveDetector(sd);
    }

    // Install per-magnet G4FieldManagers on every matched logical volume.
    // Outside these volumes Geant4 never invokes the field, so drift regions
    // stay cost-free. match_field_regions() guarantees fr.volumes is non-empty,
    // so fmgr is always attached to at least one logical volume (and Geant4
    // intentionally keeps per-worker field managers for the run's lifetime).
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
    for (auto const& fr : field_regions_) {
      auto* adapter = new SHiP::G4MagFieldAdapter(fr.field);
      auto* fmgr = new G4FieldManager(adapter);
      for (auto* lv : fr.volumes) {
        lv->SetFieldManager(fmgr, /*forceToAllDaughters=*/true);
      }
    }

    if (scoring_world_ != nullptr) {
      scoring_world_->construct_sd(store);
    }
  }
};

}  // namespace SHiP::aegir::g4
