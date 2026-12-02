// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// pythia8_benchmark.cpp — Standalone Pythia8 benchmark
//
// Benchmarks Pythia8 event generation and particle extraction without any
// Phlex dependency.  Compares serial Pythia and (optionally) PythiaParallel.

#include <Pythia8/Pythia.h>
#include <Pythia8/PythiaParallel.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "pythia_common.hpp"

// Local MCParticle struct matching data_products.hpp layout, so the benchmark
// stays free of the SHiP data-model dependency while sharing the extraction
// logic via SHiP::aegir::extract_particles<MCParticle>.
namespace {

struct MCParticle {
  std::int32_t pdg_code{0};
  std::array<double, 3> vertex{0, 0, 0};
  std::array<double, 3> momentum{0, 0, 0};
  double energy{0};
  double time{0};
  std::int32_t mother_id{-1};
  std::vector<std::int32_t> mothers;
  std::int32_t status{1};
};

struct Stats {
  double mean;
  double stddev;
  double min;
  double max;
  double total;
  int count;
};

Stats compute_stats(std::vector<double> const& times) {
  Stats s{};
  s.count = static_cast<int>(times.size());
  if (s.count == 0) {
    return s;
  }

  s.total = std::accumulate(times.begin(), times.end(), 0.0);
  s.mean = s.total / s.count;
  s.min = *std::ranges::min_element(times);
  s.max = *std::ranges::max_element(times);

  double sq_sum = 0.0;
  for (auto const t : times) {
    sq_sum += (t - s.mean) * (t - s.mean);
  }
  s.stddev = std::sqrt(sq_sum / s.count);

  return s;
}

void print_stats(char const* label, Stats const& s,
                 std::optional<std::size_t> particles = std::nullopt) {
  std::cout << label << ":\n"
            << "  events:     " << s.count << "\n";
  if (particles.has_value()) {
    std::cout << "  particles:  " << *particles << "\n";
  }
  std::cout << "  total:      " << s.total << " ms\n"
            << "  mean:       " << s.mean << " ms/event\n"
            << "  stddev:     " << s.stddev << " ms\n"
            << "  min:        " << s.min << " ms\n"
            << "  max:        " << s.max << " ms\n"
            << "  throughput: "
            << (s.total > 0 ? s.count / (s.total / 1000.0) : 0)
            << " events/s\n\n";
}

// Configure beam, physics processes, and (for FairShip mode) long-lived
// particle stability. Must be called BEFORE pythia.init() so PythiaParallel
// propagates the modified particleData to all worker instances during init().
template <typename T>
void configure_pythia(T& pythia, double beam_energy, std::string const& process,
                      bool fairship) {
  SHiP::aegir::configure_beams(
      pythia, 2212, 2212, beam_energy * SHiP::units::GeV, "pythia8_benchmark");
  SHiP::aegir::read_pythia_string(pythia, "Print:quiet = on",
                                  "pythia8_benchmark");

  if (fairship) {
    SHiP::aegir::configure_fairship_processes(pythia, "pythia8_benchmark");
    SHiP::aegir::stabilise_long_lived(pythia, 1.0 * SHiP::units::mm_per_c);
  } else {
    SHiP::aegir::read_pythia_string(pythia, process + " = on",
                                    "pythia8_benchmark");
  }
}

using Clock = std::chrono::steady_clock;

double elapsed_ms(Clock::time_point start, Clock::time_point end) {
  return std::chrono::duration<double, std::milli>(end - start).count();
}

struct Config {
  int events = 1000;
  int warmup = 10;
  int threads = 0;
  double beam_energy = 400.0;
  std::string process = "SoftQCD:inelastic";
  bool fairship = false;
};

void print_usage(char const* prog) {
  std::cout << "Usage: " << prog << " [options]\n"
            << "  --events N        Number of events (default: 1000)\n"
            << "  --warmup N        Warmup events (default: 10)\n"
            << "  --threads N       PythiaParallel threads; 0=serial only "
               "(default: 0)\n"
            << "  --beam-energy E   Beam energy in GeV (default: 400)\n"
            << "  --process P       Pythia process string (default: "
               "SoftQCD:inelastic)\n"
            << "  --fairship        Use FairShip-like configuration\n";
}

void validate_config(Config const& cfg) {
  if (cfg.events < 0) {
    throw std::invalid_argument("--events must be >= 0, got " +
                                std::to_string(cfg.events));
  }
  if (cfg.warmup < 0) {
    throw std::invalid_argument("--warmup must be >= 0, got " +
                                std::to_string(cfg.warmup));
  }
  if (cfg.threads < 0) {
    throw std::invalid_argument("--threads must be >= 0, got " +
                                std::to_string(cfg.threads));
  }
  if (!(cfg.beam_energy > 0.0)) {
    throw std::invalid_argument("--beam-energy must be > 0, got " +
                                std::to_string(cfg.beam_energy));
  }
}

template <typename T>
T parse_number(std::string_view opt, std::string_view val, char const* kind) {
  T out{};
  auto const [ptr, ec] =
      std::from_chars(val.data(), val.data() + val.size(), out);
  if (ec != std::errc{} || ptr != val.data() + val.size()) {
    throw std::invalid_argument(std::string("Invalid ") + kind + " for " +
                                std::string(opt) + ": '" + std::string(val) +
                                "'");
  }
  return out;
}

std::optional<Config> parse_args(int argc, char* argv[]) {
  Config cfg;
  for (int i = 1; i < argc; ++i) {
    std::string const arg = argv[i];
    if (arg == "--events" && i + 1 < argc) {
      cfg.events = parse_number<int>(arg, argv[++i], "integer");
    } else if (arg == "--warmup" && i + 1 < argc) {
      cfg.warmup = parse_number<int>(arg, argv[++i], "integer");
    } else if (arg == "--threads" && i + 1 < argc) {
      cfg.threads = parse_number<int>(arg, argv[++i], "integer");
    } else if (arg == "--beam-energy" && i + 1 < argc) {
      cfg.beam_energy = parse_number<double>(arg, argv[++i], "number");
    } else if (arg == "--process" && i + 1 < argc) {
      cfg.process = argv[++i];
      cfg.fairship = false;
    } else if (arg == "--fairship") {
      cfg.fairship = true;
    } else if (arg == "--help" || arg == "-h") {
      print_usage(argv[0]);
      return std::nullopt;
    } else {
      throw std::invalid_argument("Unknown or incomplete argument: " + arg);
    }
  }
  validate_config(cfg);
  return cfg;
}

void run_serial_generation(Config const& cfg, std::string const& xml_dir) {
  Pythia8::Pythia pythia(xml_dir, false);
  configure_pythia(pythia, cfg.beam_energy, cfg.process, cfg.fairship);
  SHiP::aegir::init_pythia(pythia, "pythia8_benchmark (serial gen)");

  for (int i = 0; i < cfg.warmup; ++i) {
    SHiP::aegir::next_event(pythia, "pythia8_benchmark (serial gen)");
  }

  std::vector<double> gen_times;
  gen_times.reserve(static_cast<std::size_t>(cfg.events));
  for (int i = 0; i < cfg.events; ++i) {
    auto const t0 = Clock::now();
    SHiP::aegir::next_event(pythia, "pythia8_benchmark (serial gen)");
    auto const t1 = Clock::now();
    gen_times.push_back(elapsed_ms(t0, t1));
  }
  print_stats("Serial: generation only", compute_stats(gen_times));
}

void run_serial_extraction(Config const& cfg, std::string const& xml_dir) {
  Pythia8::Pythia pythia(xml_dir, false);
  configure_pythia(pythia, cfg.beam_energy, cfg.process, cfg.fairship);
  SHiP::aegir::init_pythia(pythia, "pythia8_benchmark (serial extract)");

  for (int i = 0; i < cfg.warmup; ++i) {
    SHiP::aegir::next_event(pythia, "pythia8_benchmark (serial extract)");
    static_cast<void>(SHiP::aegir::extract_particles<MCParticle>(pythia.event));
  }

  std::vector<double> full_times;
  full_times.reserve(static_cast<std::size_t>(cfg.events));
  std::size_t total_particles = 0;
  for (int i = 0; i < cfg.events; ++i) {
    auto const t0 = Clock::now();
    SHiP::aegir::next_event(pythia, "pythia8_benchmark (serial extract)");
    auto const parts = SHiP::aegir::extract_particles<MCParticle>(pythia.event);
    total_particles += parts.size();
    auto const t1 = Clock::now();
    full_times.push_back(elapsed_ms(t0, t1));
  }
  print_stats("Serial: generation + extraction", compute_stats(full_times),
              total_particles);
}

void run_parallel(Config const& cfg, std::string const& xml_dir) {
  Pythia8::PythiaParallel pythia(xml_dir, false);
  configure_pythia(pythia, cfg.beam_energy, cfg.process, cfg.fairship);
  SHiP::aegir::read_pythia_string(
      pythia, "Parallelism:numThreads = " + std::to_string(cfg.threads),
      "pythia8_benchmark (parallel warmup)");
  SHiP::aegir::init_pythia(pythia, "pythia8_benchmark (parallel warmup)");

  std::atomic<int> warmup_count{0};
  pythia.run(cfg.warmup, [&](Pythia8::Pythia* p) {
    static_cast<void>(SHiP::aegir::extract_particles<MCParticle>(p->event));
    warmup_count.fetch_add(1, std::memory_order_relaxed);
  });

  // Re-initialise for clean benchmark
  Pythia8::PythiaParallel pythia2(xml_dir, false);
  configure_pythia(pythia2, cfg.beam_energy, cfg.process, cfg.fairship);
  SHiP::aegir::read_pythia_string(
      pythia2, "Parallelism:numThreads = " + std::to_string(cfg.threads),
      "pythia8_benchmark (parallel)");
  SHiP::aegir::init_pythia(pythia2, "pythia8_benchmark (parallel)");

  std::atomic<int> event_count{0};
  std::atomic<std::size_t> particle_count{0};
  auto const t0 = Clock::now();
  pythia2.run(cfg.events, [&](Pythia8::Pythia* p) {
    auto const parts = SHiP::aegir::extract_particles<MCParticle>(p->event);
    particle_count.fetch_add(parts.size(), std::memory_order_relaxed);
    event_count.fetch_add(1, std::memory_order_relaxed);
  });
  auto const t1 = Clock::now();

  int const events = event_count.load(std::memory_order_relaxed);
  std::size_t const particles = particle_count.load(std::memory_order_relaxed);
  double const total_ms = elapsed_ms(t0, t1);
  std::cout << "PythiaParallel (" << cfg.threads << " threads):\n"
            << "  events:     " << events << "\n"
            << "  particles:  " << particles << "\n"
            << "  total:      " << total_ms << " ms\n"
            << "  throughput: "
            << (total_ms > 0 ? events / (total_ms / 1000.0) : 0)
            << " events/s\n\n";
}

}  // namespace

int main(int argc, char* argv[]) {
  try {
    auto const maybe_cfg = parse_args(argc, argv);
    if (!maybe_cfg.has_value()) {
      return 0;
    }
    auto const& cfg = *maybe_cfg;
    auto const xml_dir = SHiP::aegir::default_pythia_xml_dir();
    SHiP::aegir::validate_pythia_xml_dir(xml_dir, "pythia8_benchmark");

    std::cout << "=== Pythia8 Standalone Benchmark ===\n"
              << "Events: " << cfg.events << ", Warmup: " << cfg.warmup
              << ", Beam energy: " << cfg.beam_energy << " GeV\n"
              << "Config: " << (cfg.fairship ? "FairShip-like" : cfg.process)
              << "\n";
    if (cfg.threads > 0) {
      std::cout << "PythiaParallel threads: " << cfg.threads << "\n";
    }
    std::cout << "\n";

    run_serial_generation(cfg, xml_dir);
    run_serial_extraction(cfg, xml_dir);
    if (cfg.threads > 0) {
      run_parallel(cfg, xml_dir);
    }
    return 0;
  } catch (std::exception const& e) {
    std::cerr << "Error: " << e.what() << "\n";
    return 1;
  }
}
