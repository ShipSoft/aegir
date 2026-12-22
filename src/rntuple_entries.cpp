// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// rntuple_entries.cpp — Phlex driver plugin
//
// Drives one event per entry of a ROOT RNTuple, so a job reading a file with
// file_source does not need its event count up front. Configure it with the
// same input_file, ntuple and skip as the file_source block (lib.file_input
// does this):
//
//   driver: {
//     cpp: 'rntuple_entries',
//     input_file: 'input.root',
//     ntuple: 'events',  // default
//     skip: 0,           // first entry to read (default 0)
//     events: 1000,      // optional: read at most this many
//   }
//
// The job gets the entries from `skip` to the end of the file, or `events` of
// them if fewer. A batch job splitting a file into chunks of `events` therefore
// gets a shorter last chunk instead of empty events. Events are numbered from
// 0, as with generate_layers, and file_source adds `skip` to find the entry.

#include <spdlog/spdlog.h>

#include <ROOT/RNTupleReader.hxx>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>

#include "phlex/driver.hpp"

PHLEX_REGISTER_DRIVER(d, config) {
  using phlex::data_cell_cursor;
  using phlex::fixed_hierarchy;

  auto const input_file = config.get<std::string>("input_file");
  auto const ntuple = config.get<std::string>("ntuple", std::string{"events"});
  auto const skip = config.get<std::int64_t>("skip", 0);
  auto const cap = config.get_if_present<std::int64_t>("events");

  if (skip < 0) {
    throw std::runtime_error(
        "rntuple_entries: 'skip' must be non-negative, got " +
        std::to_string(skip));
  }
  if (cap && *cap <= 0) {
    throw std::runtime_error(
        "rntuple_entries: 'events' must be positive, got " +
        std::to_string(*cap));
  }

  auto const entries = static_cast<std::int64_t>(
      ROOT::RNTupleReader::Open(ntuple, input_file)->GetNEntries());
  if (skip >= entries) {
    throw std::runtime_error(
        "rntuple_entries: 'skip' is " + std::to_string(skip) + " but '" +
        input_file + "' has only " + std::to_string(entries) + " entries");
  }

  auto n = entries - skip;
  if (cap && *cap < n) {
    n = *cap;
  } else if (cap && *cap > n) {
    spdlog::warn(
        "rntuple_entries: {} events requested but '{}' has only {} from entry "
        "{}; running {}",
        *cap, input_file, n, skip, n);
  }
  spdlog::info("rntuple_entries: {} events from '{}', entries {} to {}", n,
               input_file, skip, skip + n - 1);

  auto const total = static_cast<std::size_t>(n);
  // phlex matches the driver's parameter types exactly, so the cursor is taken
  // by value.
  return d.driver(fixed_hierarchy{{"event"}},
                  // NOLINTNEXTLINE(performance-unnecessary-value-param)
                  [total](data_cell_cursor job) {
                    for (std::size_t i = 0; i != total; ++i) {
                      job.yield_child("event", i);
                    }
                  });
}
