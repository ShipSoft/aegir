// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// ttree_entries.cpp — Phlex driver plugin
//
// Runs one event per entry of a ROOT TTree, so a job reading a GENIE
// rootracker file with genie_reader_source does not need its event count up
// front. Configure it with the same file, tree and first entry as the source
// block (lib.genie_input does this):
//
//   driver: {
//     cpp: 'ttree_entries',
//     file: 'genie_events.rootracker.root',
//     tree: 'gRooTracker',  // default
//     skip: 0,              // first entry to read (default 0)
//     events: 1000,         // optional: read at most this many
//   }
//
// See entry_driver.hpp for how `skip` and `events` select the entries.

#include <TFile.h>
#include <TTree.h>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>

#include "entry_driver.hpp"
#include "phlex/driver.hpp"

PHLEX_REGISTER_DRIVER(d, config) {
  auto const file = config.get<std::string>("file");
  auto const tree_name =
      config.get<std::string>("tree", std::string{"gRooTracker"});

  std::unique_ptr<TFile> const input{TFile::Open(file.c_str(), "READ")};
  if (!input || input->IsZombie()) {
    throw std::runtime_error("ttree_entries: cannot open '" + file + "'");
  }
  // Get<TTree> leaves the tree owned by the file, which deletes it on close.
  auto const* tree = input->Get<TTree>(tree_name.c_str());
  if (tree == nullptr) {
    throw std::runtime_error("ttree_entries: no TTree '" + tree_name +
                             "' in '" + file + "'");
  }
  auto const entries = static_cast<std::int64_t>(tree->GetEntries());
  return SHiP::aegir::entry_driver(d, config, "ttree_entries", file, entries);
}
