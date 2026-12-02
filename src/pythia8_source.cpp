// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// pythia8_source.cpp — Phlex provider plugin for Pythia8 event generation
//
// Provides MCParticle vectors from Pythia8 in 400 GeV fixed-target mode.
// Supports both single-threaded (serial Pythia) and multi-threaded
// (PythiaParallel) operation, selected via config.

#include <Pythia8/Pythia.h>
#include <Pythia8/PythiaParallel.h>

#include <SHiP/MCParticle.hpp>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "expected_util.hpp"
#include "mc_particle_source.hpp"
#include "pythia_common.hpp"
#include "pythia_philox_engine.hpp"
#include "seed_config.hpp"
#include "units/config_units.hpp"

namespace {

// ============================================================================
// Single-threaded Pythia8 source
// ============================================================================

class Pythia8Source {
 public:
  Pythia8Source(std::string const& xml_dir, SHiP::Energy beam_energy,
                std::string const& process, SHiP::aegir::record_mode record,
                std::uint32_t seed)
      : seed_{seed}, record_{record} {
    SHiP::aegir::validate_pythia_xml_dir(xml_dir, "Pythia8Source");
    pythia_ = std::make_unique<Pythia8::Pythia>(xml_dir, false);
    // Philox engine re-keyed to the event number before every event, so the
    // events do not depend on the order they are processed in (see
    // pythia_philox_engine.hpp). Pythia also draws while initialising.
    engine_->reset(seed, SHiP::aegir::kPythiaInitStream, 0);
    pythia_->setRndmEnginePtr(engine_);
    SHiP::aegir::configure_beams(*pythia_, 2212, 2212, beam_energy,
                                 "Pythia8Source");
    SHiP::aegir::read_pythia_string(*pythia_, process + " = on",
                                    "Pythia8Source");
    SHiP::aegir::read_pythia_string(*pythia_, "Print:quiet = on",
                                    "Pythia8Source");
    SHiP::aegir::init_pythia(*pythia_, "Pythia8Source");
  }

  std::vector<SHiP::MCParticle> generate(phlex::data_cell_index const& id) {
    engine_->reset(seed_, SHiP::aegir::kPythiaEventStream,
                   static_cast<std::uint32_t>(id.number()));
    SHiP::aegir::next_event(*pythia_, "Pythia8Source");
    return SHiP::aegir::extract_particles<SHiP::MCParticle>(
        pythia_->event, SHiP::Length::zero(), record_);
  }

 private:
  std::uint32_t seed_;
  std::shared_ptr<SHiP::aegir::PhiloxRndmEngine> engine_ =
      std::make_shared<SHiP::aegir::PhiloxRndmEngine>();
  std::unique_ptr<Pythia8::Pythia> pythia_;
  SHiP::aegir::record_mode record_;
};

// ============================================================================
// Multi-threaded Pythia8 source (PythiaParallel on dedicated thread)
// ============================================================================

class Pythia8MTSource {
 public:
  Pythia8MTSource(std::string const& xml_dir, SHiP::Energy beam_energy,
                  std::string const& process, SHiP::aegir::record_mode record,
                  int num_threads, long num_events, std::size_t max_queue_size,
                  std::uint32_t seed)
      : max_queue_size_{max_queue_size} {
    pythia_thread_ = std::jthread([=, this] {
      // Ensure done_ is always signalled when the thread exits,
      // whether by normal completion or exception.
      struct DoneGuard {
        Pythia8MTSource& self;
        ~DoneGuard() {
          std::scoped_lock const lock{self.mutex_};
          self.done_ = true;
          self.cv_pop_.notify_all();
          self.cv_push_.notify_all();
        }
      } guard{*this};

      try {
        SHiP::aegir::validate_pythia_xml_dir(xml_dir, "Pythia8MTSource");
        Pythia8::PythiaParallel pythia(xml_dir, false);
        SHiP::aegir::configure_beams(pythia, 2212, 2212, beam_energy,
                                     "Pythia8MTSource");
        SHiP::aegir::read_pythia_string(pythia, process + " = on",
                                        "Pythia8MTSource");
        SHiP::aegir::read_pythia_string(pythia, "Print:quiet = on",
                                        "Pythia8MTSource");
        SHiP::aegir::read_pythia_string(
            pythia, "Parallelism:numThreads = " + std::to_string(num_threads),
            "Pythia8MTSource");
        // PythiaParallel seeds helper i with Random:seed + i; the headroom
        // keeps every helper inside the valid range. Per-run statistics are
        // reproducible per seed (helpers divide the events evenly by
        // default), but arrival order through the queue is not — compare
        // aggregates, not per-event content. The serial source (parallel:
        // false) is reproducible per event.
        SHiP::aegir::read_pythia_string(pythia, "Random:setSeed = on",
                                        "Pythia8MTSource");
        SHiP::aegir::read_pythia_string(
            pythia,
            "Random:seed = " +
                std::to_string(SHiP::aegir::pythia_seed(seed, num_threads)),
            "Pythia8MTSource");
        SHiP::aegir::init_pythia(pythia, "Pythia8MTSource");

        ready_promise_.set_value();

        pythia.run(num_events, [record, this](Pythia8::Pythia* p) {
          if (stopping_.load(std::memory_order_relaxed)) {
            return;
          }
          auto particles = SHiP::aegir::extract_particles<SHiP::MCParticle>(
              p->event, SHiP::Length::zero(), record);
          push(std::move(particles));
        });
      } catch (...) {
        auto ex = std::current_exception();
        {
          std::scoped_lock const lock{mutex_};
          worker_exception_ = ex;
        }
        // If init failed (before set_value) this reports it to the
        // constructor via ready_future_.get(); if run() failed (after
        // set_value) the promise is already satisfied and set_exception throws
        // future_error, which we ignore — pop() surfaces the stored exception
        // instead of exhaustion.
        try {
          ready_promise_.set_exception(ex);
        } catch (std::future_error const&) {
        }
      }
    });

    ready_future_.get();
  }

  Pythia8MTSource(Pythia8MTSource const&) = delete;
  Pythia8MTSource& operator=(Pythia8MTSource const&) = delete;
  Pythia8MTSource(Pythia8MTSource&&) = delete;
  Pythia8MTSource& operator=(Pythia8MTSource&&) = delete;

  ~Pythia8MTSource() {
    stopping_.store(true, std::memory_order_relaxed);
    {
      std::scoped_lock const lock{mutex_};
      done_ = true;
      cv_push_.notify_all();
      cv_pop_.notify_all();
    }
    if (pythia_thread_.joinable()) {
      pythia_thread_.join();
    }
  }

  std::vector<SHiP::MCParticle> generate(phlex::data_cell_index const&) {
    return pop();
  }

 private:
  void push(std::vector<SHiP::MCParticle> particles) {
    std::unique_lock lock{mutex_};
    cv_push_.wait(lock,
                  [this] { return queue_.size() < max_queue_size_ || done_; });
    if (done_) {
      return;
    }
    queue_.push(std::move(particles));
    cv_pop_.notify_one();
  }

  std::vector<SHiP::MCParticle> pop() {
    std::unique_lock lock{mutex_};
    cv_pop_.wait(lock, [this] { return !queue_.empty() || done_; });
    if (queue_.empty()) {
      // A failure inside the worker (init or pythia.run) is reported here so it
      // is not misattributed to exhaustion.
      if (worker_exception_) {
        std::rethrow_exception(worker_exception_);
      }
      // Exhaustion is a hard error rather than a silently-empty event: it means
      // the driver requested more events than the source's num_events. Failing
      // loudly stops empty entries being written to the output.
      throw std::runtime_error(
          "Pythia8MTSource: generation exhausted — the workflow requested more "
          "events than the source's configured num_events. Increase num_events "
          "or reduce the driver's event count.");
    }
    auto result = std::move(queue_.front());
    queue_.pop();
    cv_push_.notify_one();
    return result;
  }

  std::size_t max_queue_size_;
  std::mutex mutex_;
  std::condition_variable cv_push_;
  std::condition_variable cv_pop_;
  std::queue<std::vector<SHiP::MCParticle>> queue_;
  bool done_ = false;
  // Hint checked in the PythiaParallel callback to skip extract_particles()
  // during drain on teardown. PythiaParallel has no cancel API, so num_events
  // still runs to completion before the worker thread exits.
  std::atomic<bool> stopping_{false};
  // Set by the worker thread if init or generation throws; rethrown by pop() so
  // a real failure is not masked as generation exhaustion. Guarded by mutex_.
  std::exception_ptr worker_exception_;
  std::promise<void> ready_promise_;
  std::future<void> ready_future_{ready_promise_.get_future()};
  // Must be the last member: std::jthread joins on destruction, so a throw
  // from ready_future_.get() in the constructor joins the worker thread before
  // ready_promise_ and the sync primitives are destroyed.
  std::jthread pythia_thread_;
};

}  // namespace

PHLEX_REGISTER_PROVIDERS(s, config) {
  using namespace phlex;

  auto const xml_dir =
      config.get<std::string>("xml_dir", SHiP::aegir::default_pythia_xml_dir());
  auto const beam_energy = SHiP::aegir::get_quantity(config, "beam_energy",
                                                     400.0 * SHiP::units::GeV);
  auto const process =
      config.get<std::string>("process", std::string{"SoftQCD:inelastic"});
  auto const parallel = config.get<bool>("parallel", false);
  auto const record = SHiP::aegir::value_or_throw(
      SHiP::aegir::parse_record_mode(
          config.get<std::string>("record", std::string{"final_state"})),
      "pythia8");
  auto seed = SHiP::aegir::resolve_seed(config, "pythia8");

  if (!parallel) {
    auto const source = std::make_shared<Pythia8Source>(xml_dir, beam_energy,
                                                        process, record, seed);
    SHiP::aegir::provide_mc_particles(
        s, [source](data_cell_index const& id) { return source->generate(id); },
        concurrency::serial);
  } else {
    auto const num_threads = config.get<int>("num_threads", 4);
    auto const num_events = config.get<long>("num_events", 100);
    auto const queue_size = config.get<int>("queue_size", 32);
    if (num_threads < 1) {
      throw std::invalid_argument(
          "pythia8_source: num_threads must be >= 1 (0/auto is not supported "
          "because of seed headroom), got " +
          std::to_string(num_threads));
    }
    if (num_events < 0) {
      throw std::invalid_argument(
          "pythia8_source: num_events must be >= 0, got " +
          std::to_string(num_events));
    }
    if (queue_size < 1) {
      throw std::invalid_argument(
          "pythia8_source: queue_size must be >= 1, got " +
          std::to_string(queue_size));
    }

    auto const source = std::make_shared<Pythia8MTSource>(
        xml_dir, beam_energy, process, record, num_threads, num_events,
        static_cast<std::size_t>(queue_size), seed);
    SHiP::aegir::provide_mc_particles(
        s, [source](data_cell_index const& id) { return source->generate(id); },
        concurrency::serial);
  }
}
