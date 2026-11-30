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
#include <ROOT/RFile.hxx>
#include <ROOT/RHist.hxx>
#include <ROOT/RHistConcurrentFiller.hxx>
#include <ROOT/RHistFillContext.hxx>
#include <ROOT/RNTupleFillContext.hxx>
#include <ROOT/RNTupleModel.hxx>
#include <ROOT/RNTupleParallelWriter.hxx>
#include <ROOT/RNTupleWriteOptions.hxx>
#include <ROOT/RVersion.hxx>
#include <SHiP/EventHeader.hpp>
#include <SHiP/MCParticle.hpp>
#include <SHiP/SimHit.hpp>
#include <SHiP/SimParticle.hpp>
#include <SHiP/SimResult.hpp>
#include <SHiP/io/Provenance.hpp>
#include <algorithm>
#include <atomic>
#include <boost/json.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "TH1D.h"
#include "hepmc_status.hpp"
#include "math_utils.hpp"
#include "phlex/core/product_selector.hpp"
#include "phlex/model/handle.hpp"
#include "phlex/module.hpp"
#include "scoring_plane_id.hpp"

namespace {

using ROOT::REntry;
using ROOT::RNTupleModel;
using ROOT::RNTupleParallelWriter;
#if ROOT_VERSION_CODE >= ROOT_VERSION(6, 42, 0)
using ROOT::RFile;
#else
using ROOT::Experimental::RFile;
#endif
using ROOT::Experimental::RHist;
using ROOT::Experimental::RHistConcurrentFiller;
using ROOT::Experimental::RHistFillContext;

struct FillState {
  std::shared_ptr<ROOT::RNTupleFillContext> ctx;
  std::unique_ptr<REntry> entry;
  // Field tokens cached once per context to avoid a per-event name lookup.
  // Entries and tokens belong to their context's clone of the model, so they
  // must stay together with the context.
  ROOT::RFieldToken event_number;
  ROOT::RFieldToken event_header;
  ROOT::RFieldToken mc_particles;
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
class FillStatePool {
 public:
  template <typename Init>
  FillStatePool(RNTupleParallelWriter& writer, std::size_t n_contexts,
                Init init) {
    for (std::size_t i = 0; i < n_contexts; ++i) {
      auto state = std::make_unique<FillState>();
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
    FillState& operator*() const { return *state_; }

   private:
    FillStatePool& pool_;
    std::unique_ptr<FillState> state_;
  };

  Lease acquire() { return Lease{*this}; }

  // Flushes and drops every context. Destructing a context flushes it too,
  // but ROOT only logs a failure there, so the writer flushes through here to
  // see it. Call once all leases are back.
  void close() {
    std::unique_ptr<FillState> state;
    while (states_.try_pop(state)) {
      state->ctx->FlushCluster();
      state.reset();
    }
  }

 private:
  tbb::concurrent_bounded_queue<std::unique_ptr<FillState>> states_;
};

using HistD = RHist<double>;
using FillerD = RHistConcurrentFiller<double>;
using ContextD = RHistFillContext<double>;

std::shared_ptr<HistD> make_hist(int nbins, double low, double high) {
  return std::make_shared<HistD>(static_cast<std::uint64_t>(nbins),
                                 std::make_pair(low, high));
}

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
  std::string filename_;
  ProvenanceConfig config_;
  std::atomic<std::uint64_t> total_processed_{0};
  std::atomic<std::uint64_t> total_written_{0};
  std::atomic<double> sum_weights_{0.0};
  std::atomic<double> sum_weights2_{0.0};
  std::atomic<bool> write_failed_{false};
};

// The plane-hit PDG histogram covers |PDG| < 6000, which takes in the
// hyperons and the charm and beauty baryons. Nuclei and ions (10LZZZAAAI) are
// far outside that, so it fills them into one extra bin on each side, at
// +-kIonPdgBin, rather than its overflow.
constexpr double kIonPdgBin = 6000;

double pdg_bin(std::int32_t pdg) {
  if (std::abs(pdg) >= 1000000000) {
    return pdg > 0 ? kIonPdgBin : -kIonPdgBin;
  }
  return pdg;
}

// Flushes, commits and closes the RNTuple, then adds the provenance. A
// failure in any step leaves the file without a summary. RNTuple's own
// destructors would only log these failures, so each step is run here first.
void finish_file(std::optional<FillStatePool>& pool,
                 std::unique_ptr<RNTupleParallelWriter>& writer,
                 ProvenanceRecorder& summary) noexcept {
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

  attempt([&pool] { pool->close(); });
  // Unconditional: contexts must not outlive the writer, even after a failed
  // flush, and all must be gone before CommitDataset().
  pool.reset();
  attempt([&writer] { writer->CommitDataset(); });
  writer.reset();
  summary.write();
}

// RNTuple writer for MC particles only (used when no G4 simulation)
class MCRNTupleWriter {
 public:
  MCRNTupleWriter(std::string filename, std::size_t cluster_mib,
                  std::size_t n_contexts, ProvenanceConfig provenance)
      : summary_{filename, std::move(provenance)} {
    auto model = RNTupleModel::CreateBare();
    // The phlex event number: the multi-threaded writer stores events in the
    // order they finish, so entry order says nothing about which event it is.
    model->MakeField<std::uint64_t>("event_number");
    model->MakeField<SHiP::EventHeader>("event_header");
    model->MakeField<std::vector<SHiP::MCParticle>>("mc_particles");
    writer_ = RNTupleParallelWriter::Recreate(
        std::move(model), "events", filename, make_write_options(cluster_mib));
    pool_.emplace(*writer_, n_contexts, [](FillState& state) {
      state.event_number = state.entry->GetToken("event_number");
      state.event_header = state.entry->GetToken("event_header");
      state.mc_particles = state.entry->GetToken("mc_particles");
    });
    spdlog::info(
        "sim_output_module: writing '{}' with {} fill context(s), "
        "{} MiB cluster target",
        filename, n_contexts, cluster_mib);
  }

  ~MCRNTupleWriter() { finish_file(pool_, writer_, summary_); }

  void write(phlex::handle<std::vector<SHiP::MCParticle>> particles,
             SHiP::EventHeader const& header) {
    // mc_only never filters, so every event processed is also written.
    summary_.count_processed();
    std::uint64_t event_number = particles.data_cell_index().number();
    auto const lease = pool_->acquire();
    auto& state = *lease;
    // Bind the inputs directly for the duration of Fill (which only reads
    // them), avoiding a full copy of the particle vector every event.
    state.entry->BindRawPtr(state.event_number, &event_number);
    state.entry->BindRawPtr(state.event_header,
                            const_cast<SHiP::EventHeader*>(&header));
    state.entry->BindRawPtr(
        state.mc_particles,
        const_cast<std::vector<SHiP::MCParticle>*>(&*particles));
    try {
      state.ctx->Fill(*state.entry);
    } catch (...) {
      summary_.mark_write_failed();
      throw;
    }
    summary_.count_written(header.weight);
  }

 private:
  // The pool (holding all fill contexts) must be destroyed before the dataset
  // is committed ("all fill contexts must be destroyed before CommitDataset()
  // is called"); the destructor resets it first, then commits explicitly.
  std::unique_ptr<RNTupleParallelWriter> writer_;
  std::optional<FillStatePool> pool_;
  ProvenanceRecorder summary_;
};

// RNTuple writer for full simulation output (MC + G4 hits)
class SimRNTupleWriter {
 public:
  SimRNTupleWriter(std::string filename, bool filter_empty,
                   std::size_t cluster_mib, std::size_t n_contexts,
                   ProvenanceConfig provenance)
      : filter_empty_{filter_empty}, summary_{filename, std::move(provenance)} {
    auto model = RNTupleModel::CreateBare();
    model->MakeField<std::uint64_t>("event_number");
    model->MakeField<SHiP::EventHeader>("event_header");
    model->MakeField<std::vector<SHiP::MCParticle>>("mc_particles");
    model->MakeField<std::vector<SHiP::SimHit>>("sim_hits");
    model->MakeField<std::vector<SHiP::SimParticle>>("sim_particles");
    // Replay record of a record_particles scoring plane; empty otherwise.
    model->MakeField<std::vector<SHiP::MCParticle>>("plane_particles");
    writer_ = RNTupleParallelWriter::Recreate(
        std::move(model), "events", filename, make_write_options(cluster_mib));
    pool_.emplace(*writer_, n_contexts, [](FillState& state) {
      state.event_number = state.entry->GetToken("event_number");
      state.event_header = state.entry->GetToken("event_header");
      state.mc_particles = state.entry->GetToken("mc_particles");
      state.sim_hits = state.entry->GetToken("sim_hits");
      state.sim_particles = state.entry->GetToken("sim_particles");
      state.plane_particles = state.entry->GetToken("plane_particles");
    });
    spdlog::info(
        "sim_output_module: writing '{}' with {} fill context(s), "
        "{} MiB cluster target",
        filename, n_contexts, cluster_mib);
  }

  ~SimRNTupleWriter() { finish_file(pool_, writer_, summary_); }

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
    auto const lease = pool_->acquire();
    auto& state = *lease;
    // Bind inputs directly for the duration of Fill (read-only), avoiding a
    // full copy of each vector every event.
    state.entry->BindRawPtr(state.event_number, &event_number);
    state.entry->BindRawPtr(state.event_header,
                            const_cast<SHiP::EventHeader*>(&header));
    state.entry->BindRawPtr(
        state.mc_particles,
        const_cast<std::vector<SHiP::MCParticle>*>(&*particles));
    state.entry->BindRawPtr(
        state.sim_hits, const_cast<std::vector<SHiP::SimHit>*>(&result.hits));
    state.entry->BindRawPtr(
        state.sim_particles,
        const_cast<std::vector<SHiP::SimParticle>*>(&result.particles));

    state.entry->BindRawPtr(
        state.plane_particles,
        const_cast<std::vector<SHiP::MCParticle>*>(&plane_particles));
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
  // The pool (holding all fill contexts) must be destroyed before the dataset
  // is committed ("all fill contexts must be destroyed before CommitDataset()
  // is called"); the destructor resets it first, then commits explicitly.
  std::unique_ptr<RNTupleParallelWriter> writer_;
  std::optional<FillStatePool> pool_;
  ProvenanceRecorder summary_;
};

// Validation histograms for MC particles (thread-safe via per-thread
// RHistFillContext atomic fillers)
class MCHistogrammer {
 public:
  explicit MCHistogrammer(std::string filename)
      : filename_{std::move(filename)},
        h_multiplicity_{make_hist(200, -0.5, 199.5)},
        h_momentum_{make_hist(200, 0., 500.)},
        // Range reaches ±2212 so protons/neutrons and hyperons land in real
        // bins rather than overflow; nuclei (10-digit codes) still overflow.
        h_pdg_{make_hist(5000, -2500.5, 2499.5)},
        f_multiplicity_{h_multiplicity_},
        f_momentum_{h_momentum_},
        f_pdg_{h_pdg_} {}

  void observe(std::vector<SHiP::MCParticle> const& particles) {
    auto& ctxs = fill_contexts_.local();
    if (!ctxs.multiplicity) {
      ctxs.multiplicity = f_multiplicity_.CreateFillContext();
      ctxs.momentum = f_momentum_.CreateFillContext();
      ctxs.pdg = f_pdg_.CreateFillContext();
    }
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
      ctxs.momentum->Fill(pmag);
      ctxs.pdg->Fill(static_cast<double>(p.pdg_code));
    }
    ctxs.multiplicity->Fill(static_cast<double>(multiplicity));
  }

  ~MCHistogrammer() {
    // Destroy per-thread fill contexts so their stats flush back into the
    // histograms before we read them, and so the concurrent fillers see no
    // live contexts at their own destruction (which would std::terminate).
    fill_contexts_.clear();
    try {
      auto file = RFile::Recreate(filename_);
      auto const put = [&](char const* name, char const* title,
                           HistD const& h) {
        auto th1 = ROOT::Experimental::Hist::ConvertToTH1D(h);
        th1->SetNameTitle(name, title);
        file->Put(name, *th1);
      };
      put("h_mc_multiplicity", "MC particles per event;N;Events",
          *h_multiplicity_);
      put("h_mc_momentum", "MC particle |p|;|p| [GeV/c];Entries", *h_momentum_);
      put("h_mc_pdg", "MC particle PDG code;PDG;Entries", *h_pdg_);
    } catch (std::exception const& e) {
      // RException, filesystem errors etc. — must not escape the destructor.
      try {
        spdlog::error(
            "sim_output_module: failed to write validation histograms to "
            "'{}': {}",
            filename_, e.what());
      } catch (...) {
      }
    }
  }

 private:
  struct FillContexts {
    std::shared_ptr<ContextD> multiplicity;
    std::shared_ptr<ContextD> momentum;
    std::shared_ptr<ContextD> pdg;
  };

  std::string filename_;
  std::shared_ptr<HistD> h_multiplicity_, h_momentum_, h_pdg_;
  FillerD f_multiplicity_, f_momentum_, f_pdg_;
  tbb::enumerable_thread_specific<FillContexts> fill_contexts_;
};

// Validation histograms for full simulation (thread-safe via per-thread
// RHistFillContext atomic fillers). Scoring-plane hits fill their own
// h_plane_hit_* histograms and are left out of the h_hit_* ones, which describe
// the detector's hits: plane hits carry detector id 100 and no energy deposit.
class SimHistogrammer {
 public:
  explicit SimHistogrammer(std::string filename)
      : filename_{std::move(filename)},
        h_mc_multiplicity_{make_hist(200, -0.5, 199.5)},
        h_mc_momentum_{make_hist(200, 0., 500.)},
        h_hit_multiplicity_{make_hist(1000, -0.5, 999.5)},
        h_hit_edep_{make_hist(200, 0., 1.0)},
        h_hit_z_{make_hist(200, -1000., 12000.)},
        h_hit_detector_{make_hist(100, -0.5, 99.5)},
        h_hit_momentum_{make_hist(200, 0., 500.)},
        h_plane_hit_multiplicity_{make_hist(1000, -0.5, 999.5)},
        h_plane_hit_id_{make_hist(1000, -0.5, 999.5)},
        h_plane_hit_momentum_{make_hist(200, 0., 500.)},
        h_plane_hit_pdg_{make_hist(12001, -kIonPdgBin - 0.5, kIonPdgBin + 0.5)},
        h_particle_multiplicity_{make_hist(1000, -0.5, 999.5)},
        f_mc_multiplicity_{h_mc_multiplicity_},
        f_mc_momentum_{h_mc_momentum_},
        f_hit_multiplicity_{h_hit_multiplicity_},
        f_hit_edep_{h_hit_edep_},
        f_hit_z_{h_hit_z_},
        f_hit_detector_{h_hit_detector_},
        f_hit_momentum_{h_hit_momentum_},
        f_plane_hit_multiplicity_{h_plane_hit_multiplicity_},
        f_plane_hit_id_{h_plane_hit_id_},
        f_plane_hit_momentum_{h_plane_hit_momentum_},
        f_plane_hit_pdg_{h_plane_hit_pdg_},
        f_particle_multiplicity_{h_particle_multiplicity_} {}

  void observe(std::vector<SHiP::MCParticle> const& particles,
               SHiP::SimResult const& result) {
    auto& ctxs = fill_contexts_.local();
    if (!ctxs.mc_multiplicity) {
      ctxs.mc_multiplicity = f_mc_multiplicity_.CreateFillContext();
      ctxs.mc_momentum = f_mc_momentum_.CreateFillContext();
      ctxs.hit_multiplicity = f_hit_multiplicity_.CreateFillContext();
      ctxs.hit_edep = f_hit_edep_.CreateFillContext();
      ctxs.hit_z = f_hit_z_.CreateFillContext();
      ctxs.hit_detector = f_hit_detector_.CreateFillContext();
      ctxs.hit_momentum = f_hit_momentum_.CreateFillContext();
      ctxs.plane_hit_multiplicity =
          f_plane_hit_multiplicity_.CreateFillContext();
      ctxs.plane_hit_id = f_plane_hit_id_.CreateFillContext();
      ctxs.plane_hit_momentum = f_plane_hit_momentum_.CreateFillContext();
      ctxs.plane_hit_pdg = f_plane_hit_pdg_.CreateFillContext();
      ctxs.particle_multiplicity = f_particle_multiplicity_.CreateFillContext();
    }
    // Final-state entries only, for the reason given in MCHistogrammer.
    std::size_t mc_multiplicity = 0;
    for (auto const& p : particles) {
      if (!SHiP::aegir::hepmc::is_final_state(p.status)) {
        continue;
      }
      ++mc_multiplicity;
      double const pmag = SHiP::aegir::magnitude(p.momentum);
      ctxs.mc_momentum->Fill(pmag);
    }
    ctxs.mc_multiplicity->Fill(static_cast<double>(mc_multiplicity));
    std::size_t plane_hits = 0;
    for (auto const& hit : result.hits) {
      if (hit.detector_id == SHiP::aegir::g4::kScoringPlaneDetectorId) {
        ++plane_hits;
        ctxs.plane_hit_id->Fill(static_cast<double>(hit.geometry_node_id));
        ctxs.plane_hit_momentum->Fill(SHiP::aegir::magnitude(hit.momentum));
        ctxs.plane_hit_pdg->Fill(pdg_bin(hit.pdg_code));
        continue;
      }
      ctxs.hit_edep->Fill(hit.energy_deposit);
      ctxs.hit_z->Fill(hit.position[2]);
      ctxs.hit_detector->Fill(static_cast<double>(hit.detector_id));
      ctxs.hit_momentum->Fill(SHiP::aegir::magnitude(hit.momentum));
    }
    ctxs.hit_multiplicity->Fill(
        static_cast<double>(result.hits.size() - plane_hits));
    ctxs.plane_hit_multiplicity->Fill(static_cast<double>(plane_hits));
    ctxs.particle_multiplicity->Fill(
        static_cast<double>(result.particles.size()));
  }

  ~SimHistogrammer() {
    fill_contexts_.clear();
    try {
      auto file = RFile::Recreate(filename_);
      auto const put = [&](char const* name, char const* title,
                           HistD const& h) {
        auto th1 = ROOT::Experimental::Hist::ConvertToTH1D(h);
        th1->SetNameTitle(name, title);
        file->Put(name, *th1);
      };
      put("h_mc_multiplicity", "MC particles per event;N;Events",
          *h_mc_multiplicity_);
      put("h_mc_momentum", "MC particle |p|;|p| [GeV/c];Entries",
          *h_mc_momentum_);
      put("h_hit_multiplicity",
          "Sim hits per event (without scoring planes);N;Events",
          *h_hit_multiplicity_);
      put("h_hit_edep", "Hit energy deposit;E_{dep} [GeV];Entries",
          *h_hit_edep_);
      put("h_hit_z", "Hit z position;z [mm];Entries", *h_hit_z_);
      put("h_hit_detector", "Hit detector ID;Detector ID;Entries",
          *h_hit_detector_);
      put("h_hit_momentum", "Hit |p|;|p| [GeV/c];Entries", *h_hit_momentum_);
      put("h_plane_hit_multiplicity", "Scoring-plane hits per event;N;Events",
          *h_plane_hit_multiplicity_);
      put("h_plane_hit_id", "Scoring-plane hit plane id;Plane id;Entries",
          *h_plane_hit_id_);
      put("h_plane_hit_momentum", "Scoring-plane hit |p|;|p| [GeV/c];Entries",
          *h_plane_hit_momentum_);
      put("h_plane_hit_pdg", "Scoring-plane hit PDG code;PDG;Entries",
          *h_plane_hit_pdg_);
      put("h_particle_multiplicity", "Sim particles per event;N;Events",
          *h_particle_multiplicity_);
    } catch (std::exception const& e) {
      try {
        spdlog::error(
            "sim_output_module: failed to write validation histograms to "
            "'{}': {}",
            filename_, e.what());
      } catch (...) {
      }
    }
  }

 private:
  struct FillContexts {
    std::shared_ptr<ContextD> mc_multiplicity;
    std::shared_ptr<ContextD> mc_momentum;
    std::shared_ptr<ContextD> hit_multiplicity;
    std::shared_ptr<ContextD> hit_edep;
    std::shared_ptr<ContextD> hit_z;
    std::shared_ptr<ContextD> hit_detector;
    std::shared_ptr<ContextD> hit_momentum;
    std::shared_ptr<ContextD> plane_hit_multiplicity;
    std::shared_ptr<ContextD> plane_hit_id;
    std::shared_ptr<ContextD> plane_hit_momentum;
    std::shared_ptr<ContextD> plane_hit_pdg;
    std::shared_ptr<ContextD> particle_multiplicity;
  };

  std::string filename_;
  std::shared_ptr<HistD> h_mc_multiplicity_, h_mc_momentum_;
  std::shared_ptr<HistD> h_hit_multiplicity_, h_hit_edep_, h_hit_z_,
      h_hit_detector_, h_hit_momentum_;
  std::shared_ptr<HistD> h_plane_hit_multiplicity_, h_plane_hit_id_,
      h_plane_hit_momentum_, h_plane_hit_pdg_;
  std::shared_ptr<HistD> h_particle_multiplicity_;
  FillerD f_mc_multiplicity_, f_mc_momentum_;
  FillerD f_hit_multiplicity_, f_hit_edep_, f_hit_z_, f_hit_detector_,
      f_hit_momentum_;
  FillerD f_plane_hit_multiplicity_, f_plane_hit_id_, f_plane_hit_momentum_,
      f_plane_hit_pdg_;
  FillerD f_particle_multiplicity_;
  tbb::enumerable_thread_specific<FillContexts> fill_contexts_;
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
        .input_family(product_selector{.creator = "mc_particles"_id,
                                       .layer = "event"_id});
  } else if (mode == "noop_full") {
    auto const noop = m.make<SimNoop>();
    noop.observe("noop", &SimNoop::observe, concurrency::unlimited)
        .input_family(
            product_selector{.creator = "mc_particles"_id, .layer = "event"_id},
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
            product_selector{.creator = "mc_particles"_id, .layer = "event"_id},
            product_selector{.creator = "event_header"_id,
                             .layer = "event"_id});

    auto const histogrammer = m.make<MCHistogrammer>(histo_file);
    histogrammer
        .observe("validate", &MCHistogrammer::observe, concurrency::unlimited)
        .input_family(product_selector{.creator = "mc_particles"_id,
                                       .layer = "event"_id});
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
            product_selector{.creator = "mc_particles"_id, .layer = "event"_id},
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
            product_selector{.creator = "mc_particles"_id, .layer = "event"_id},
            product_selector{.creator = "geant4"_id,
                             .layer = "event"_id,
                             .suffix = "sim_result"_id});
  }
}
