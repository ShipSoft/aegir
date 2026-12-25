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
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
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
  // read by every thread's ConstructSDandField.
  SensitiveVolumeIds sensitive_;
  // Field regions and their matched logical volumes, matched once in
  // Construct() and read by every thread's ConstructSDandField.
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
        if (sensitive_volumes[i].matches(lv->GetName())) {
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
      auto const entry = sensitive_volumes[i].describe();
      sensitive_volume_error(
          i, matches_any[i]
                 ? std::format("{} matches only volumes that an "
                               "earlier entry already labels",
                               entry)
                 : std::format("{} matches no logical volumes", entry));
    }
  }

  // The `sensitive_volumes` entry of `lv`: the first one that matches its
  // name, or null.
  [[nodiscard]] SensitiveVolume const* sensitive_entry(
      G4LogicalVolume const* lv) const {
    for (auto const& sv : source_->sensitiveVolumes()) {
      if (sv.matches(lv->GetName())) {
        return &sv;
      }
    }
    return nullptr;
  }

  // Up to five of `names`, then how many more there are.
  [[nodiscard]] static std::string listed(
      std::vector<std::string> const& names) {
    constexpr std::size_t kShown = 5;
    std::string list;
    for (std::size_t i = 0; i < names.size() && i < kShown; ++i) {
      list += (i == 0 ? "" : ", ") + names[i];
    }
    if (names.size() > kShown) {
      list += std::format(" and {} more", names.size() - kShown);
    }
    return list;
  }

  // Logs, once per job, which logical volumes each sensitive_volumes entry
  // and each field region was attached to, so that a pattern matching the
  // wrong volumes shows in the log rather than only as missing hits.
  void log_attachments() const {
    auto const& entries = source_->sensitiveVolumes();
    std::vector<std::vector<std::string>> labelled(entries.size());
    for (auto const& [lv, _] : sensitive_.volumes) {
      auto const* sv = sensitive_entry(lv);
      labelled.at(static_cast<std::size_t>(sv - entries.data()))
          .emplace_back(lv->GetName());
    }
    for (std::size_t i = 0; i < entries.size(); ++i) {
      std::ranges::sort(labelled[i]);
      spdlog::info(
          "geant4: sensitive_volumes {} (detector {}, id_depth {}) labels {} "
          "logical volume(s): {}",
          entries[i].describe(), entries[i].detector_id, entries[i].id_depth,
          labelled[i].size(), listed(labelled[i]));
    }
    log_field_attachments();
  }

  // Which field region's manager each logical volume ends up with, by index
  // into regions(). ConstructSDandField sets them region by region, on every
  // volume whose name contains the pattern and, forced, on all its
  // daughters, so a later region replaces an earlier one on the volumes they
  // share. This follows the same order.
  [[nodiscard]] std::unordered_map<G4LogicalVolume const*, std::size_t>
  field_owners(std::vector<G4LogicalVolume*> const& volumes) const {
    std::unordered_map<G4LogicalVolume const*, std::size_t> owner;
    auto const& regions = field_source_->regions();
    for (std::size_t r = 0; r < regions.size(); ++r) {
      std::vector<G4LogicalVolume const*> pending;
      for (auto const* lv : volumes) {
        if (G4StrUtil::contains(lv->GetName(),
                                std::string_view{regions[r].volume_pattern})) {
          pending.push_back(lv);
        }
      }
      while (!pending.empty()) {
        auto const* lv = pending.back();
        pending.pop_back();
        owner[lv] = r;
        for (std::size_t d = 0; d < lv->GetNoDaughters(); ++d) {
          pending.push_back(lv->GetDaughter(d)->GetLogicalVolume());
        }
      }
    }
    return owner;
  }

  // Logs the volumes each field region's manager stays on, and warns about
  // volumes a region matches whose field a later region replaces.
  void log_field_attachments() const {
    auto const volumes = detector_volumes();
    auto const owner = field_owners(volumes);
    auto const& regions = field_source_->regions();
    for (std::size_t r = 0; r < regions.size(); ++r) {
      auto const& fr = regions[r];
      std::vector<std::string> attached;
      std::vector<std::string> replaced;
      for (auto const* lv : volumes) {
        if (!G4StrUtil::contains(lv->GetName(),
                                 std::string_view{fr.volume_pattern})) {
          continue;
        }
        auto const by = owner.at(lv);
        if (by == r) {
          attached.emplace_back(lv->GetName());
        } else {
          replaced.push_back(std::format("{} (by '{}')",
                                         std::string_view{lv->GetName()},
                                         regions[by].name));
        }
      }
      std::ranges::sort(attached);
      std::ranges::sort(replaced);
      spdlog::info(
          "geant4: field region '{}' (volume_pattern '{}') is attached to {} "
          "logical volume(s) and their daughters: {}",
          fr.name, fr.volume_pattern, attached.size(), listed(attached));
      if (!replaced.empty()) {
        spdlog::warn(
            "geant4: field region '{}' (volume_pattern '{}') matches {} "
            "logical volume(s) whose field a later region replaces, on the "
            "volume itself or on a mother volume: {}",
            fr.name, fr.volume_pattern, replaced.size(), listed(replaced));
      }
    }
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
  // placement. Placements that share a geometry_node_id, within one volume or
  // across the volumes of one detector, get a warning, or, with
  // strict_node_ids, fail too, so that a wrong id_depth shows before the run
  // rather than in the output.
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
      auto const id = *f.id;
      std::string message;
      std::string hint;
      if (f.kind == IdDepthFinding::Kind::shared_across) {
        // A detector can have hundreds of volumes (one per SBT cell), so name
        // only the first few.
        constexpr std::size_t kNamed = 3;
        std::string volumes = std::format("'{}'", name);
        for (std::size_t i = 0; i < f.others.size() && i < kNamed - 1; ++i) {
          volumes += std::format(", '{}'", std::string{f.others[i]->GetName()});
        }
        if (f.others.size() >= kNamed) {
          volumes +=
              std::format(" and {} more", f.others.size() - (kNamed - 1));
        }
        message = std::format(
            "sensitive volumes {} of detector {} give the same ids to their "
            "placements: {} {} collide, e.g. {} placements get "
            "geometry_node_id {}",
            volumes, f.detector_id, f.sharing, f.sharing == 1 ? "id" : "ids",
            f.id_placements, id);
        hint = "number the placements across the detector's volumes";
      } else {
        message = std::format(
            "sensitive volume '{}' (pattern '{}'): {} of its {} placements "
            "share an id at id_depth {}, e.g. {} get geometry_node_id {}",
            name, pattern, f.sharing, f.placements, f.id_depth, f.id_placements,
            id);
        hint = "set id_depth to the level whose copy number identifies them";
      }
      if (strict_node_ids_) {
        fatal += "\n  " + message;
      } else {
        spdlog::warn(
            "geant4: {}, so their hits cannot be told apart; {} "
            "(strict_node_ids makes this an error)",
            message, hint);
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
    // ConstructSDandField: G4Region is a split class, so regions must be
    // created on the process's single geometry-creating thread — this one —
    // while ConstructSDandField runs on worker threads (#80). Construct()
    // is also the canonical Geant4 place: the regions exist before any
    // worker builds its per-region physics tables.
    create_regions();

    // Here rather than in ConstructSDandField, which runs once per worker
    // thread: the geometry is the same for all of them, so match and check
    // it once. check_sensitive_volumes() comes first, so that an entry
    // labelling no volume fails with its own message, before the id checks.
    check_sensitive_volumes();
    match_sensitive_volumes();
    log_attachments();
    check_sensitive_ids(world);
    match_field_regions();

    return world;
  }

  void ConstructSDandField() override {
    // Construct() matched and checked the sensitive volumes and field regions
    // before any worker thread runs this; nothing here can fail.
    G4VSensitiveDetector* sd = nullptr;
    if (sd_mode_ == SDMode::crossing) {
      sd = new CrossingSD("CrossingSD", &sensitive_, ke_threshold_);
    } else if (sd_mode_ == SDMode::merged) {
      sd = new MergedScoringSD("MergedScoringSD", &sensitive_,
                               merge_across_tracks_);
    } else {
      sd = new ScoringSD("ScoringSD", &sensitive_);
    }
    G4SDManager::GetSDMpointer()->AddNewDetector(sd);

    for (auto const& [lv, _] : sensitive_.volumes) {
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
  }
};

}  // namespace SHiP::aegir::g4
