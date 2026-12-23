#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

# Generator configuration validation: invalid settings for pythia8_source,
# fixed_target_source, particle_gun_source, and pythia8_benchmark must fail
# cleanly with a descriptive error rather than silently misbehaving or aborting.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
repo_root=$(cd "$here/.." && pwd)
bench=${1:-"$repo_root/${AEGIR_BUILD_DIR:-build}/pythia8_benchmark"}
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

expect_phlex_fail() { # label expected_pattern source_jsonnet
  local label=$1
  local pattern=$2
  local source_cfg=$3
  local cfg="$workdir/${label}.jsonnet"

  cat >"$cfg" <<EOF
{
  stage: 'simulation',
  driver: {
    cpp: 'generate_layers',
    layers: { event: { total: 1 } },
  },
  sources: {
    gen: ${source_cfg},
  },
  modules: {
    output: {
      cpp: 'sim_output_module',
      mode: 'noop',
    },
  },
}
EOF

  local out rc
  out=$(phlex -c <(jsonnet "$cfg") 2>&1) && rc=0 || rc=$?
  if ((rc == 0)); then
    echo "FAIL [$label]: expected failure matching '$pattern', but phlex succeeded" >&2
    echo "$out" >&2
    exit 1
  fi
  # A status above 128 is a signal, e.g. SIGABRT from an uncaught exception,
  # whose what() would otherwise match the pattern.
  if ((rc > 128)); then
    echo "FAIL [$label]: phlex was killed by signal $((rc - 128)), expected a clean failure" >&2
    echo "$out" >&2
    exit 1
  fi
  if ! grep -qF -- "$pattern" <<<"$out"; then
    echo "FAIL [$label]: phlex failed without expected message '$pattern'" >&2
    echo "$out" >&2
    exit 1
  fi
}

expect_bench_fail() { # label expected_pattern args...
  local label=$1
  local pattern=$2
  shift 2
  local out rc
  out=$("$bench" "$@" 2>&1) && rc=0 || rc=$?
  if ((rc == 0)); then
    echo "FAIL [$label]: expected failure matching '$pattern', but benchmark succeeded" >&2
    echo "$out" >&2
    exit 1
  fi
  # A status above 128 is a signal, e.g. SIGABRT from an uncaught exception,
  # whose what() would otherwise match the pattern.
  if ((rc > 128)); then
    echo "FAIL [$label]: benchmark was killed by signal $((rc - 128)), expected a clean failure" >&2
    echo "$out" >&2
    exit 1
  fi
  if ! grep -qF -- "$pattern" <<<"$out"; then
    echo "FAIL [$label]: benchmark failed without expected message '$pattern'" >&2
    echo "$out" >&2
    exit 1
  fi
}

# pythia8_source: bad xml_dir, unknown process (serial & parallel), and bad parallel params
expect_phlex_fail pythia8_bad_xml_dir "missing Index.xml" \
  "{ cpp: 'pythia8_source', xml_dir: '/nonexistent', parallel: false }"
expect_phlex_fail pythia8_bad_process "rejected setting" \
  "{ cpp: 'pythia8_source', process: 'NoSuchProcess:invalid', parallel: false }"
expect_phlex_fail pythia8_mt_bad_process "rejected setting" \
  "{ cpp: 'pythia8_source', process: 'NoSuchProcess:invalid', parallel: true, num_threads: 2, num_events: 2 }"
expect_phlex_fail pythia8_mt_bad_threads "seed headroom" \
  "{ cpp: 'pythia8_source', parallel: true, num_threads: 0, num_events: 2 }"
expect_phlex_fail pythia8_mt_bad_events "num_events must be >= 0" \
  "{ cpp: 'pythia8_source', parallel: true, num_threads: 2, num_events: -1 }"
expect_phlex_fail pythia8_mt_bad_queue "queue_size must be >= 1" \
  "{ cpp: 'pythia8_source', parallel: true, num_threads: 2, num_events: 2, queue_size: 0 }"

# fixed_target_source: invalid xml_dir and target parameters
expect_phlex_fail ft_bad_xml_dir "missing Index.xml" \
  "{ cpp: 'fixed_target_source', xml_dir: '/nonexistent' }"
expect_phlex_fail ft_bad_target_a "target_a must be > 0" \
  "{ cpp: 'fixed_target_source', target_a: 0 }"
expect_phlex_fail ft_bad_target_z "target_z must be in" \
  "{ cpp: 'fixed_target_source', target_z: 200, target_a: 184 }"
expect_phlex_fail ft_bad_interaction_length "interaction_length must be > 0" \
  "{ cpp: 'fixed_target_source', interaction_length: 0.0 }"
expect_phlex_fail ft_bad_target_z_range "target_z_end must be >= target_z_start" \
  "{ cpp: 'fixed_target_source', target_z_start: 100.0, target_z_end: 50.0 }"

# particle_gun_source: invalid kinematic bounds
expect_phlex_fail gun_negative_p_min "p_min must be >= 0" \
  "{ cpp: 'particle_gun_source', p_min: -1.0, p_max: 10.0 }"
expect_phlex_fail gun_inverted_p_range "p_max must be >= p_min" \
  "{ cpp: 'particle_gun_source', p_min: 100.0, p_max: 10.0 }"
expect_phlex_fail gun_negative_theta "max_theta must be >= 0" \
  "{ cpp: 'particle_gun_source', max_theta: -0.1 }"

# pythia8_benchmark: CLI validation, bad process, and parallel FairShip run
expect_bench_fail bench_neg_events "--events must be >= 0" --events -1
expect_bench_fail bench_garbage_events "Invalid integer for --events" --events 10abc
expect_bench_fail bench_neg_warmup "--warmup must be >= 0" --warmup -1
expect_bench_fail bench_neg_threads "--threads must be >= 0" --threads -1
expect_bench_fail bench_zero_energy "--beam-energy must be > 0" --beam-energy 0
expect_bench_fail bench_bad_process "rejected setting" --events 1 --warmup 0 --process NoSuchProcess:invalid

out=$("$bench" --events 4 --warmup 2 --threads 2 --fairship 2>&1)
# Read the counts from the parallel block only: the serial blocks print the
# same labels.
parallel=$(sed -n '/^PythiaParallel (2 threads):$/,/^$/p' <<<"$out")
if ! grep -Eq '^  events: +4$' <<<"$parallel" ||
  ! grep -Eq '^  particles: +[1-9][0-9]*$' <<<"$parallel"; then
  echo "FAIL [bench_parallel_fairship]: unexpected output" >&2
  echo "$out" >&2
  exit 1
fi

echo "generator validation checks passed"
