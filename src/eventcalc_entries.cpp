// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// eventcalc_entries.cpp — Phlex driver plugin
//
// Runs one event per decay in an EventCalc-SHiP .dat record, so a job reading
// it with eventcalc_source does not need its event count up front. The decays
// are counted by parsing the file with the same reader eventcalc_source uses,
// so the two always agree on what is a decay. A file with no decay rows
// stops the job, as it does eventcalc_source, rather than running no events:
// it is most likely not an EventCalc record. Configure it with the same file
// and first entry as the source block (lib.eventcalc_input does this):
//
//   driver: {
//     cpp: 'eventcalc_entries',
//     file: 'HNL_1.0_0.1_data.dat',
//     skip: 0,       // first decay to read (default 0)
//     events: 1000,  // optional: read at most this many
//   }
//
// See entry_driver.hpp for how `skip` and `events` select the entries.

#include <cstdint>
#include <string>

#include "entry_driver.hpp"
#include "eventcalc_reader.hpp"
#include "phlex/driver.hpp"

PHLEX_REGISTER_DRIVER(d, config) {
  auto const file = config.get<std::string>("file");
  auto const entries =
      static_cast<std::int64_t>(SHiP::aegir::eventcalc::Reader{file}.size());
  return SHiP::aegir::entry_driver(d, config, "eventcalc_entries", file,
                                   entries);
}
