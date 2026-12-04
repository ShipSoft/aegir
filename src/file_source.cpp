// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// file_source.cpp — Phlex provider plugin
//
// Reads pre-generated events from a ROOT RNTuple, one entry per event, and
// publishes them as the "mc_particles" product. Each entry holds a
// std::vector, so the number of particles per event is arbitrary. This fills
// the role of FairShip's MuonBackGenerator / TTreeGenerator and enables a
// file-driven particle gun.
//
// The RNTuple layout matches what sim_output_module writes: a tuple (default
// name "events") with a std::vector<SHiP::MCParticle> field "mc_particles"
// and, in full-simulation output, a std::vector<SHiP::MCParticle> field
// "plane_particles". The `product` key names the field to read, which must
// hold MCParticles. "plane_particles" restarts a simulation from the
// particles a scoring plane recorded in an earlier stage (only their status-1
// entries are tracked; the rest is their ancestry). Those particles carry
// their state where they entered the plane, so tracking resumes there.
//
// The event header is passed through, and its original_event_id, if unset,
// is filled from the input's event_number, so that each replayed event can
// be traced back to the event it came from even when the earlier stage
// dropped empty events.

#include <TFile.h>
#include <spdlog/spdlog.h>

#include <ROOT/RNTuple.hxx>
#include <ROOT/RNTupleDescriptor.hxx>
#include <ROOT/RNTupleReader.hxx>
#include <ROOT/RNTupleView.hxx>
#include <SHiP/EventHeader.hpp>
#include <SHiP/MCParticle.hpp>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "mc_particle_source.hpp"

namespace {

// Temporarily bind an RNTupleView to a caller-owned buffer so RNTuple
// deserialises directly into the return value without an extra deep copy, and
// unconditionally unbind on scope exit so the view never retains a dangling
// pointer to a destroyed local.
class ViewBindGuard {
 public:
  ViewBindGuard(ROOT::RNTupleView<std::vector<SHiP::MCParticle>>& view,
                std::vector<SHiP::MCParticle>& target)
      : view_{view} {
    view_.BindRawPtr(&target);
  }
  ~ViewBindGuard() { view_.Bind(nullptr); }
  ViewBindGuard(ViewBindGuard const&) = delete;
  ViewBindGuard& operator=(ViewBindGuard const&) = delete;
  ViewBindGuard(ViewBindGuard&&) = delete;
  ViewBindGuard& operator=(ViewBindGuard&&) = delete;

 private:
  ROOT::RNTupleView<std::vector<SHiP::MCParticle>>& view_;
};

class FileSource {
 public:
  FileSource(std::string const& input_file, std::string const& ntuple,
             std::string const& product, long skip)
      : input_file_{input_file}, skip_{skip} {
    // skip_ is cast to the unsigned ROOT::NTupleSize_t in entry_index(); reject
    // a negative skip here rather than let it wrap around to a huge offset.
    if (skip < 0) {
      throw std::runtime_error(
          "file_source: 'skip' must be non-negative, got " +
          std::to_string(skip));
    }

    // Open the file through TFile first so its streamer infos are known to
    // ROOT. data-model's I/O rules need them to read files written by an
    // older data-model (e.g. v0.5.0 output read with 0.6); without them the
    // read aborts in RFieldMeta (root-project/root#23146).
    file_.reset(TFile::Open(input_file.c_str()));
    if (!file_ || file_->IsZombie()) {
      throw std::runtime_error("file_source: cannot open '" + input_file + "'");
    }
    const std::unique_ptr<ROOT::RNTuple> anchor{
        file_->Get<ROOT::RNTuple>(ntuple.c_str())};
    if (!anchor) {
      throw std::runtime_error("file_source: no RNTuple '" + ntuple + "' in '" +
                               input_file + "'");
    }
    reader_ = ROOT::RNTupleReader::Open(*anchor);
    n_entries_ = reader_->GetNEntries();
    auto const& descriptor = reader_->GetDescriptor();
    auto const has_field = [&descriptor](std::string const& name) {
      return descriptor.FindFieldId(name) != ROOT::kInvalidDescriptorId;
    };
    if (!has_field(product)) {
      throw std::runtime_error("file_source: '" + input_file +
                               "' has no field '" + product + "' in '" +
                               ntuple + "'");
    }
    try {
      mc_view_ = reader_->GetView<std::vector<SHiP::MCParticle>>(
          product, static_cast<std::vector<SHiP::MCParticle>*>(nullptr));
    } catch (std::exception const& e) {
      throw std::runtime_error(
          "file_source: field '" + product + "' of '" + input_file +
          "' is not a std::vector<SHiP::MCParticle>: " + e.what());
    }

    // The event header is optional: files written before it existed have no
    // such field, and GetView would throw. Probe the descriptor first and only
    // read it back when present, so older files still replay (publishing the
    // unweighted default header). Warn in that case, so a run that reports
    // weight 1.0 because the input says so is distinguishable from one where
    // the header was simply not there to read.
    if (has_field("event_header")) {
      try {
        header_view_ = reader_->GetView<SHiP::EventHeader>("event_header");
      } catch (std::exception const& e) {
        throw std::runtime_error("file_source: field 'event_header' of '" +
                                 input_file +
                                 "' is not a SHiP::EventHeader: " + e.what());
      }
    } else {
      spdlog::warn(
          "file_source: '{}' has no 'event_header' field — publishing the "
          "unweighted default (weight 1.0)",
          input_file);
    }
    if (has_field("event_number")) {
      try {
        event_number_view_ = reader_->GetView<std::uint64_t>("event_number");
      } catch (std::exception const& e) {
        throw std::runtime_error("file_source: field 'event_number' of '" +
                                 input_file +
                                 "' is not a std::uint64_t: " + e.what());
      }
    }
  }

  std::vector<SHiP::MCParticle> generate(phlex::data_cell_index const& id) {
    auto const entry = entry_index(id);
    require_in_range(entry);

    // The mc_particles and event_header providers become separate phlex nodes
    // that may run concurrently; a single RNTupleReader and its views are not
    // thread-safe, so all reads share io_mutex_. Bind directly to `result` so
    // RNTuple deserialises into the returned vector with no extra deep copy.
    std::vector<SHiP::MCParticle> result;
    {
      std::scoped_lock const lock{io_mutex_};
      if (!mc_view_) {
        throw std::logic_error("file_source: mc_view_ not initialised");
      }
      ViewBindGuard const bind_guard{*mc_view_, result};
      static_cast<void>((*mc_view_)(entry));
    }
    return result;
  }

  SHiP::EventHeader generate_header(phlex::data_cell_index const& id) {
    auto const entry = entry_index(id);
    require_in_range(entry);

    std::scoped_lock const lock{io_mutex_};
    auto header = header_view_ ? (*header_view_)(entry) : SHiP::EventHeader{};
    // Keep an id set by an earlier stage, so it always names the first.
    if (header.original_event_id < 0 && event_number_view_) {
      header.original_event_id =
          static_cast<std::int64_t>((*event_number_view_)(entry));
    }
    return header;
  }

  // Whether the input carries anything for generate_header to read.
  [[nodiscard]] bool has_header_fields() const {
    return header_view_ || event_number_view_;
  }

 private:
  [[nodiscard]] ROOT::NTupleSize_t entry_index(
      phlex::data_cell_index const& id) const {
    return static_cast<ROOT::NTupleSize_t>(id.number()) +
           static_cast<ROOT::NTupleSize_t>(skip_);
  }

  void require_in_range(ROOT::NTupleSize_t entry) const {
    if (entry >= n_entries_) {
      throw std::runtime_error(
          "file_source: input exhausted — the workflow requested entry " +
          std::to_string(entry) + " but '" + input_file_ + "' holds only " +
          std::to_string(n_entries_) +
          " events. Reduce the driver's event count or provide a larger "
          "file.");
    }
  }

  std::string input_file_;
  long skip_;
  ROOT::NTupleSize_t n_entries_{0};
  // Declared before reader_, so it outlives the reader.
  std::unique_ptr<TFile> file_;
  std::unique_ptr<ROOT::RNTupleReader> reader_;
  std::optional<ROOT::RNTupleView<std::vector<SHiP::MCParticle>>> mc_view_;
  // Set only when the input carries an "event_header" field; absent for files
  // written before the header existed.
  std::optional<ROOT::RNTupleView<SHiP::EventHeader>> header_view_;
  // The writing job's event number, for EventHeader::original_event_id.
  std::optional<ROOT::RNTupleView<std::uint64_t>> event_number_view_;
  // Serialises all reader/view access across the concurrent mc_particles and
  // event_header provider nodes.
  std::mutex io_mutex_;
};

}  // namespace

PHLEX_REGISTER_PROVIDERS(s, config) {
  auto const input_file = config.get<std::string>("input_file");
  auto const ntuple = config.get<std::string>("ntuple", std::string{"events"});
  auto const product =
      config.get<std::string>("product", std::string{"mc_particles"});
  auto const skip =
      config.get<long>("skip", 0L);  // start reading at this entry

  auto const source =
      std::make_shared<FileSource>(input_file, ntuple, product, skip);
  // Read events serially (RNTupleReader/view is not thread-safe); io_mutex_
  // additionally guards the reader against the concurrent header provider.
  SHiP::aegir::event_header_generator header_gen{};
  if (source->has_header_fields()) {
    header_gen = [source](phlex::data_cell_index const& id) {
      return source->generate_header(id);
    };
  }
  SHiP::aegir::provide_mc_particles(
      s,
      [source](phlex::data_cell_index const& id) {
        return source->generate(id);
      },
      phlex::concurrency::serial, std::move(header_gen));
}
