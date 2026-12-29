// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// sim_output_module.cpp — Phlex module plugin
//
// Observers for simulation output:
//   - RNTuple parallel writer for MCParticles and SimResult
//   - Validation histograms

#include <oneapi/tbb/concurrent_queue.h>
#include <oneapi/tbb/enumerable_thread_specific.h>
#include <oneapi/tbb/global_control.h>
#include <spdlog/spdlog.h>

#include <ROOT/Hist/ConvertToTH1.hxx>
#include <ROOT/RFieldToken.hxx>
#include <ROOT/RHist.hxx>
#include <ROOT/RHistConcurrentFiller.hxx>
#include <ROOT/RHistFillContext.hxx>
#include <ROOT/RNTupleFillContext.hxx>
#include <ROOT/RNTupleModel.hxx>
#include <ROOT/RNTupleParallelWriter.hxx>
#include <ROOT/RNTupleWriteOptions.hxx>
#include <SHiP/EventHeader.hpp>
#include <SHiP/MCParticle.hpp>
#include <SHiP/SimHit.hpp>
#include <SHiP/SimParticle.hpp>
#include <SHiP/SimResult.hpp>
#include <SHiP/io/Provenance.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <boost/json.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "TH1D.h"
#include "hepmc_status.hpp"
#include "math_utils.hpp"
#include "phlex/core/product_selector.hpp"
#include "phlex/model/handle.hpp"
#include "phlex/module.hpp"
#include "root_compat.hpp"
#include "scoring_plane_id.hpp"

namespace {

using ROOT::REntry;
using ROOT::RNTupleModel;
using ROOT::RNTupleParallelWriter;
using ROOT::Experimental::RHist;
using ROOT::Experimental::RHistConcurrentFiller;
using ROOT::Experimental::RHistFillContext;
using SHiP::aegir::RFile;

// Field tokens cached once per context to avoid a per-event name lookup.
// Entries and tokens belong to their context's clone of the model, so they
// must stay together with the context.
struct MCFillState {
  std::shared_ptr<ROOT::RNTupleFillContext> ctx;
  std::unique_ptr<REntry> entry;
  ROOT::RFieldToken event_number;
  ROOT::RFieldToken event_header;
  ROOT::RFieldToken mc_particles;
};

struct SimFillState : MCFillState {
  ROOT::RFieldToken sim_hits;
  ROOT::RFieldToken sim_particles;
  ROOT::RFieldToken plane_particles;
};

// Write options that bound per-context buffering. The stock defaults target
// ~400 MiB of write memory per fill context (128 MiB zipped cluster target,
// 1.28 GB max unzipped cluster), which multiplied across fill contexts made
// writer memory grow with the event count until every context saturated
// (issue #77).
ROOT::RNTupleWriteOptions make_write_options(std::size_t cluster_mib) {
  ROOT::RNTupleWriteOptions opts;
  std::size_t const cluster_bytes = cluster_mib * 1024 * 1024;
  opts.SetApproxZippedClusterSize(cluster_bytes);
  // The default max is 10x the approx target, but only at construction time —
  // keep the same ratio for the new target.
  opts.SetMaxUnzippedClusterSize(10 * cluster_bytes);
  return opts;
}

// Fixed-size pool of fill states. Bounds writer memory to
// n_contexts x per-context buffering, independent of the TBB thread count:
// per-thread storage would grow to one context per worker thread (56 on
// production hosts) as TBB migrates tasks. A fill context may be used from
// different threads as long as uses do not overlap; the queue pop/push
// provides that synchronization.
//
// When all states are leased, acquire() blocks the calling thread. That is
// deliberate: it is the writer's backpressure. Blocked write() calls occupy
// TBB worker threads, so when the writer falls behind, the framework runs
// out of threads to simulate further events and the source stalls — keeping
// the number of completed-but-unwritten events (whose products are pinned in
// memory) at ~thread count instead of growing with the event count.
template <typename State>
class FillStatePool {
 public:
  template <typename Init>
  FillStatePool(RNTupleParallelWriter& writer, std::size_t n_contexts,
                Init init) {
    for (std::size_t i = 0; i < n_contexts; ++i) {
      auto state = std::make_unique<State>();
      state->ctx = writer.CreateFillContext();
      state->entry = state->ctx->CreateEntry();
      init(*state);
      states_.push(std::move(state));
    }
  }

  // RAII lease: the state returns to the pool even if Fill throws.
  class Lease {
   public:
    explicit Lease(FillStatePool& pool) : pool_{pool} {
      pool_.states_.pop(state_);
    }
    ~Lease() { pool_.states_.push(std::move(state_)); }
    Lease(Lease const&) = delete;
    Lease& operator=(Lease const&) = delete;
    Lease(Lease&&) = delete;
    Lease& operator=(Lease&&) = delete;
    State& operator*() const { return *state_; }

   private:
    FillStatePool& pool_;
    std::unique_ptr<State> state_;
  };

  Lease acquire() { return Lease{*this}; }

  // Flushes and drops every context. Destructing a context flushes it too,
  // but ROOT only logs a failure there, so the writer flushes through here to
  // see it. Call once all leases are back.
  void close() {
    std::unique_ptr<State> state;
    while (states_.try_pop(state)) {
      state->ctx->FlushCluster();
      state.reset();
    }
  }

 private:
  tbb::concurrent_bounded_queue<std::unique_ptr<State>> states_;
};

// Logs an error from a noexcept context (destructors, end-of-job file
// writes): a failure inside the logger must not escape, so it falls back to
// a fixed message on stderr.
template <typename... Args>
void log_error(spdlog::format_string_t<Args...> fmt, Args&&... args) noexcept {
  try {
    spdlog::error(fmt, std::forward<Args>(args)...);
  } catch (...) {
    (void)std::fputs("sim_output_module: logging an error failed\n", stderr);
  }
}

// What the workflow tells the output module about the job, for its provenance
// record. phlex gives a module only its own configuration block, so anything
// from the rest of the job reaches it through here.
struct ProvenanceConfig {
  // The event total the driver was given; n_events_processed falling short
  // of it marks a file whose job stopped early.
  std::optional<std::uint64_t> n_requested;
  // Protons on target the job corresponds to, for PoT-normalised samples.
  std::optional<double> pot;
  // The whole job configuration as JSON (lib.with_run_info).
  std::string run_info;
  // Files the job depends on, by role (e.g. geometry, field_map); their
  // content is hashed when the record is written.
  std::map<std::string, std::string> external_files;
  // Files the job read events from.
  std::vector<std::string> input_files;
};

// Seeds the configuration sets: every `seed` or `*_seed` integer of a source
// or module block, keyed by block name ("pythia8", "geant4", ...), or by
// "<block>.<key>" for a `*_seed`. A seed drawn at random because none was
// configured is not in the configuration, so it is not recorded; set seeds
// explicitly for jobs that must be reproducible.
std::map<std::string, std::uint64_t> configured_seeds(
    std::string const& run_info) {
  std::map<std::string, std::uint64_t> seeds;
  if (run_info.empty()) {
    return seeds;
  }
  auto const job = boost::json::parse(run_info);
  if (!job.is_object()) {
    return seeds;
  }
  for (auto const& group : job.as_object()) {
    if (!group.value().is_object()) {
      continue;
    }
    for (auto const& block : group.value().as_object()) {
      if (!block.value().is_object()) {
        continue;
      }
      for (auto const& member : block.value().as_object()) {
        std::string_view const key = member.key();
        bool const is_seed = key == "seed" || key.ends_with("_seed");
        if (!is_seed ||
            !(member.value().is_int64() || member.value().is_uint64())) {
          continue;
        }
        std::string name{block.key()};
        if (key != "seed") {
          name += '.';
          name += key;
        }
        // The record holds unsigned seeds; leave a negative one out rather
        // than lose the whole record.
        if (member.value().is_int64() && member.value().get_int64() < 0) {
          spdlog::warn(
              "sim_output_module: seed {} = {} is negative, not recorded", name,
              member.value().get_int64());
          continue;
        }
        seeds.emplace(std::move(name),
                      member.value().to_number<std::uint64_t>());
      }
    }
  }
  return seeds;
}

// Per-file bookkeeping, written as the provenance record (SHiP::JobProvenance)
// next to the "events" RNTuple once the dataset is committed. hadd keeps one
// record per input, so readers sum the counts over records.
class ProvenanceRecorder {
 public:
  ProvenanceRecorder(std::string filename, ProvenanceConfig config)
      : filename_{std::move(filename)}, config_{std::move(config)} {}

  // Every event that reached the writer, before filter_empty drops any.
  void count_processed() {
    total_processed_.fetch_add(1, std::memory_order_relaxed);
  }

  void count_written(double weight) {
    total_written_.fetch_add(1, std::memory_order_relaxed);
    sum_weights_.fetch_add(weight, std::memory_order_relaxed);
    sum_weights2_.fetch_add(weight * weight, std::memory_order_relaxed);
  }

  void mark_write_failed() {
    write_failed_.store(true, std::memory_order_relaxed);
  }

  // Call only after the RNTuple writer has committed and closed the file.
  void write() const noexcept {
    if (write_failed_.load(std::memory_order_relaxed)) {
      return;
    }
    try {
      log_counts();
      auto job = SHiP::io::make_job_provenance("aegir");
      job.versions.emplace("aegir", AEGIR_VERSION);
      job.config = config_.run_info;
      job.seeds = configured_seeds(config_.run_info);
      job.input_files = config_.input_files;
      job.external_files = config_.external_files;
      for (auto const& [role, path] : config_.external_files) {
        job.external_md5.emplace(role, SHiP::io::file_md5(path));
      }
      job.n_events_requested = config_.n_requested;
      job.n_events_processed = total_processed_.load();
      job.n_events_written = total_written_.load();
      job.pot = config_.pot;
      job.sum_weights = sum_weights_.load();
      job.sum_weights2 = sum_weights2_.load();

      SHiP::io::write_provenance(filename_, job, {});
      spdlog::info("sim_output_module: wrote provenance to '{}'", filename_);
    } catch (std::exception const& e) {
      log_error("sim_output_module: failed to write provenance to '{}': {}",
                filename_, e.what());
    }
  }

 private:
  // Only filter_empty makes the two counts differ. A job that wrote nothing
  // but saw events is worth a warning: it is how sensitive detectors that
  // match no volume show up.
  void log_counts() const {
    auto const processed = total_processed_.load();
    auto const written = total_written_.load();
    if (written == processed) {
      spdlog::info("sim_output_module: wrote {} event(s) to '{}'", written,
                   filename_);
    } else if (written == 0) {
      spdlog::warn(
          "sim_output_module: no events written to '{}': all {} had no hits "
          "and were dropped by filter_empty. Check that sensitive_volumes "
          "match volumes in the geometry",
          filename_, processed);
    } else {
      spdlog::info(
          "sim_output_module: wrote {} of {} event(s) to '{}'; {} had no "
          "hits and were dropped by filter_empty",
          written, processed, filename_, processed - written);
    }
  }

  std::string filename_;
  ProvenanceConfig config_;
  std::atomic<std::uint64_t> total_processed_{0};
  std::atomic<std::uint64_t> total_written_{0};
  std::atomic<double> sum_weights_{0.0};
  std::atomic<double> sum_weights2_{0.0};
  std::atomic<bool> write_failed_{false};
};

// Combines an RNTupleParallelWriter with its FillStatePool<State> in the
// required destruction order and emits the startup log. finish() closes the
// file explicitly and adds the provenance record.
template <typename State>
class PooledRNTupleWriter {
 public:
  template <typename Init>
  PooledRNTupleWriter(std::unique_ptr<RNTupleModel> model,
                      std::string const& filename, std::size_t cluster_mib,
                      std::size_t n_contexts, Init init)
      : writer_{RNTupleParallelWriter::Recreate(
            std::move(model), "events", filename,
            make_write_options(cluster_mib))},
        pool_{std::in_place, *writer_, n_contexts, std::move(init)} {
    spdlog::info(
        "sim_output_module: writing '{}' with {} fill context(s), "
        "{} MiB cluster target",
        filename, n_contexts, cluster_mib);
  }

  auto acquire() {
    if (!pool_) {
      throw std::logic_error("sim_output_module: write after finish()");
    }
    return pool_->acquire();
  }

  // Flushes, commits and closes the RNTuple, then adds the provenance. A
  // failure in any step leaves the file without a record. RNTuple's own
  // destructors would only log these failures, so each step is run here first.
  void finish(ProvenanceRecorder& summary) noexcept {
    auto const attempt = [&summary](auto&& step) {
      try {
        step();
      } catch (std::exception const& e) {
        summary.mark_write_failed();
        log_error("sim_output_module: closing output failed: {}", e.what());
      } catch (...) {
        summary.mark_write_failed();
      }
    };

    if (pool_) {
      attempt([this] { pool_->close(); });
    }
    // Unconditional: contexts must not outlive the writer, even after a failed
    // flush, and all must be gone before CommitDataset().
    pool_.reset();
    attempt([this] { writer_->CommitDataset(); });
    writer_.reset();
    summary.write();
  }

 private:
  // The pool (holding all fill contexts) must be destroyed before the dataset
  // is committed ("all fill contexts must be destroyed before CommitDataset()
  // is called"); the destructor resets it first, then commits explicitly.
  std::unique_ptr<RNTupleParallelWriter> writer_;
  std::optional<FillStatePool<State>> pool_;
};

// Bind an input product directly for the duration of Fill (which only reads
// it), avoiding a full copy of the collection every event. REntry::BindRawPtr
// takes void* because REntry is shared by read and write paths.
template <typename T>
void bind_readonly(REntry& entry, ROOT::RFieldToken token, T const& value) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
  entry.BindRawPtr(token, const_cast<T*>(&value));
}

std::unique_ptr<RNTupleModel> make_mc_model() {
  auto model = RNTupleModel::CreateBare();
  // The phlex event number: the multi-threaded writer stores events in the
  // order they finish, so entry order says nothing about which event it is.
  model->MakeField<std::uint64_t>("event_number");
  model->MakeField<SHiP::EventHeader>("event_header");
  model->MakeField<std::vector<SHiP::MCParticle>>("mc_particles");
  return model;
}

std::unique_ptr<RNTupleModel> make_sim_model() {
  auto model = make_mc_model();
  model->MakeField<std::vector<SHiP::SimHit>>("sim_hits");
  model->MakeField<std::vector<SHiP::SimParticle>>("sim_particles");
  // Replay record of a record_particles scoring plane; empty otherwise.
  model->MakeField<std::vector<SHiP::MCParticle>>("plane_particles");
  return model;
}

void init_mc_tokens(MCFillState& state) {
  state.event_number = state.entry->GetToken("event_number");
  state.event_header = state.entry->GetToken("event_header");
  state.mc_particles = state.entry->GetToken("mc_particles");
}

// event_number is taken by non-const reference because REntry::BindRawPtr
// takes void*, avoiding a redundant const_cast on the caller's local.
void bind_mc_fields(MCFillState& state, std::uint64_t& event_number,
                    SHiP::EventHeader const& header,
                    std::vector<SHiP::MCParticle> const& particles) {
  state.entry->BindRawPtr(state.event_number, &event_number);
  bind_readonly(*state.entry, state.event_header, header);
  bind_readonly(*state.entry, state.mc_particles, particles);
}

using HistD = RHist<double>;
using FillerD = RHistConcurrentFiller<double>;
using ContextD = RHistFillContext<double>;

struct HistSpec {
  char const* name;
  char const* title;
  int nbins;
  double low;
  double high;
};

template <typename Enum>
constexpr std::size_t hist_idx(Enum id) noexcept {
  return std::to_underlying(id);
}

std::shared_ptr<HistD> make_hist(HistSpec const& spec) {
  return std::make_shared<HistD>(static_cast<std::uint64_t>(spec.nbins),
                                 std::make_pair(spec.low, spec.high));
}

void validate_histo_parent(std::string_view filename) {
  auto const parent = std::filesystem::path{filename}.parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    if (!std::filesystem::is_directory(parent, ec)) {
      throw std::runtime_error(std::format(
          "sim_output_module: histo_file '{}': parent '{}' is not an existing "
          "directory{}",
          filename, parent.string(), ec ? " (" + ec.message() + ")" : ""));
    }
  }
}

void log_histo_write_error(std::string const& filename,
                           char const* detail) noexcept {
  try {
    spdlog::error(
        "sim_output_module: failed to write validation histograms to "
        "'{}': {}",
        filename, detail);
  } catch (...) {  // NOLINT(bugprone-empty-catch) -- cannot propagate from dtor
  }
}

// Descriptor-driven set of thread-safe validation histograms backed by
// per-thread RHistFillContext atomic fillers. Pre-validates the output parent
// directory's existence (not writability) at construction time and
// flushes/writes all histograms on destruction.
template <std::size_t N>
class ConcurrentHistSet {
  static_assert(N > 0);

 public:
  using Contexts = std::array<std::shared_ptr<ContextD>, N>;

  ConcurrentHistSet(std::string filename, std::array<HistSpec, N> specs)
      : ConcurrentHistSet{std::move(filename), specs,
                          std::make_index_sequence<N>{}} {}

  ConcurrentHistSet(ConcurrentHistSet const&) = delete;
  ConcurrentHistSet& operator=(ConcurrentHistSet const&) = delete;
  ConcurrentHistSet(ConcurrentHistSet&&) = delete;
  ConcurrentHistSet& operator=(ConcurrentHistSet&&) = delete;

  ~ConcurrentHistSet() {
    // Destroy per-thread fill contexts so their stats flush back into the
    // histograms before we read them, and so the concurrent fillers see no
    // live contexts at their own destruction (which would std::terminate).
    fill_contexts_.clear();
    try {
      auto file = RFile::Recreate(filename_);
      for (auto const& [hist, spec] : std::views::zip(hists_, specs_)) {
        auto th1 = ROOT::Experimental::Hist::ConvertToTH1D(*hist);
        th1->SetNameTitle(spec.name, spec.title);
        file->Put(spec.name, *th1);
      }
    } catch (std::exception const& e) {
      // RException, filesystem errors etc. — must not escape the destructor.
      log_histo_write_error(filename_, e.what());
    } catch (...) {
      log_histo_write_error(filename_, "unknown error");
    }
  }

  Contexts const& local_contexts() {
    auto& ctxs = fill_contexts_.local();
    if (!ctxs.back()) {
      Contexts fresh;
      for (auto&& [ctx, filler] : std::views::zip(fresh, fillers_)) {
        ctx = filler.CreateFillContext();
      }
      ctxs = std::move(fresh);
    }
    return ctxs;
  }

 private:
  // FillerD is neither default-constructible nor movable/assignable, so
  // std::array<FillerD, N> must be aggregate-initialized in place via pack
  // expansion.
  template <std::size_t... Is>
  ConcurrentHistSet(std::string filename, std::array<HistSpec, N> specs,
                    std::index_sequence<Is...>)
      : filename_{std::move(filename)},
        specs_{specs},
        hists_{make_hist(specs_[Is])...},
        fillers_{FillerD{hists_[Is]}...} {
    validate_histo_parent(filename_);
  }

  // Member order matters: fill_contexts_ must be destroyed before fillers_
  // (RHistConcurrentFiller terminates if any context is still alive), and
  // fillers_ before hists_.
  std::string filename_;
  std::array<HistSpec, N> specs_;
  std::array<std::shared_ptr<HistD>, N> hists_;
  std::array<FillerD, N> fillers_;
  tbb::enumerable_thread_specific<Contexts> fill_contexts_;
};

// The plane-hit PDG histogram covers |PDG| < 6000, which takes in the
// hyperons and the charm and beauty baryons. Nuclei and ions (10LZZZAAAI) are
// far outside that, so it fills them into one extra bin on each side, at
// +-kIonPdgBin, rather than its overflow.
constexpr double kIonPdgBin = 6000;
constexpr std::int32_t kIonPdgThreshold = 1000000000;

double pdg_bin(std::int32_t pdg) {
  if (pdg <= -kIonPdgThreshold || pdg >= kIonPdgThreshold) {
    return pdg > 0 ? kIonPdgBin : -kIonPdgBin;
  }
  return static_cast<double>(pdg);
}

// RNTuple writer for MC particles only (used when no G4 simulation)
class MCRNTupleWriter {
 public:
  MCRNTupleWriter(std::string const& filename, std::size_t cluster_mib,
                  std::size_t n_contexts, ProvenanceConfig provenance)
      : writer_{make_mc_model(), filename, cluster_mib, n_contexts,
                init_mc_tokens},
        summary_{filename, std::move(provenance)} {}

  ~MCRNTupleWriter() { writer_.finish(summary_); }

  void write(phlex::handle<std::vector<SHiP::MCParticle>> particles,
             SHiP::EventHeader const& header) {
    // mc_only never filters, so every event processed is also written.
    summary_.count_processed();
    std::uint64_t event_number = particles.data_cell_index().number();
    auto const lease = writer_.acquire();
    auto& state = *lease;
    bind_mc_fields(state, event_number, header, *particles);
    try {
      state.ctx->Fill(*state.entry);
    } catch (...) {
      summary_.mark_write_failed();
      throw;
    }
    summary_.count_written(header.weight);
  }

 private:
  PooledRNTupleWriter<MCFillState> writer_;
  ProvenanceRecorder summary_;
};

// RNTuple writer for full simulation output (MC + G4 hits)
class SimRNTupleWriter {
 public:
  SimRNTupleWriter(std::string const& filename, bool filter_empty,
                   std::size_t cluster_mib, std::size_t n_contexts,
                   ProvenanceConfig provenance)
      : filter_empty_{filter_empty},
        writer_{make_sim_model(), filename, cluster_mib, n_contexts,
                [](SimFillState& state) {
                  init_mc_tokens(state);
                  state.sim_hits = state.entry->GetToken("sim_hits");
                  state.sim_particles = state.entry->GetToken("sim_particles");
                  state.plane_particles =
                      state.entry->GetToken("plane_particles");
                }},
        summary_{filename, std::move(provenance)} {}

  ~SimRNTupleWriter() { writer_.finish(summary_); }

  void write(phlex::handle<std::vector<SHiP::MCParticle>> particles,
             SHiP::SimResult const& result,
             std::vector<SHiP::MCParticle> const& plane_particles,
             SHiP::EventHeader const& header) {
    // The header is dropped with the rest of the event, never on its own —
    // a header written without its particles would desynchronise the fields.
    summary_.count_processed();

    if (filter_empty_ && result.hits.empty()) {
      return;
    }
    std::uint64_t event_number = particles.data_cell_index().number();
    auto const lease = writer_.acquire();
    auto& state = *lease;
    bind_mc_fields(state, event_number, header, *particles);
    bind_readonly(*state.entry, state.sim_hits, result.hits);
    bind_readonly(*state.entry, state.sim_particles, result.particles);
    bind_readonly(*state.entry, state.plane_particles, plane_particles);
    try {
      state.ctx->Fill(*state.entry);
    } catch (...) {
      summary_.mark_write_failed();
      throw;
    }
    summary_.count_written(header.weight);
  }

 private:
  bool filter_empty_;
  PooledRNTupleWriter<SimFillState> writer_;
  ProvenanceRecorder summary_;
};

// Validation histograms for MC particles (thread-safe via per-thread
// RHistFillContext atomic fillers)
class MCHistogrammer {
 public:
  explicit MCHistogrammer(std::string filename)
      : hists_{std::move(filename), kSpecs} {}

  void observe(std::vector<SHiP::MCParticle> const& particles) {
    using enum HistId;
    auto const& ctxs = hists_.local_contexts();
    // Only final-state particles are histogrammed, so the plots mean "what
    // was handed to the detector simulation" whichever record mode the
    // generator ran in. Under `record: 'full'` the collection also holds
    // beams, strings and decayed mothers, which would swamp the PDG axis and
    // overflow the multiplicity one. The written product is unaffected — the
    // full record still reaches disk.
    std::size_t multiplicity = 0;
    for (auto const& p : particles) {
      if (!SHiP::aegir::hepmc::is_final_state(p.status)) {
        continue;
      }
      ++multiplicity;
      // Histograms are filled in the storage units straight off the persisted
      // structs; no unit conversion occurs (docs/units.md).
      double const pmag = SHiP::aegir::magnitude(p.momentum);
      ctxs[hist_idx(kMomentum)]->Fill(pmag);
      ctxs[hist_idx(kPdg)]->Fill(static_cast<double>(p.pdg_code));
    }
    ctxs[hist_idx(kMultiplicity)]->Fill(static_cast<double>(multiplicity));
  }

 private:
  enum class HistId : std::uint8_t {
    kMultiplicity,
    kMomentum,
    kPdg,
    kCount,
  };

  static constexpr std::array<HistSpec, hist_idx(HistId::kCount)> kSpecs{{
      {.name = "h_mc_multiplicity",
       .title = "MC particles per event;N;Events",
       .nbins = 200,
       .low = -0.5,
       .high = 199.5},
      {.name = "h_mc_momentum",
       .title = "MC particle |p|;|p| [GeV/c];Entries",
       .nbins = 200,
       .low = 0.,
       .high = 500.},
      // Range reaches ±2212 so protons/neutrons and hyperons land in real
      // bins rather than overflow; nuclei (10-digit codes) still overflow.
      {.name = "h_mc_pdg",
       .title = "MC particle PDG code;PDG;Entries",
       .nbins = 5000,
       .low = -2500.5,
       .high = 2499.5},
  }};

  ConcurrentHistSet<hist_idx(HistId::kCount)> hists_;
};

// Validation histograms for full simulation (thread-safe via per-thread
// RHistFillContext atomic fillers). Scoring-plane hits fill their own
// h_plane_hit_* histograms and are left out of the h_hit_* ones, which describe
// the detector's hits: plane hits carry detector id 100 and no energy deposit.
class SimHistogrammer {
 public:
  explicit SimHistogrammer(std::string filename)
      : hists_{std::move(filename), kSpecs} {}

  void observe(std::vector<SHiP::MCParticle> const& particles,
               SHiP::SimResult const& result) {
    using enum HistId;
    auto const& ctxs = hists_.local_contexts();
    // Final-state entries only, for the reason given in MCHistogrammer.
    std::size_t mc_multiplicity = 0;
    for (auto const& p : particles) {
      if (!SHiP::aegir::hepmc::is_final_state(p.status)) {
        continue;
      }
      ++mc_multiplicity;
      double const pmag = SHiP::aegir::magnitude(p.momentum);
      ctxs[hist_idx(kMcMomentum)]->Fill(pmag);
    }
    ctxs[hist_idx(kMcMultiplicity)]->Fill(static_cast<double>(mc_multiplicity));
    std::size_t plane_hits = 0;
    for (auto const& hit : result.hits) {
      if (hit.detector_id == SHiP::aegir::g4::kScoringPlaneDetectorId) {
        ++plane_hits;
        ctxs[hist_idx(kPlaneHitId)]->Fill(
            static_cast<double>(hit.geometry_node_id));
        ctxs[hist_idx(kPlaneHitMomentum)]->Fill(
            SHiP::aegir::magnitude(hit.momentum));
        ctxs[hist_idx(kPlaneHitPdg)]->Fill(pdg_bin(hit.pdg_code));
        continue;
      }
      ctxs[hist_idx(kHitEdep)]->Fill(hit.energy_deposit);
      ctxs[hist_idx(kHitZ)]->Fill(hit.position[2]);
      ctxs[hist_idx(kHitDetector)]->Fill(static_cast<double>(hit.detector_id));
      ctxs[hist_idx(kHitMomentum)]->Fill(SHiP::aegir::magnitude(hit.momentum));
    }
    ctxs[hist_idx(kHitMultiplicity)]->Fill(
        static_cast<double>(result.hits.size() - plane_hits));
    ctxs[hist_idx(kPlaneHitMultiplicity)]->Fill(
        static_cast<double>(plane_hits));
    ctxs[hist_idx(kParticleMultiplicity)]->Fill(
        static_cast<double>(result.particles.size()));
  }

 private:
  enum class HistId : std::uint8_t {
    kMcMultiplicity,
    kMcMomentum,
    kHitMultiplicity,
    kHitEdep,
    kHitZ,
    kHitDetector,
    kHitMomentum,
    kPlaneHitMultiplicity,
    kPlaneHitId,
    kPlaneHitMomentum,
    kPlaneHitPdg,
    kParticleMultiplicity,
    kCount,
  };

  static constexpr std::array<HistSpec, hist_idx(HistId::kCount)> kSpecs{{
      {.name = "h_mc_multiplicity",
       .title = "MC particles per event;N;Events",
       .nbins = 200,
       .low = -0.5,
       .high = 199.5},
      {.name = "h_mc_momentum",
       .title = "MC particle |p|;|p| [GeV/c];Entries",
       .nbins = 200,
       .low = 0.,
       .high = 500.},
      {.name = "h_hit_multiplicity",
       .title = "Sim hits per event (without scoring planes);N;Events",
       .nbins = 1000,
       .low = -0.5,
       .high = 999.5},
      {.name = "h_hit_edep",
       .title = "Hit energy deposit;E_{dep} [GeV];Entries",
       .nbins = 200,
       .low = 0.,
       .high = 1.0},
      {.name = "h_hit_z",
       .title = "Hit z position;z [mm];Entries",
       .nbins = 200,
       .low = -1000.,
       .high = 120000.},
      {.name = "h_hit_detector",
       .title = "Hit detector ID;Detector ID;Entries",
       .nbins = 100,
       .low = -0.5,
       .high = 99.5},
      {.name = "h_hit_momentum",
       .title = "Hit |p|;|p| [GeV/c];Entries",
       .nbins = 200,
       .low = 0.,
       .high = 500.},
      {.name = "h_plane_hit_multiplicity",
       .title = "Scoring-plane hits per event;N;Events",
       .nbins = 1000,
       .low = -0.5,
       .high = 999.5},
      {.name = "h_plane_hit_id",
       .title = "Scoring-plane hit plane id;Plane id;Entries",
       .nbins = 1000,
       .low = -0.5,
       .high = 999.5},
      {.name = "h_plane_hit_momentum",
       .title = "Scoring-plane hit |p|;|p| [GeV/c];Entries",
       .nbins = 200,
       .low = 0.,
       .high = 500.},
      {.name = "h_plane_hit_pdg",
       .title = "Scoring-plane hit PDG code;PDG;Entries",
       .nbins = 12001,
       .low = -kIonPdgBin - 0.5,
       .high = kIonPdgBin + 0.5},
      {.name = "h_particle_multiplicity",
       .title = "Sim particles per event;N;Events",
       .nbins = 1000,
       .low = -0.5,
       .high = 999.5},
  }};

  ConcurrentHistSet<hist_idx(HistId::kCount)> hists_;
};

// No-op observers for benchmarking pure framework overhead.
class MCNoop {
 public:
  void observe(std::vector<SHiP::MCParticle> const&) {}
};

class SimNoop {
 public:
  void observe(std::vector<SHiP::MCParticle> const&, SHiP::SimResult const&) {}
};

}  // namespace

PHLEX_REGISTER_ALGORITHMS(m, config) {
  using namespace phlex;

  auto const mode = config.get<std::string>("mode", std::string{"mc_only"});
  // The creator of the particle collection to write: the generator's
  // mc_particles, or a transform of them such as beam_spot_module. Must match
  // the geant4 module's particles_from.
  experimental::identifier const particles{
      config.get<std::string>("particles_from", std::string{"mc_particles"})};
  auto const rntuple_file =
      config.get<std::string>("rntuple_file", std::string{"sim_output.root"});
  auto const histo_file =
      config.get<std::string>("histo_file", std::string{"validation.root"});
  // Writer memory is bounded by fill_contexts x per-context buffering (which
  // scales with cluster_size_mib); see issue #77. The pool defaults to
  // min(4, framework threads): more contexts than threads can never fill
  // concurrently and would only multiply idle cluster buffers. phlex installs
  // its -j limit (a tbb::global_control) before loading modules, so the
  // active value here is the framework's thread count.
  auto const max_threads = tbb::global_control::active_value(
      tbb::global_control::max_allowed_parallelism);
  auto const cluster_mib = config.get<int>("cluster_size_mib", 32);
  auto const n_contexts = config.get<int>(
      "fill_contexts", static_cast<int>(std::min<std::size_t>(
                           4, std::max<std::size_t>(1, max_threads))));

  if (mode != "mc_only" && mode != "full" && mode != "noop" &&
      mode != "noop_full") {
    throw std::runtime_error(
        "Unknown sim_output_module mode: '" + mode +
        "' (expected 'mc_only', 'full', 'noop', or 'noop_full')");
  }
  if (cluster_mib <= 0 || n_contexts <= 0) {
    throw std::runtime_error(
        "sim_output_module: cluster_size_mib and fill_contexts must be "
        "positive");
  }
  // What goes into the provenance record beyond the counts. phlex gives a
  // module only its own block, so the workflow passes these on: the driver's
  // event total (n_events_requested, see lib.events), the whole job
  // configuration (run_info, see lib.with_run_info), the PoT a PoT-normalised
  // sample corresponds to, the files the job depends on by role
  // (external_files, hashed when the record is written), and the files it read
  // events from (input_files).
  ProvenanceConfig provenance{
      .n_requested = config.get_if_present<std::uint64_t>("n_events_requested"),
      .pot = config.get_if_present<double>("pot"),
      .run_info = config.get<std::string>("run_info", std::string{}),
      .external_files =
          config.get<std::map<std::string, std::string>>("external_files", {}),
      .input_files = config.get<std::vector<std::string>>("input_files", {}),
  };
  if (provenance.pot && !(*provenance.pot > 0.0)) {
    throw std::runtime_error("sim_output_module: pot must be positive");
  }

  if (mode == "noop") {
    auto const noop = m.make<MCNoop>();
    noop.observe("noop", &MCNoop::observe, concurrency::unlimited)
        .input_family(
            product_selector{.creator = particles, .layer = "event"_id});
  } else if (mode == "noop_full") {
    auto const noop = m.make<SimNoop>();
    noop.observe("noop", &SimNoop::observe, concurrency::unlimited)
        .input_family(
            product_selector{.creator = particles, .layer = "event"_id},
            product_selector{.creator = "geant4"_id,
                             .layer = "event"_id,
                             .suffix = "sim_result"_id});
  } else if (mode == "mc_only") {
    auto const writer = m.make<MCRNTupleWriter>(
        rntuple_file, static_cast<std::size_t>(cluster_mib),
        static_cast<std::size_t>(n_contexts), std::move(provenance));
    // Unlimited on purpose: excess write() calls block on the pool lease,
    // which throttles the framework when the writer is the bottleneck. phlex
    // has no in-flight-event limit, so a concurrency-limited node would let
    // completed events queue in front of it without bound, each pinning its
    // products in memory (issue #77).
    writer
        .observe("write_rntuple", &MCRNTupleWriter::write,
                 concurrency::unlimited)
        .input_family(
            product_selector{.creator = particles, .layer = "event"_id},
            product_selector{.creator = "event_header"_id,
                             .layer = "event"_id});

    auto const histogrammer = m.make<MCHistogrammer>(histo_file);
    histogrammer
        .observe("validate", &MCHistogrammer::observe, concurrency::unlimited)
        .input_family(
            product_selector{.creator = particles, .layer = "event"_id});
  } else {
    auto const filter_empty = config.get<bool>("filter_empty", false);

    auto const writer = m.make<SimRNTupleWriter>(
        rntuple_file, filter_empty, static_cast<std::size_t>(cluster_mib),
        static_cast<std::size_t>(n_contexts), std::move(provenance));
    // Unlimited on purpose: excess write() calls block on the pool lease,
    // which throttles the framework when the writer is the bottleneck. phlex
    // has no in-flight-event limit, so a concurrency-limited node would let
    // completed events queue in front of it without bound, each pinning its
    // products in memory (issue #77).
    writer
        .observe("write_rntuple", &SimRNTupleWriter::write,
                 concurrency::unlimited)
        .input_family(
            product_selector{.creator = particles, .layer = "event"_id},
            product_selector{.creator = "geant4"_id,
                             .layer = "event"_id,
                             .suffix = "sim_result"_id},
            product_selector{.creator = "geant4"_id,
                             .layer = "event"_id,
                             .suffix = "plane_particles"_id},
            product_selector{.creator = "event_header"_id,
                             .layer = "event"_id});

    auto const histogrammer = m.make<SimHistogrammer>(histo_file);
    histogrammer
        .observe("validate", &SimHistogrammer::observe, concurrency::unlimited)
        .input_family(
            product_selector{.creator = particles, .layer = "event"_id},
            product_selector{.creator = "geant4"_id,
                             .layer = "event"_id,
                             .suffix = "sim_result"_id});
  }
}
