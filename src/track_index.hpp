// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// track_index.hpp — Dense per-event track-id index, hit-ancestry pruning,
// and compact buffer transfer helpers

#pragma once

#include <SHiP/SimHit.hpp>
#include <SHiP/SimParticle.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

namespace SHiP::aegir::g4 {

/// Cap per-thread pre-reservation so a single outlier shower cannot pin
/// tens of megabytes in TLS or SimResult buffers for the rest of the run.
inline constexpr std::size_t kMaxPreReserve = 65536;
inline constexpr std::size_t kMinOversizedCapacity = 256;
/// Cap for a worker's track index (4 MiB with 32-bit slots): large enough that
/// shower-heavy events with hundreds of thousands of secondary track IDs do not
/// thrash-free on every event, while still bounding extreme outliers.
inline constexpr std::size_t kMaxTrackIndexCapacity = std::size_t{1} << 20U;

/// Release a vector's heap allocation (`clear()` retains capacity).
template <typename T>
void release_buffer(std::vector<T>& vec) noexcept {
  std::vector<T>{}.swap(vec);
}

/// Move `src` out unless its buffer is over-provisioned (e.g. after
/// `prune_to_hit_ancestry` or an outlier shower). In that case copy into a
/// tight vector so `SimResult` does not hold megabytes of slack, and keep
/// `src`'s buffer warm in TLS (up to `max_tls_capacity`) for the next event.
template <typename T>
[[nodiscard]] std::vector<T> take_compact(
    std::vector<T>& src, std::size_t max_tls_capacity = kMaxPreReserve,
    std::size_t min_oversized_capacity = kMinOversizedCapacity) {
  if (src.capacity() > std::max(min_oversized_capacity, src.size() * 2)) {
    std::vector<T> compact(src.begin(), src.end());
    src.clear();
    if (src.capacity() > max_tls_capacity) {
      release_buffer(src);
    }
    return compact;
  }
  std::vector<T> moved;
  moved.swap(src);
  return moved;
}

/// Dense track_id -> storage-slot table for one Geant4 event.
///
/// Geant4 assigns positive track IDs densely (1..N), so a flat vector avoids
/// per-track hash-node allocations and frees across events. Each 32-bit slot
/// encodes:
///   - `kUnrecorded` (-1) : not recorded
///   - `>= 0`             : index into the particles (up to INT32_MAX)
///   - `<= -2`            : index into the lineage, decoded as `-(slot + 2)`
///                          (up to INT32_MAX - 1)
class TrackIndex {
 public:
  static constexpr std::int32_t kUnrecorded = -1;

  [[nodiscard]] static constexpr bool is_particle(std::int32_t slot) noexcept {
    return slot >= 0;
  }

  [[nodiscard]] static constexpr bool is_lineage(std::int32_t slot) noexcept {
    return slot < kUnrecorded;
  }

  [[nodiscard]] static constexpr std::size_t decode_particle(
      std::int32_t slot) noexcept {
    return static_cast<std::size_t>(slot);
  }

  [[nodiscard]] static constexpr std::size_t decode_lineage(
      std::int32_t slot) noexcept {
    return static_cast<std::size_t>(-(static_cast<std::int64_t>(slot) + 2));
  }

  /// Clear all entries while retaining the underlying buffer for reuse.
  void clear() noexcept { slots_.clear(); }

  /// Release the underlying buffer (e.g. after an outlier shower).
  void release() noexcept { release_buffer(slots_); }

  [[nodiscard]] std::size_t capacity() const noexcept {
    return slots_.capacity();
  }

  [[nodiscard]] std::int32_t get(int track_id) const noexcept {
    if (track_id <= 0) {
      return kUnrecorded;
    }
    auto const idx = static_cast<std::size_t>(track_id);
    return idx < slots_.size() ? slots_[idx] : kUnrecorded;
  }

  [[nodiscard]] bool contains(int track_id) const noexcept {
    return get(track_id) != kUnrecorded;
  }

  [[nodiscard]] std::optional<std::size_t> particle_index(
      int track_id) const noexcept {
    auto const slot = get(track_id);
    if (is_particle(slot)) {
      return decode_particle(slot);
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<std::size_t> lineage_index(
      int track_id) const noexcept {
    auto const slot = get(track_id);
    if (is_lineage(slot)) {
      return decode_lineage(slot);
    }
    return std::nullopt;
  }

  void set_particle(int track_id, std::size_t index) {
    if (track_id <= 0) {
      return;
    }
    constexpr auto kMaxIndex =
        static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());
    if (index > kMaxIndex) {
      throw std::overflow_error("TrackIndex: particle slot exceeds int32");
    }
    ensure_slot(track_id) = static_cast<std::int32_t>(index);
  }

  void set_lineage(int track_id, std::size_t index) {
    if (track_id <= 0) {
      return;
    }
    constexpr auto kMaxIndex =
        static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()) - 1;
    if (index > kMaxIndex) {
      throw std::overflow_error("TrackIndex: lineage slot exceeds int32");
    }
    ensure_slot(track_id) =
        static_cast<std::int32_t>(-static_cast<std::int64_t>(index) - 2);
  }

 private:
  std::int32_t& ensure_slot(int track_id) {
    auto const idx = static_cast<std::size_t>(track_id);
    if (idx >= slots_.size()) {
      slots_.resize(idx + 1, kUnrecorded);
    }
    return slots_[idx];
  }

  std::vector<std::int32_t> slots_;
};

/// Keep only the particles that left a hit and every ancestor of those, as
/// FairShip's stack does (SetMinPoints(1), mothers stored). Order is kept.
/// The parent ids of what is kept resolve only if every ancestor was
/// recorded, i.e. without a particle_ke_cut.
/// `index` must map each particle's track_id to its slot in `particles`
/// (non-negative slots; negative slots are ignored).
inline void prune_to_hit_ancestry(std::vector<SimParticle>& particles,
                                  std::vector<SimHit> const& hits,
                                  TrackIndex const& index) {
  if (hits.empty()) {
    particles.clear();
    return;
  }
  std::vector<std::uint8_t> keep(particles.size(), 0);
  for (auto const& hit : hits) {
    // Walk up until the primaries (parent 0) or a chain already marked.
    for (int id = hit.track_id; id != 0;) {
      auto const idx = index.particle_index(id);
      if (!idx || *idx >= particles.size() || keep[*idx] != 0) {
        break;
      }
      keep[*idx] = 1;
      id = particles[*idx].parent_id;
    }
  }
  std::size_t kept = 0;
  for (std::size_t i = 0; i < particles.size(); ++i) {
    if (keep[i] != 0) {
      if (kept != i) {
        particles[kept] = particles[i];
      }
      ++kept;
    }
  }
  particles.resize(kept);
}

}  // namespace SHiP::aegir::g4
