#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
#
# SPDX-License-Identifier: LGPL-3.0-or-later

"""Check the provenance record sim_output_module writes next to the events RNTuple.

    check_provenance.py <file.root> <n_requested> <n_processed> <n_written> \\
        [--seed NAME=VALUE]... [--external ROLE=PATH]... [--config] [--pot POT]
    check_provenance.py --incomplete <file.root> <n_requested>

Pass `null` as <n_requested> for a workflow that does not pass its event total
on to the output module. --seed and --external check entries of the seeds and
external_files maps (an external file's MD5 is checked against the file);
--config requires the job configuration to be recorded, --pot the PoT.
--incomplete checks a job that stopped early, whose exact counts depend on which
events were in flight: some events were processed, but fewer than requested.
Exits non-zero, printing every mismatch, if the record is missing or does not
match.
"""

import argparse
import hashlib
import json
import os
import sys

import ROOT


def load(path):
    """Return (record, None), or (None, error) if there is not exactly one."""
    ROOT.gSystem.Load("libSHiPDataModelIO")
    ROOT.gInterpreter.Declare('#include "SHiP/io/Provenance.hpp"')
    provenance = ROOT.SHiP.io.read_provenance(path)
    if provenance.jobs.size() != 1:
        return (
            None,
            f"expected 1 provenance record in '{path}', got {provenance.jobs.size()}",
        )
    if provenance.ancestors.size() != 0:
        return (
            None,
            f"expected no ancestors in '{path}', got {provenance.ancestors.size()}",
        )
    # A copy: jobs[0] refers into `provenance`, which is freed on return.
    return ROOT.SHiP.JobProvenance(provenance.jobs[0]), None


def optional(value):
    return value.value() if value.has_value() else None


def check(path, n_requested, n_processed, n_written, seeds, externals, config, pot):
    job, error = load(path)
    if error:
        return [error]
    errors = []

    def expect(name, got, want):
        if got != want:
            errors.append(f"provenance {name}: got {got!r}, expected {want!r}")

    expect("producer", str(job.producer), "aegir")
    expect("n_events_requested", optional(job.n_events_requested), n_requested)
    expect("n_events_processed", int(job.n_events_processed), n_processed)
    expect("n_events_written", int(job.n_events_written), n_written)
    # The gun's events all have weight 1.
    expect("sum_weights", float(job.sum_weights), float(n_written))
    expect("pot", optional(job.pot), pot)
    for key in ("aegir", "data-model", "root"):
        if not job.versions.count(key):
            errors.append(f"provenance versions: no '{key}'")
    for name, value in seeds.items():
        got = job.seeds[name] if job.seeds.count(name) else None
        expect(f"seeds[{name}]", got, value)
    for role, file in externals.items():
        got = str(job.external_files[role]) if job.external_files.count(role) else None
        expect(f"external_files[{role}]", got, file)
        with open(file, "rb") as f:
            digest = hashlib.md5(f.read()).hexdigest()
        got = str(job.external_md5[role]) if job.external_md5.count(role) else None
        expect(f"external_md5[{role}]", got, digest)
    if config:
        try:
            json.loads(str(job.config))
        except ValueError:
            errors.append(f"provenance config is not JSON: {str(job.config)[:80]!r}")
    return errors


def check_incomplete(path, n_requested):
    job, error = load(path)
    if error:
        return [error]
    errors = []
    requested = optional(job.n_events_requested)
    if requested != n_requested:
        errors.append(
            f"provenance n_events_requested: got {requested!r}, expected {n_requested!r}"
        )
    processed = int(job.n_events_processed)
    if not 0 < processed < n_requested:
        errors.append(
            f"provenance n_events_processed: got {processed!r}, "
            f"expected between 1 and {n_requested - 1}"
        )
    written = int(job.n_events_written)
    if written != processed:
        errors.append(
            f"provenance n_events_written: got {written!r}, expected {processed!r}"
        )
    return errors


def int_or_null(arg):
    return None if arg == "null" else int(arg)


def pairs(items, convert):
    result = {}
    for item in items:
        key, _, value = item.partition("=")
        result[key] = convert(value)
    return result


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--incomplete":
        return check_incomplete(sys.argv[2], int(sys.argv[3]))
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("file")
    parser.add_argument("n_requested", type=int_or_null)
    parser.add_argument("n_processed", type=int)
    parser.add_argument("n_written", type=int)
    parser.add_argument("--seed", action="append", default=[])
    parser.add_argument("--external", action="append", default=[])
    parser.add_argument("--config", action="store_true")
    parser.add_argument("--pot", type=float)
    args = parser.parse_args()
    return check(
        args.file,
        args.n_requested,
        args.n_processed,
        args.n_written,
        pairs(args.seed, int),
        pairs(args.external, str),
        args.config,
        args.pot,
    )


if __name__ == "__main__":
    errors = main()
    for error in errors:
        print(error)
    sys.stdout.flush()
    # Skip interpreter shutdown to dodge a PyROOT teardown crash.
    os._exit(1 if errors else 0)
