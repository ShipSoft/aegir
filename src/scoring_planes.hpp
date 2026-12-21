// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// scoring_planes.hpp — Scoring planes in a Geant4 parallel world
//
// A scoring plane is a thin box or cylindrical shell that records every track
// entering it — charged or neutral, neutrinos included, whether or not it
// deposits energy — as a SimHit, and can optionally stop the tracks it
// records. This is aegir's counterpart of FairShip's exitHadronAbsorber.
//
// The planes live in their own parallel world (G4VUserParallelWorld), overlaid
// on whatever geometry the provider built (builtin, GDML, GeoModel). Geant4
// tracks particles through both worlds at once, so a plane can be any size,
// anywhere: it may cut through or extend beyond the detector's own volumes
// without disturbing their navigation, and without taking on or changing any
// material (the parallel world is not a layered-mass world). Planes may not
// overlap one another. They work independently of the sd_mode used for the
// geometry's own sensitive volumes.

#pragma once

#include <spdlog/spdlog.h>

#include <G4Box.hh>
#include <G4LogicalVolume.hh>
#include <G4LogicalVolumeStore.hh>
#include <G4Navigator.hh>
#include <G4NistManager.hh>
#include <G4PVPlacement.hh>
#include <G4Point3D.hh>
#include <G4SDManager.hh>
#include <G4Step.hh>
#include <G4StepPoint.hh>
#include <G4String.hh>
#include <G4ThreeVector.hh>
#include <G4Track.hh>
#include <G4Transform3D.hh>
#include <G4TransportationManager.hh>
#include <G4Tubs.hh>
#include <G4VPhysicalVolume.hh>
#include <G4VSensitiveDetector.hh>
#include <G4VSolid.hh>
#include <G4VUserParallelWorld.hh>
#include <SHiP/QuantityView.hpp>
#include <SHiP/SimHit.hpp>
#include <SHiP/Units.hpp>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <limits>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "expected_util.hpp"
#include "geant4_sim_core.hpp"
#include "scoring_plane_id.hpp"
#include "units/clhep_bridge.hpp"

namespace SHiP::aegir::g4 {

/// Name of the parallel world holding the scoring planes, and of the
/// G4ParallelWorldPhysics constructor that makes Geant4 track through it.
inline constexpr char const* kScoringWorldName = "aegir_scoring_planes";

enum class ScoringShape : std::uint8_t { box, tube };

/// One scoring plane, as configured in the geant4 module's `scoring_planes`.
/// Both shapes are aligned with the global axes; a tube's axis is along z.
struct ScoringPlaneConfig {
  std::string name;     ///< Volume name; must not exist in the geometry yet
  std::int32_t id = 0;  ///< Written to SimHit::geometry_node_id; unique
  ScoringShape shape = ScoringShape::box;
  SHiP::Length half_x = SHiP::Length::zero();  ///< box only
  SHiP::Length half_y = SHiP::Length::zero();  ///< box only
  SHiP::Length r_min = SHiP::Length::zero();   ///< tube only
  SHiP::Length r_max = SHiP::Length::zero();   ///< tube only
  SHiP::Length half_z = SHiP::Length::zero();  ///< both shapes
  // Placement — exactly one of:
  //  * `position`: centre in the global frame;
  //  * `after_volume`: downstream of the detector-geometry logical volume
  //    with that exact name. The plane is centred transversely on the
  //    volume's global bounding box and its upstream face sits `gap` behind
  //    the box's downstream end — FairShip's "1 cm after the absorber".
  std::optional<SHiP::Vec3<SHiP::Length>> position;
  std::string after_volume;
  SHiP::Length gap = SHiP::Length::zero();
  /// Record only tracks entering with at least this kinetic energy.
  SHiP::Energy ke_threshold = SHiP::Energy::zero();
  /// Stop and kill every track that steps into the plane, recorded or not
  /// (FairShip's StopTrack()).
  bool kill = false;
  /// Write the tracks recorded here, as they entered the plane and with their
  /// full ancestry, as the `plane_particles` product for a later stage to
  /// replay from the plane. Only forward crossings (pz > 0) count. At most
  /// one plane may set it, and it must also kill, so that nothing a recorded
  /// track produces after crossing is recorded too.
  bool record_particles = false;
};

/// What the sensitive detector needs to know about a placed plane.
struct ScoringPlaneInfo {
  std::int32_t id = 0;
  double ke_threshold = 0;  // Geant4 internal units
  bool kill = false;
  bool record_particles = false;
};

using ScoringPlaneMap = std::unordered_map<G4LogicalVolume*, ScoringPlaneInfo>;

namespace scoring_plane_detail {

/// Nothing, or what is wrong with a plane's configuration.
using check_result = std::expected<void, std::string>;

/// Check a plane's sizes for its shape. The other shape's sizes are ignored;
/// the configuration reader rejects them.
inline check_result check_shape(ScoringPlaneConfig const& p) {
  auto const zero = SHiP::Length::zero();
  if (!(p.half_z > zero)) {
    return std::unexpected{"half_z must be positive"};
  }
  if (p.shape == ScoringShape::box) {
    if (!(p.half_x > zero) || !(p.half_y > zero)) {
      return std::unexpected{"a box needs positive half_x and half_y"};
    }
    return {};
  }
  if (!(p.r_min >= zero) || !(p.r_max > p.r_min)) {
    return std::unexpected{"a tube needs 0 <= r_min < r_max"};
  }
  return {};
}

/// Check a plane's placement settings.
inline check_result check_placement(ScoringPlaneConfig const& p) {
  auto const zero = SHiP::Length::zero();
  if (p.position.has_value() == !p.after_volume.empty()) {
    return std::unexpected{"set exactly one of 'position' and 'after_volume'"};
  }
  if (p.after_volume.empty() && p.gap != zero) {
    return std::unexpected{"'gap' applies to 'after_volume' placement only"};
  }
  if (!(p.gap >= zero)) {
    return std::unexpected{"gap must not be negative"};
  }
  return {};
}

}  // namespace scoring_plane_detail

/// Check a set of plane configurations for consistency on their own (no
/// geometry needed); throws std::invalid_argument naming the offending plane.
inline void validate_scoring_planes(
    std::vector<ScoringPlaneConfig> const& planes) {
  using scoring_plane_detail::check_result;
  std::unordered_set<std::string> names;
  std::unordered_set<std::int32_t> ids;
  std::string recording;  // the plane recording particles, if any
  for (auto const& p : planes) {
    if (p.name.empty()) {
      throw std::invalid_argument("scoring plane without a name");
    }
    // The checks that depend on the planes before this one.
    auto const check_against_others = [&] -> check_result {
      if (!names.insert(p.name).second) {
        return std::unexpected{"name used by more than one plane"};
      }
      if (!ids.insert(p.id).second) {
        return std::unexpected{"id " + std::to_string(p.id) +
                               " used by more than one plane"};
      }
      if (!(p.ke_threshold >= SHiP::Energy::zero())) {
        return std::unexpected{"ke_threshold must not be negative"};
      }
      if (p.record_particles && !p.kill) {
        // Without the kill, a track a recorded track produces after crossing
        // could be recorded too, and a replay would simulate both.
        return std::unexpected{"record_particles needs kill: true"};
      }
      if (p.record_particles && !recording.empty()) {
        return std::unexpected{
            "only one scoring plane may record particles, '" + recording +
            "' already does"};
      }
      return {};
    };
    value_or_throw<std::invalid_argument>(
        check_against_others()
            .and_then([&] { return scoring_plane_detail::check_shape(p); })
            .and_then([&] { return scoring_plane_detail::check_placement(p); }),
        "scoring plane '" + p.name + "'");
    if (p.record_particles) {
      recording = p.name;
    }
  }
}

namespace scoring_plane_detail {

/// A physical volume reached from the world, with the transform taking its
/// local frame to the global one.
struct Placement {
  G4VPhysicalVolume* pv = nullptr;
  G4VPhysicalVolume* parent = nullptr;  // nullptr for the world
  G4Transform3D to_global = G4Transform3D::Identity;
};

/// How often each logical volume of the detector geometry is placed. Built
/// once from the world down by counting over the logical-volume graph, not
/// by visiting every placement path, so the cost does not grow with how often
/// daughters are repeated (calorimeter cells, straws).
class PlacementIndex {
 public:
  explicit PlacementIndex(G4VPhysicalVolume* world) : world_{world} {
    auto* world_lv = world->GetLogicalVolume();
    // Every volume reachable from the world, with the number of daughter
    // slots placing it, so that each is handled after all of its mothers.
    std::unordered_map<G4LogicalVolume*, std::size_t> pending{{world_lv, 0}};
    std::vector<G4LogicalVolume*> todo{world_lv};
    while (!todo.empty()) {
      auto const* lv = todo.back();
      todo.pop_back();
      for (std::size_t i = 0; i < lv->GetNoDaughters(); ++i) {
        auto* child =
            lv->GetDaughter(static_cast<G4int>(i))->GetLogicalVolume();
        if (pending[child]++ == 0) {
          todo.push_back(child);
        }
      }
    }

    nodes_[world_lv] = Node{.count = 1};
    todo.push_back(world_lv);
    while (!todo.empty()) {
      auto* lv = todo.back();
      todo.pop_back();
      by_name_[lv->GetName()].push_back(lv);
      // References into an unordered_map stay valid as it grows.
      auto const& node = nodes_[lv];
      for (std::size_t i = 0; i < lv->GetNoDaughters(); ++i) {
        auto* daughter = lv->GetDaughter(static_cast<G4int>(i));
        auto* child = daughter->GetLogicalVolume();
        auto& c = nodes_[child];
        if (daughter->IsReplicated() || node.in_replica) {
          // Replicated and parameterised volumes have no single transform;
          // their contents count as placed many times.
          c.in_replica = true;
          c.count = 2;
        } else {
          if (c.count == 0) {
            c.placement = daughter;
            c.mother = lv;
          }
          c.count = std::min(2, c.count + node.count);
        }
        if (--pending[child] == 0) {
          todo.push_back(child);
        }
      }
    }
  }

  /// The single placement of the logical volume named `lv_name`. A volume
  /// placed more than once is rejected: a plane added to (or positioned
  /// from) it would be ambiguous or silently duplicated in every copy.
  [[nodiscard]] Placement find_unique(std::string const& lv_name,
                                      std::string const& plane,
                                      char const* role) const {
    int count = 0;
    bool in_replica = false;
    G4LogicalVolume* found = nullptr;
    if (auto const it = by_name_.find(lv_name); it != by_name_.end()) {
      for (auto* lv : it->second) {
        auto const& node = nodes_.at(lv);
        count = std::min(2, count + node.count);
        in_replica = in_replica || node.in_replica;
        found = lv;
      }
    }
    if (count != 1) {
      std::string const why =
          in_replica   ? "it lies inside a replicated or parameterised volume"
          : count == 0 ? "no placed volume has this name"
                       : "it is placed more than once";
      throw std::runtime_error("scoring plane '" + plane + "': " + role + " '" +
                               lv_name +
                               "' must be placed exactly once in the "
                               "geometry, but " +
                               why);
    }
    return placement_of(found);
  }

 private:
  struct Node {
    int count = 0;  // placements, saturated at 2
    bool in_replica = false;
    // The first daughter slot placing the volume and the mother volume
    // holding it; the only ones when count is 1. Null for the world.
    G4VPhysicalVolume* placement = nullptr;
    G4LogicalVolume* mother = nullptr;
  };

  // A volume placed once has a single mother, itself placed once, so
  // following the mothers up gives the one path from the world.
  [[nodiscard]] Placement placement_of(G4LogicalVolume* lv) const {
    std::vector<G4VPhysicalVolume*> path;  // from `lv` up, without the world
    for (auto const* node = &nodes_.at(lv); node->mother != nullptr;
         node = &nodes_.at(node->mother)) {
      path.push_back(node->placement);
    }
    if (path.empty()) {
      return {.pv = world_, .parent = nullptr};
    }
    G4Transform3D to_global = G4Transform3D::Identity;
    for (auto it = path.rbegin(); it != path.rend(); ++it) {
      to_global = to_global * G4Transform3D((*it)->GetObjectRotationValue(),
                                            (*it)->GetObjectTranslation());
    }
    return {.pv = path.front(),
            .parent = path.size() > 1 ? path[1] : world_,
            .to_global = to_global};
  }

  G4VPhysicalVolume* world_;
  std::unordered_map<G4LogicalVolume*, Node> nodes_;
  std::unordered_map<std::string, std::vector<G4LogicalVolume*>> by_name_;
};

/// Global axis-aligned bounding box of a placed volume.
inline std::pair<G4ThreeVector, G4ThreeVector> global_bounds(
    Placement const& p) {
  G4ThreeVector lo;
  G4ThreeVector hi;
  p.pv->GetLogicalVolume()->GetSolid()->BoundingLimits(lo, hi);
  constexpr double inf = std::numeric_limits<double>::infinity();
  G4ThreeVector gmin{inf, inf, inf};
  G4ThreeVector gmax{-inf, -inf, -inf};
  for (int corner = 0; corner < 8; ++corner) {
    G4Point3D const local{(corner & 1) != 0 ? hi.x() : lo.x(),
                          (corner & 2) != 0 ? hi.y() : lo.y(),
                          (corner & 4) != 0 ? hi.z() : lo.z()};
    G4Point3D const global = p.to_global * local;
    for (int axis = 0; axis < 3; ++axis) {
      gmin[axis] = std::min(gmin[axis], global[axis]);
      gmax[axis] = std::max(gmax[axis], global[axis]);
    }
  }
  return {gmin, gmax};
}

/// A plane's centre in the global frame: its `position`, or behind its
/// `after_volume` in the detector geometry indexed by `volumes`.
inline G4ThreeVector plane_centre(ScoringPlaneConfig const& cfg,
                                  PlacementIndex const& volumes) {
  namespace cb = SHiP::aegir::clhep;
  if (cfg.position) {
    auto const& pos = *cfg.position;
    return {cb::g4(pos[0]), cb::g4(pos[1]), cb::g4(pos[2])};
  }
  auto const ref =
      volumes.find_unique(cfg.after_volume, cfg.name, "after_volume");
  if (ref.parent == nullptr) {
    throw std::runtime_error("scoring plane '" + cfg.name +
                             "': after_volume is the world volume");
  }
  auto const [lo, hi] = global_bounds(ref);
  return {0.5 * (lo.x() + hi.x()), 0.5 * (lo.y() + hi.y()),
          hi.z() + cb::g4(cfg.gap) + cb::g4(cfg.half_z)};
}

/// A placed plane's extent in the global frame (Geant4 internal units).
struct Extent {
  ScoringShape shape = ScoringShape::box;
  G4ThreeVector centre;
  double half_x = 0, half_y = 0, r_min = 0, r_max = 0, half_z = 0;
};

inline Extent extent(ScoringPlaneConfig const& cfg, G4ThreeVector centre) {
  namespace cb = SHiP::aegir::clhep;
  return {.shape = cfg.shape,
          .centre = centre,
          .half_x = cb::g4(cfg.half_x),
          .half_y = cb::g4(cfg.half_y),
          .r_min = cb::g4(cfg.r_min),
          .r_max = cb::g4(cfg.r_max),
          .half_z = cb::g4(cfg.half_z)};
}

/// Closest and farthest distance from the point (x, y) to the points of a
/// box's cross-section, an axis-aligned rectangle.
inline std::pair<double, double> distance_range_to_box(double x, double y,
                                                       Extent const& box) {
  double const dx = std::abs(x - box.centre.x());
  double const dy = std::abs(y - box.centre.y());
  return {
      std::hypot(std::max(dx - box.half_x, 0.), std::max(dy - box.half_y, 0.)),
      std::hypot(dx + box.half_x, dy + box.half_y)};
}

/// Closest and farthest distance from the point (x, y) to the points of a
/// tube's cross-section, an annulus.
inline std::pair<double, double> distance_range_to_tube(double x, double y,
                                                        Extent const& tube) {
  double const d = std::hypot(x - tube.centre.x(), y - tube.centre.y());
  double const closest = d < tube.r_min    ? tube.r_min - d
                         : d <= tube.r_max ? 0.
                                           : d - tube.r_max;
  return {closest, d + tube.r_max};
}

/// Whether two axis-aligned planes share any volume; planes that only touch
/// do not overlap. Exact for every pair of shapes: each cross-section is
/// connected, so the distances from a tube's axis to the other cross-section
/// cover the whole interval between their closest and farthest values, and
/// the two overlap exactly when that interval meets the tube's radial range.
inline bool overlap(Extent const& a, Extent const& b) {
  if (std::abs(a.centre.z() - b.centre.z()) >= a.half_z + b.half_z) {
    return false;
  }
  if (a.shape == ScoringShape::box && b.shape == ScoringShape::box) {
    return std::abs(a.centre.x() - b.centre.x()) < a.half_x + b.half_x &&
           std::abs(a.centre.y() - b.centre.y()) < a.half_y + b.half_y;
  }
  auto const& tube = b.shape == ScoringShape::tube ? b : a;
  auto const& other = b.shape == ScoringShape::tube ? a : b;
  auto const [closest, farthest] =
      other.shape == ScoringShape::box
          ? distance_range_to_box(tube.centre.x(), tube.centre.y(), other)
          : distance_range_to_tube(tube.centre.x(), tube.centre.y(), other);
  return closest < tube.r_max && farthest > tube.r_min;
}

/// Throw if `e` (plane `name`) is not inside the world's global bounding box,
/// with `world_to_global` the world's own placement. Exact for the usual
/// box-shaped world at the origin; CheckOverlaps() backs it up for others.
inline void check_inside_world(std::string const& name, Extent const& e,
                               G4VPhysicalVolume* world,
                               G4Transform3D const& world_to_global) {
  auto const [lo, hi] =
      global_bounds({.pv = world, .to_global = world_to_global});
  double const hx = e.shape == ScoringShape::box ? e.half_x : e.r_max;
  double const hy = e.shape == ScoringShape::box ? e.half_y : e.r_max;
  G4ThreeVector const half{hx, hy, e.half_z};
  for (int axis = 0; axis < 3; ++axis) {
    // Written via positive bounds check so NaN coordinates fail too.
    bool const inside = e.centre[axis] - half[axis] >= lo[axis] &&
                        e.centre[axis] + half[axis] <= hi[axis];
    if (!inside) {
      throw std::runtime_error("scoring plane '" + name +
                               "' extends beyond the world volume");
    }
  }
}

inline G4VSolid* make_solid(ScoringPlaneConfig const& cfg) {
  namespace cb = SHiP::aegir::clhep;
  if (cfg.shape == ScoringShape::box) {
    return new G4Box(cfg.name, cb::g4(cfg.half_x), cb::g4(cfg.half_y),
                     cb::g4(cfg.half_z));
  }
  return new G4Tubs(cfg.name, cb::g4(cfg.r_min), cb::g4(cfg.r_max),
                    cb::g4(cfg.half_z), 0.,
                    2 * std::numbers::pi);  // Geant4 angles are in rad
}

}  // namespace scoring_plane_detail

/// Build the configured planes and place them in `scoring_world`, the
/// parallel world; `after_volume` references are resolved in the detector
/// geometry under `mass_world`. `planes` must have passed
/// validate_scoring_planes(), as ScoringParallelWorld's constructor ensures.
/// Must run
/// on the geometry-creating thread before the geometry is closed
/// (G4VUserParallelWorld::Construct()). Throws on an
/// ambiguous or missing reference volume, a name clash, two planes that
/// overlap, or a plane that extends beyond the world — all checked before any
/// plane is built.
inline ScoringPlaneMap place_scoring_planes(
    G4VPhysicalVolume* mass_world, G4VPhysicalVolume* scoring_world,
    std::vector<ScoringPlaneConfig> const& planes) {
  namespace cb = SHiP::aegir::clhep;
  namespace detail = scoring_plane_detail;
  ScoringPlaneMap placed;
  if (planes.empty()) {
    return placed;
  }

  // Resolve every plane's extent and check them all first: CheckOverlaps()
  // only samples surface points, so a small corner overlap between thin
  // planes could get through it, while these axis-aligned shapes allow an
  // exact pairwise test.
  detail::PlacementIndex const volumes(mass_world);
  G4Transform3D const world_to_global(scoring_world->GetObjectRotationValue(),
                                      scoring_world->GetObjectTranslation());
  std::vector<detail::Extent> extents;
  extents.reserve(planes.size());
  for (auto const& cfg : planes) {
    if (G4LogicalVolumeStore::GetInstance()->GetVolume(cfg.name, false) !=
        nullptr) {
      throw std::runtime_error("scoring plane '" + cfg.name +
                               "': the geometry already has a volume with "
                               "this name");
    }
    extents.push_back(detail::extent(cfg, detail::plane_centre(cfg, volumes)));
    detail::check_inside_world(cfg.name, extents.back(), scoring_world,
                               world_to_global);
  }
  for (std::size_t i = 0; i < planes.size(); ++i) {
    for (std::size_t j = 0; j < i; ++j) {
      if (detail::overlap(extents[i], extents[j])) {
        throw std::runtime_error("scoring planes '" + planes[j].name +
                                 "' and '" + planes[i].name + "' overlap");
      }
    }
  }

  auto* vacuum = G4NistManager::Instance()->FindOrBuildMaterial("G4_Galactic");
  for (std::size_t i = 0; i < planes.size(); ++i) {
    auto const& cfg = planes[i];
    G4ThreeVector const centre = extents[i].centre;
    auto* lv = new G4LogicalVolume(detail::make_solid(cfg), vacuum, cfg.name);
    // Axis-aligned in the global frame. The parallel world sits where the
    // detector world does (normally at the origin).
    auto* pv = new G4PVPlacement(
        world_to_global.inverse() * G4Translate3D(centre), lv, cfg.name,
        scoring_world->GetLogicalVolume(), false, 0);
    // Backstop for worlds that are not boxes at the origin; the checks above
    // are exact for everything else. Geant4 reports what it found (the world
    // boundary, another plane) in its own warning just before.
    if (pv->CheckOverlaps(/*res=*/10000)) {
      throw std::runtime_error("scoring plane '" + cfg.name +
                               "' fails Geant4's overlap check, see the "
                               "G4Exception report above");
    }

    placed.emplace(lv,
                   ScoringPlaneInfo{.id = cfg.id,
                                    .ke_threshold = cb::g4(cfg.ke_threshold),
                                    .kill = cfg.kill,
                                    .record_particles = cfg.record_particles});
    auto const mm = [](double v) {
      return cb::length(v).numerical_value_in(SHiP::units::mm);
    };
    spdlog::info(
        "geant4: scoring plane '{}' (id {}) placed, centre ({:.1f}, {:.1f}, "
        "{:.1f}) mm{}{}",
        cfg.name, cfg.id, mm(centre.x()), mm(centre.y()), mm(centre.z()),
        cfg.kill ? ", kills every track stepping into it" : "",
        cfg.record_particles ? ", records particles for replay" : "");
  }
  return placed;
}

/// Records one SimHit per track entering a scoring plane through its surface,
/// regardless of particle type or energy deposit. detector_id is
/// kScoringPlaneDetectorId, geometry_node_id the plane's id; position, momentum
/// and time are taken at the entry point. Called by G4ParallelWorldProcess
/// with the parallel-world step: its pre-step point carries the plane's
/// touchable and, on entry, fGeomBoundary; position, momentum and time are the
/// track's own.
class ScoringPlaneSD : public G4VSensitiveDetector {
 public:
  ScoringPlaneSD(G4String const& name, WorkerEventStore& store,
                 ScoringPlaneInfo plane)
      : G4VSensitiveDetector(name), store_{&store}, plane_{plane} {}

  G4bool ProcessHits(G4Step* step, G4TouchableHistory*) override {
    auto const* pre = step->GetPreStepPoint();
    auto* track = step->GetTrack();

    // A killing plane stops every track that steps into it, as FairShip's
    // exitHadronAbsorber does: whether or not the track is recorded (it may
    // be below ke_threshold), and including secondaries born inside the
    // plane, which never cross its surface. Geant4 applies the kill at the
    // end of this step.
    if (plane_.kill && track->GetTrackStatus() != fKillTrackAndSecondaries) {
      track->SetTrackStatus(fStopAndKill);
    }

    // Record only tracks entering through the surface (FairShip's
    // IsTrackEntering()): not later steps inside the plane, and not tracks
    // created inside it.
    if (pre->GetStepStatus() != fGeomBoundary ||
        pre->GetKineticEnergy() < plane_.ke_threshold) {
      return false;
    }

    auto hit = make_base_hit(step, kScoringPlaneDetectorId, plane_.id);
    hit.energy_deposit = 0;
    // This SD runs inside G4ParallelWorldProcess::PostStepDoIt, before the
    // stepping manager adds the current step to the track length, so this is
    // the length from the track's origin to the entry point. (A mass-world SD
    // such as CrossingSD runs after that and sees the end of the step.)
    SHiP::view::set_path_length(
        hit, SHiP::aegir::clhep::length(track->GetTrackLength()));
    store_->hits.push_back(hit);
    // Forward along global z, the beam direction: backsplash entering from
    // downstream is recorded as a hit but not replayed. The replay starts
    // from where the track entered the plane.
    if (plane_.record_particles && pre->GetMomentum().z() > 0) {
      SHiP::MCParticle at_plane;
      at_plane.pdg_code = hit.pdg_code;
      at_plane.vertex = hit.position;
      at_plane.momentum = hit.momentum;
      SHiP::view::set_energy(at_plane,
                             SHiP::aegir::clhep::energy(pre->GetTotalEnergy()));
      at_plane.time = hit.time;
      store_->recorded_tracks.push_back(
          {.track_id = track->GetTrackID(), .particle = std::move(at_plane)});
    }
    return true;
  }

 private:
  WorkerEventStore* store_;  // this worker's; outlives the detector
  ScoringPlaneInfo plane_;
};

/// The parallel world holding the scoring planes. Registered with the
/// detector construction when planes are configured; Geant4 calls Construct()
/// once on the geometry thread; aegir calls construct_sd() on every thread
/// that tracks.
/// The run also needs G4ParallelWorldPhysics(kScoringWorldName) in its physics
/// list, so that particles are transported through this world.
class ScoringParallelWorld : public G4VUserParallelWorld {
 public:
  // Validated here, before Geant4 builds anything, so that Construct() never
  // places an invalid plane (a zero half_z would be a fatal G4Exception),
  // however the world was configured. The configuration reader validates
  // too, to report errors at configuration time.
  explicit ScoringParallelWorld(std::vector<ScoringPlaneConfig> planes)
      : G4VUserParallelWorld(kScoringWorldName), configs_{std::move(planes)} {
    validate_scoring_planes(configs_);
  }

  void Construct() override {
    auto* mass_world = G4TransportationManager::GetTransportationManager()
                           ->GetNavigatorForTracking()
                           ->GetWorldVolume();
    auto* scoring_world = GetWorld();
    world_lv_ = scoring_world->GetLogicalVolume();
    planes_ = place_scoring_planes(mass_world, scoring_world, configs_);
  }

  // Build this worker's sensitive detectors, which record into `store`.
  // Called by ConfigurableDetectorConstruction::construct_worker on every
  // thread that tracks. Geant4's own hook, ConstructSD(), has no way to hand
  // the detectors their store, so it is left as the base class's no-op.
  void construct_sd(WorkerEventStore& store) {
    for (auto const& [lv, info] : planes_) {
      auto* sd = new ScoringPlaneSD(std::format("ScoringPlaneSD_{}", info.id),
                                    store, info);
      G4SDManager::GetSDMpointer()->AddNewDetector(sd);
      lv->SetSensitiveDetector(sd);
    }
  }

  /// Whether `lv` belongs to this world (a plane or the world volume), so
  /// that detector-geometry patterns (sensitive volumes, field regions) can
  /// skip it. Valid once Construct() has run.
  [[nodiscard]] bool contains(G4LogicalVolume* lv) const {
    return lv == world_lv_ || planes_.contains(lv);
  }

 private:
  std::vector<ScoringPlaneConfig> configs_;
  // Written by Construct() on the geometry thread during master
  // initialisation, read by every thread afterwards.
  ScoringPlaneMap planes_;
  G4LogicalVolume* world_lv_ = nullptr;
};

}  // namespace SHiP::aegir::g4
