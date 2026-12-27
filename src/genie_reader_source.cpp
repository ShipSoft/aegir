// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// genie_reader_source.cpp — Phlex provider plugin reading GENIE rootracker
// files
//
// Provides MCParticle vectors from a GENIE "rootracker" ntuple (produced with
// `gntpc -f rootracker`), a plain-ROOT format that keeps the full particle
// stack with status codes and mother links. Reading it needs no GENIE
// libraries, so event generation stays decoupled from the aegir build; see
// docs/genie.md for how to produce the input files.

#include <TBranch.h>
#include <TLeaf.h>
#include <TTree.h>
#include <spdlog/spdlog.h>

#include <ROOT/RFile.hxx>
#include <ROOT/RVersion.hxx>
#include <SHiP/EventHeader.hpp>
#include <SHiP/MCParticle.hpp>
#include <SHiP/QuantityView.hpp>
#include <SHiP/Units.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "expected_util.hpp"
#include "hepmc_status.hpp"
#include "mc_particle_source.hpp"
#include "mother_remap.hpp"
#include "record_mode.hpp"

namespace {

namespace su = SHiP::units;

#if ROOT_VERSION_CODE >= ROOT_VERSION(6, 42, 0)
using ROOT::RFile;
#else
using ROOT::Experimental::RFile;
#endif

// GENIE GHepStatus codes (Framework/GHEP/GHepStatus.h). Only the ones needing
// a distinct HepMC translation are named; the rest are nuclear/intermediate
// bookkeeping handled by the default branch below.
constexpr int kUndefined = -1;
constexpr int kInitialState = 0;
constexpr int kStableFinalState = 1;  ///< "to be tracked by detector-level MC"
constexpr int kDecayedState = 3;

// Translate a GENIE status to the HepMC convention that SHiP::MCParticle
// carries (see hepmc_status.hpp). GENIE's intermediate and nuclear codes
// (2, 10-16) have no HepMC counterpart, so they map into the 11-200
// generator-dependent band, offset to stay clear of it while remaining
// reversible.
constexpr int kGenieIntermediateOffset = 100;

[[nodiscard]] constexpr int genie_status_to_hepmc(int status) noexcept {
  switch (status) {
    case kStableFinalState:
      return SHiP::aegir::hepmc::final_state;
    case kInitialState:
      // The incoming neutrino and the target nucleus.
      return SHiP::aegir::hepmc::beam;
    case kDecayedState:
      return SHiP::aegir::hepmc::decayed;
    case kUndefined:
      return SHiP::aegir::hepmc::empty;
    default:
      return kGenieIntermediateOffset + status;
  }
}

static_assert(genie_status_to_hepmc(kStableFinalState) ==
              SHiP::aegir::hepmc::final_state);
static_assert(genie_status_to_hepmc(2) <= SHiP::aegir::hepmc::intermediate_max);
static_assert(genie_status_to_hepmc(16) <=
              SHiP::aegir::hepmc::intermediate_max);

// Stock gntpc caps the StdHep arrays at 250 particles (kNPmax); buffers are
// sized up front to max(kDefaultMaxParticles, StdHepN leaf GetMaximum()) and
// any entry exceeding the stored count-leaf maximum is rejected.
constexpr int kDefaultMaxParticles = 250;

class GenieReaderSource {
 public:
  GenieReaderSource(std::string const& file, std::string const& tree_name,
                    long long first_entry, SHiP::aegir::record_mode record)
      : file_name_{file}, first_entry_{first_entry}, record_{record} {
    try {
      file_ = RFile::Open(file);
    } catch (ROOT::RException const& e) {
      throw std::runtime_error("genie_reader_source: cannot open '" + file +
                               "': " + e.what());
    }
    tree_ = file_->Get<TTree>(tree_name);
    if (!tree_) {
      throw std::runtime_error("genie_reader_source: no TTree '" + tree_name +
                               "' in '" + file + "'");
    }
    n_entries_ = tree_->GetEntries();

    // Individual TBranch::GetEntry() reads are used instead of TTreeReaderArray
    // because ROOT 6.42's TTreeReaderArray<double>::GetSize() reports only the
    // outer dimension StdHepN rather than 4 * StdHepN for the 2D variable-
    // length branch StdHepP4[StdHepN][4]. Reading StdHepN first lets us reject
    // any entry exceeding the count leaf's stored maximum (which ROOT's
    // ReadBasket would otherwise silently clamp), and lets generate_header()
    // read only EvtWght/EvtNum without touching the large StdHep arrays.
    tree_->SetBranchStatus("*", false);
    // TBranch::GetEntry does not set up the TTreeCache that TTree::GetEntry
    // would, so each basket would be read on its own. Cache exactly the
    // branches bound below (bind_branch adds them), with no learning phase.
    tree_->SetCacheSize();
    b_n_particles_ = enable_fixed_branch("StdHepN", &n_particles_, 1);
    b_vtx_ = enable_fixed_branch("EvtVtx", vtx_.data(), 4);

    TLeaf const* const n_leaf = b_n_particles_->GetLeaf("StdHepN");
    count_max_ = n_leaf->GetMaximum();
    auto const capacity =
        static_cast<std::size_t>(std::max(kDefaultMaxParticles, count_max_));
    allocate_buffers(capacity, tree_->GetBranch("StdHepLm") != nullptr);

    b_pdg_ = enable_particle_array("StdHepPdg", pdg_.data(), n_leaf, 1);
    b_status_ =
        enable_particle_array("StdHepStatus", status_.data(), n_leaf, 1);
    b_first_mother_ =
        enable_particle_array("StdHepFm", first_mother_.data(), n_leaf, 1);
    // The second mother, where GENIE recorded one. Bound only if present:
    // rootracker files written by older gntpc versions lack it.
    if (tree_->GetBranch("StdHepLm") != nullptr) {
      b_last_mother_ =
          enable_particle_array("StdHepLm", last_mother_.data(), n_leaf, 1);
    }
    b_p4_ = enable_particle_array("StdHepP4", p4_.data(), n_leaf, 4);

    // Event-level provenance for the EventHeader. Optional: files produced
    // without these branches keep the unweighted defaults (weight 1.0, id -1)
    // and are warned about.
    b_weight_ = enable_optional_scalar("EvtWght", &weight_);
    b_evt_num_ = enable_optional_scalar("EvtNum", &evt_num_);
    tree_->StopCacheLearningPhase();
  }

  std::vector<SHiP::MCParticle> generate(phlex::data_cell_index const& id) {
    auto const entry = first_entry_ + static_cast<long long>(id.number());
    require_in_range(entry);

    std::vector<SHiP::MCParticle> particles;
    std::vector<int> out_index;
    {
      // The mc_particles and event_header providers become separate phlex nodes
      // that may run concurrently; the TTree and its branch buffers are not
      // thread-safe, so io_mutex_ serialises every read. Copy the particle
      // record out of the buffers before releasing the lock.
      std::scoped_lock const lock{io_mutex_};
      int const n = read_particle_entry(entry);
      if (n == 0) {
        return particles;
      }

      // The interaction vertex is per event (EvtVtx, SI units); the
      // per-particle StdHepX4 positions are nuclear-scale offsets and
      // irrelevant for tracking. GENIE's SI values acquire their unit here
      // (exact powers of ten to the canonical units).
      SHiP::Vec3<SHiP::Length> const vertex{vtx_[0] * su::m, vtx_[1] * su::m,
                                            vtx_[2] * su::m};
      SHiP::Time const time = (vtx_[3] * su::s).in(su::ns);

      particles.reserve(static_cast<std::size_t>(n));
      // StdHep-record index -> output index for written particles. In full
      // mode every entry is written, so this becomes the identity.
      out_index.assign(static_cast<std::size_t>(n), -1);

      for (int i = 0; i < n; ++i) {
        auto const idx = static_cast<std::size_t>(i);
        if (record_ == SHiP::aegir::record_mode::final_state &&
            status_[idx] != kStableFinalState) {
          continue;
        }
        out_index[idx] = static_cast<int>(particles.size());
        particles.push_back(build_particle(idx, vertex, time));
      }
    }

    // Operates on local vectors only, so it needs no lock.
    SHiP::aegir::remap_mothers_in_place(particles, out_index);
    return particles;
  }

  SHiP::EventHeader generate_header(phlex::data_cell_index const& id) {
    auto const entry = first_entry_ + static_cast<long long>(id.number());
    require_in_range(entry);
    if (b_weight_ == nullptr && b_evt_num_ == nullptr) {
      return SHiP::EventHeader{};
    }
    std::scoped_lock const lock{io_mutex_};
    if (b_weight_ != nullptr) {
      read_branch(b_weight_, entry);
    }
    if (b_evt_num_ != nullptr) {
      read_branch(b_evt_num_, entry);
    }
    // weight_/evt_num_ keep their defaults (1.0 / -1) for any absent branch.
    return SHiP::EventHeader{
        .weight = weight_,
        .original_event_id = static_cast<std::int64_t>(evt_num_)};
  }

 private:
  void allocate_buffers(std::size_t capacity, bool has_last_mother) {
    pdg_.resize(capacity);
    status_.resize(capacity);
    first_mother_.resize(capacity);
    if (has_last_mother) {
      last_mother_.resize(capacity);
    }
    p4_.resize(4 * capacity);
  }

  // Read only the particle branches for `entry`. Caller must hold io_mutex_.
  int read_particle_entry(long long entry) {
    read_branch(b_n_particles_, entry);
    int const n = n_particles_;
    if (n < 0 || n > count_max_ || std::cmp_greater(n, pdg_.size())) {
      throw std::runtime_error(
          "genie_reader_source: corrupt entry " + std::to_string(entry) +
          ": StdHepN = " + std::to_string(n) + " (valid range [0, " +
          std::to_string(count_max_) + "])");
    }
    read_branch(b_vtx_, entry);
    if (n == 0) {
      return 0;
    }
    read_branch(b_pdg_, entry);
    read_branch(b_status_, entry);
    read_branch(b_first_mother_, entry);
    if (b_last_mother_ != nullptr) {
      read_branch(b_last_mother_, entry);
    }
    read_branch(b_p4_, entry);
    return n;
  }

  SHiP::MCParticle build_particle(std::size_t idx,
                                  SHiP::Vec3<SHiP::Length> const& vertex,
                                  SHiP::Time const& time) const {
    SHiP::MCParticle mc;
    mc.pdg_code = pdg_[idx];
    SHiP::view::set_vertex(mc, vertex);
    // The rootracker "GeV" four-momentum columns are natural units: the
    // spatial components are momenta, GeV/c.
    SHiP::view::set_momentum(
        mc, {p4(idx, 0) * su::GeV_per_c, p4(idx, 1) * su::GeV_per_c,
             p4(idx, 2) * su::GeV_per_c});
    SHiP::view::set_energy(mc, p4(idx, 3) * su::GeV);
    SHiP::view::set_time(mc, time);
    mc.status = genie_status_to_hepmc(status_[idx]);
    // StdHep record indices for now; remapped once out_index is complete.
    // GENIE gives a first and an optional second mother, which it uses as two
    // distinct parents rather than as the endpoints of a range, so both are
    // kept verbatim.
    auto const fm = first_mother_[idx];
    if (fm >= 0) {
      mc.mothers.push_back(fm);
    }
    if (b_last_mother_ != nullptr) {
      auto const lm = last_mother_[idx];
      if (lm >= 0 && lm != fm) {
        mc.mothers.push_back(lm);
      }
    }
    return mc;
  }

  template <typename T>
  TBranch* enable_fixed_branch(char const* name, T* address, int expected_len) {
    TBranch* const branch = require_branch(name);
    TLeaf const* const leaf = branch->GetLeaf(name);
    // One leaf only: SetBranchAddress lays any further leaves out after our
    // buffer, and GetEntry would write past it.
    if (leaf == nullptr || branch->GetNleaves() != 1 ||
        leaf->GetLeafCount() != nullptr ||
        leaf->GetLenStatic() != expected_len) {
      throw std::runtime_error("genie_reader_source: branch '" +
                               std::string{name} + "' in '" + file_name_ +
                               "' does not have the expected rootracker "
                               "layout");
    }
    bind_branch(name, address);
    return branch;
  }

  template <typename T>
  TBranch* enable_particle_array(char const* name, T* address,
                                 TLeaf const* count_leaf,
                                 int expected_static_len) {
    TBranch* const branch = require_branch(name);
    TLeaf const* const leaf = branch->GetLeaf(name);
    if (leaf == nullptr || branch->GetNleaves() != 1 ||
        leaf->GetLeafCount() != count_leaf ||
        leaf->GetLenStatic() != expected_static_len) {
      throw std::runtime_error("genie_reader_source: branch '" +
                               std::string{name} + "' in '" + file_name_ +
                               "' does not have the expected rootracker "
                               "layout");
    }
    bind_branch(name, address);
    return branch;
  }

  // Like enable_fixed_branch(..., 1) but tolerates a missing branch, leaving
  // *address at its caller-supplied default. Used for optional event-header
  // provenance. Warns, so that a run reporting weight 1.0 because the file
  // says so is distinguishable from one where the weight was simply not found.
  template <typename T>
  TBranch* enable_optional_scalar(char const* name, T* address) {
    if (tree_->GetBranch(name) == nullptr) {
      spdlog::warn(
          "genie_reader_source: '{}' has no '{}' branch — the EventHeader "
          "keeps its default",
          file_name_, name);
      return nullptr;
    }
    return enable_fixed_branch(name, address, 1);
  }

  TBranch* require_branch(char const* name) const {
    TBranch* const branch = tree_->GetBranch(name);
    if (branch == nullptr) {
      throw std::runtime_error("genie_reader_source: branch '" +
                               std::string{name} + "' missing from '" +
                               file_name_ +
                               "' — is this a rootracker file (gntpc -f "
                               "rootracker)?");
    }
    return branch;
  }

  // Enable a branch and point it at our buffer. SetBranchAddress answers with
  // an ESetBranchAddressStatus: negative means it could not bind the branch to
  // this address (a type mismatch, typically), while every non-negative value
  // is a match, possibly through a conversion. Left unchecked a mismatch binds
  // nothing and the buffer keeps whatever it held, so a file whose columns have
  // the wrong type would read as silent garbage rather than an error.
  template <typename T>
  void bind_branch(char const* name, T* address) {
    tree_->SetBranchStatus(name, true);
    if (tree_->SetBranchAddress(name, address) < 0) {
      throw std::runtime_error("genie_reader_source: branch '" +
                               std::string{name} + "' in '" + file_name_ +
                               "' does not have the expected rootracker type");
    }
    tree_->AddBranchToCache(name, true);
  }

  void read_branch(TBranch* branch, long long entry) const {
    if (branch->GetEntry(entry) <= 0) {
      throw std::runtime_error("genie_reader_source: failed to read branch '" +
                               std::string{branch->GetName()} + "' at entry " +
                               std::to_string(entry) + " in '" + file_name_ +
                               "'");
    }
  }

  void require_in_range(long long entry) const {
    if (entry < 0) {
      throw std::runtime_error("genie_reader_source: negative entry " +
                               std::to_string(entry) + " requested from '" +
                               file_name_ + "'");
    }
    if (entry >= n_entries_) {
      throw std::runtime_error(
          "genie_reader_source: input exhausted — the workflow requested "
          "entry " +
          std::to_string(entry) + " but '" + file_name_ + "' holds only " +
          std::to_string(n_entries_) +
          " events. Reduce the driver's event count or provide a larger "
          "file.");
    }
  }

  double p4(std::size_t i, std::size_t k) const { return p4_[(4 * i) + k]; }

  std::string file_name_;
  long long first_entry_;
  SHiP::aegir::record_mode record_;
  // Declaration order matters: the TTree stays attached to the underlying
  // file for lazy basket reads, so it must be destroyed before file_.
  std::unique_ptr<RFile> file_;
  std::unique_ptr<TTree> tree_;
  long long n_entries_ = 0;

  // Non-owning branch pointers into tree_.
  TBranch* b_n_particles_ = nullptr;
  TBranch* b_vtx_ = nullptr;
  TBranch* b_pdg_ = nullptr;
  TBranch* b_status_ = nullptr;
  TBranch* b_first_mother_ = nullptr;
  TBranch* b_last_mother_ = nullptr;
  TBranch* b_p4_ = nullptr;
  TBranch* b_weight_ = nullptr;
  TBranch* b_evt_num_ = nullptr;

  int count_max_ = 0;
  int n_particles_ = 0;
  std::array<double, 4> vtx_{};  // x, y, z, t (SI: m, s)
  std::vector<int> pdg_;
  std::vector<int> status_;
  std::vector<int> first_mother_;
  std::vector<int> last_mother_;
  std::vector<double> p4_;  // [n][4]: px, py, pz, E (GeV)

  // Event-level provenance for the EventHeader; defaults survive when the
  // optional EvtWght/EvtNum branches are absent.
  double weight_ = 1.0;
  int evt_num_ = -1;

  // Serialises TTree access across the concurrent mc_particles and event_header
  // provider nodes.
  std::mutex io_mutex_;
};

}  // namespace

PHLEX_REGISTER_PROVIDERS(s, config) {
  auto const file = config.get<std::string>("file");
  auto const tree = config.get<std::string>("tree", std::string{"gRooTracker"});
  auto const first_entry = config.get<long>("first_entry", 0L);
  if (first_entry < 0) {
    throw std::runtime_error("genie_reader_source: first_entry must be >= 0");
  }
  auto const record = SHiP::aegir::value_or_throw(
      SHiP::aegir::parse_record_mode(
          config.get<std::string>("record", std::string{"final_state"})),
      "genie_reader_source");

  auto const source = std::make_shared<GenieReaderSource>(
      file, tree, static_cast<long long>(first_entry), record);
  SHiP::aegir::provide_mc_particles(
      s,
      [source](phlex::data_cell_index const& id) {
        return source->generate(id);
      },
      phlex::concurrency::serial,
      [source](phlex::data_cell_index const& id) {
        return source->generate_header(id);
      });
}
