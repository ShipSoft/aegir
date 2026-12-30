# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# Shell helpers shared by the test scripts; source this file.

# Print the number of entries in the "events" RNTuple of file $1, to check how
# many events a job wrote. os._exit skips a PyROOT RNTuple teardown crash.
rntuple_entries() {
  python3 -c '
import os, sys
import ROOT
reader = ROOT.RNTupleReader.Open("events", sys.argv[1])
print(reader.GetNEntries(), flush=True)
os._exit(0)
' "$1"
}
