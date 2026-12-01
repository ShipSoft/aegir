// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// root_compat.hpp — ROOT version compatibility aliases for plugins
// (used by sim_output_module; ready for reuse by other plugins)

#pragma once

#include <ROOT/RFile.hxx>
#include <ROOT/RVersion.hxx>

namespace SHiP::aegir {

// ROOT 6.42 moved RFile out of ROOT::Experimental; older releases only have
// the experimental spelling.
#if ROOT_VERSION_CODE >= ROOT_VERSION(6, 42, 0)
using ROOT::RFile;
#else
using ROOT::Experimental::RFile;
#endif

}  // namespace SHiP::aegir
