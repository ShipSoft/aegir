// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// rntuple_entries.cpp — Phlex driver plugin
//
// Runs one event per entry of a ROOT RNTuple, so a job reading a file with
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
// See entry_driver.hpp for how `skip` and `events` select the entries.

#include <ROOT/RNTupleReader.hxx>
#include <cstdint>
#include <string>

#include "entry_driver.hpp"
#include "phlex/driver.hpp"

PHLEX_REGISTER_DRIVER(d, config) {
  auto const input_file = config.get<std::string>("input_file");
  auto const ntuple = config.get<std::string>("ntuple", std::string{"events"});
  auto const entries = static_cast<std::int64_t>(
      ROOT::RNTupleReader::Open(ntuple, input_file)->GetNEntries());
  return SHiP::aegir::entry_driver(d, config, "rntuple_entries", input_file,
                                   entries);
}
