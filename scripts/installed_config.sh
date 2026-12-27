#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# Installs aegir from build directory $1 into a scratch prefix and builds a
# small generator project against it the way out-of-tree sources such as
# aegir-genie do: find_package(aegir), link aegir::source_helper and include
# <aegir/mc_particle_source.hpp>. Catches an installed aegirConfig.cmake that
# asks for dependency versions aegir itself no longer builds against.
# $2 is the C++ compiler and $3 the CMake generator of the aegir build.
set -euo pipefail

build=$1
compiler=$2
generator=$3
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

cmake --install "$build" --prefix "$workdir/prefix" >/dev/null

mkdir "$workdir/consumer"
cat >"$workdir/consumer/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.21)
project(consumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(aegir CONFIG REQUIRED)
add_library(consumer OBJECT consumer.cpp)
target_link_libraries(consumer PRIVATE aegir::source_helper)
CMAKE
cat >"$workdir/consumer/consumer.cpp" <<'CPP'
#include <aegir/mc_particle_source.hpp>
CPP

cmake -S "$workdir/consumer" -B "$workdir/consumer/build" -G "$generator" \
  -DCMAKE_CXX_COMPILER="$compiler" \
  -DCMAKE_PREFIX_PATH="$workdir/prefix;${CONDA_PREFIX:-}" >/dev/null
cmake --build "$workdir/consumer/build" >/dev/null
echo "installed config: a project builds against the installed aegir"
