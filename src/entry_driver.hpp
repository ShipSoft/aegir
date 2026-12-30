// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// entry_driver.hpp — shared body of the drivers that run one event per entry
// of an input file (rntuple_entries, ttree_entries, eventcalc_entries).
//
// Each driver counts the entries of its kind of file and hands the count to
// entry_driver, which runs the entries from `skip` to the end of the file, or
// `events` of them if that is fewer. A larger `events` runs what is left, with
// a warning, so a batch job splitting a file into chunks gets a shorter last
// chunk instead of empty events. Events are numbered from 0, as with
// generate_layers; the source adds `skip` (its `first_entry`) to find the
// entry.
//
// An empty RNTuple or TTree runs no events, with a warning: an earlier stage
// that drops empty events can write one. A `skip` past the end of a file that
// has entries is an error. An EventCalc file never gets here empty, since
// eventcalc_entries counts with eventcalc::Reader, which rejects a file with
// no decay rows: such a file is most likely not an EventCalc record at all,
// and no aegir stage writes one.
//
// Configuration keys read here: `skip` (default 0) and `events` (optional).

#pragma once

#include <spdlog/spdlog.h>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

#include "phlex/driver.hpp"

namespace SHiP::aegir {

// Read `skip` and `events` from `config` and return how many events to run
// for a file with `entries` entries. `driver` and `file` name the driver and
// the input in messages.
[[nodiscard]] inline std::int64_t event_count(
    phlex::configuration const& config, std::string const& driver,
    std::string const& file, std::int64_t entries) {
  auto const skip = config.get<std::int64_t>("skip", 0);
  auto const cap = config.get_if_present<std::int64_t>("events");

  if (skip < 0) {
    throw std::runtime_error(driver + ": 'skip' must be non-negative, got " +
                             std::to_string(skip));
  }
  if (cap && *cap <= 0) {
    throw std::runtime_error(driver + ": 'events' must be positive, got " +
                             std::to_string(*cap));
  }
  // An empty RNTuple or TTree is a normal outcome of an earlier stage that
  // drops empty events, so it runs no events rather than failing the job.
  if (entries == 0) {
    spdlog::warn("{}: '{}' has no entries; running no events", driver, file);
    return 0;
  }
  if (skip >= entries) {
    throw std::runtime_error(driver + ": 'skip' is " + std::to_string(skip) +
                             " but '" + file + "' has only " +
                             std::to_string(entries) + " entries");
  }

  auto n = entries - skip;
  if (cap && *cap < n) {
    n = *cap;
  } else if (cap && *cap > n) {
    spdlog::warn(
        "{}: {} events requested but '{}' has only {} from entry {}; "
        "running {}",
        driver, *cap, file, n, skip, n);
  }
  spdlog::info("{}: {} events from '{}', entries {} to {}", driver, n, file,
               skip, skip + n - 1);
  return n;
}

// The driver bundle for a PHLEX_REGISTER_DRIVER plugin whose input file has
// `entries` entries.
[[nodiscard]] inline phlex::detail::driver_bundle entry_driver(
    phlex::detail::driver_proxy const& d, phlex::configuration const& config,
    std::string const& driver, std::string const& file, std::int64_t entries) {
  auto const total =
      static_cast<std::size_t>(event_count(config, driver, file, entries));
  // phlex matches the driver's parameter types exactly, so the cursor is taken
  // by value.
  return d.driver(phlex::fixed_hierarchy{{"event"}},
                  // NOLINTNEXTLINE(performance-unnecessary-value-param)
                  [total](phlex::data_cell_cursor job) {
                    for (std::size_t i = 0; i != total; ++i) {
                      job.yield_child("event", i);
                    }
                  });
}

}  // namespace SHiP::aegir
