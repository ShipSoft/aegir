// SPDX-FileCopyrightText: 2026 CERN for the benefit of the SHiP Collaboration
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// chrome_trace.hpp — minimal Chrome Trace Event emitter.
//
// Output is the JSON Array Format documented at
// https://docs.google.com/document/d/1CvAClvFfyA5R-PhYUmn5OOQtYMH4h6I0nSsKchNAySU,
// which both chrome://tracing and ui.perfetto.dev load directly. A small
// RAII helper writes one "complete" event (ph="X") per scope. Emission is
// gated at compile time by AEGIR_ENABLE_TRACE; with the flag off, every
// macro expands to a no-op and the binary has zero tracing overhead.
//
// Destination: the path in $AEGIR_TRACE_FILE. If unset, tracing is silently
// disabled even when AEGIR_ENABLE_TRACE is on.

#pragma once

#ifdef AEGIR_ENABLE_TRACE

#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

namespace SHiP::aegir::trace {

inline long long now_us() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Kernel thread ID (matches what perf/ps/top show) fits in 32 bits, so the
// JSON parser in ui.perfetto.dev sees distinct values —
// std::hash<std::thread::id> produces ~10^18 numbers that JavaScript's float64
// collapses into one track.
inline long long thread_id() {
  static thread_local auto const id =
      static_cast<long long>(syscall(SYS_gettid));
  return id;
}

class TraceWriter {
 public:
  TraceWriter() {
    // Runs once during C++11 static local initialization.
    char const* const path =
        std::getenv("AEGIR_TRACE_FILE");  // NOLINT(concurrency-mt-unsafe)
    if (path == nullptr || *path == '\0') {
      return;
    }
    file_ = std::fopen(path, "w");
    if (file_ != nullptr) {
      (void)std::fprintf(file_, "[\n");
      enabled_.store(true, std::memory_order_release);
    }
  }

  ~TraceWriter() = default;

  TraceWriter(TraceWriter const&) = delete;
  TraceWriter& operator=(TraceWriter const&) = delete;
  TraceWriter(TraceWriter&&) = delete;
  TraceWriter& operator=(TraceWriter&&) = delete;

  void close() {
    std::scoped_lock const lock(mutex_);
    if (file_ != nullptr) {
      (void)std::fprintf(file_, "\n]\n");
      (void)std::fflush(file_);
      (void)std::fclose(file_);
      file_ = nullptr;
    }
    enabled_.store(false, std::memory_order_release);
  }

  [[nodiscard]] bool enabled() const {
    return enabled_.load(std::memory_order_acquire);
  }

  void write_complete(char const* cat, char const* name, long long ts,
                      long long dur) {
    if (!enabled()) {
      return;
    }
    std::scoped_lock const lock(mutex_);
    if (file_ == nullptr) {
      return;
    }
    (void)std::fprintf(file_,
                       "%s{\"name\":\"%s\",\"cat\":\"%s\",\"ph\":\"X\","
                       "\"ts\":%lld,\"dur\":%lld,\"pid\":1,\"tid\":%lld}",
                       next_separator(), name, cat, ts, dur, thread_id());
  }

  void write_counter(char const* cat, char const* name, long long value) {
    if (!enabled()) {
      return;
    }
    auto const ts = now_us();
    std::scoped_lock const lock(mutex_);
    if (file_ == nullptr) {
      return;
    }
    (void)std::fprintf(
        file_,
        "%s{\"name\":\"%s\",\"cat\":\"%s\",\"ph\":\"C\","
        "\"ts\":%lld,\"pid\":1,\"tid\":%lld,\"args\":{\"value\":%lld}}",
        next_separator(), name, cat, ts, thread_id(), value);
  }

  void set_thread_name(std::string const& name) {
    if (!enabled()) {
      return;
    }
    std::scoped_lock const lock(mutex_);
    if (file_ == nullptr) {
      return;
    }
    (void)std::fprintf(file_,
                       "%s{\"name\":\"thread_name\",\"ph\":\"M\","
                       "\"pid\":1,\"tid\":%lld,\"args\":{\"name\":\"%s\"}}",
                       next_separator(), thread_id(), name.c_str());
  }

 private:
  char const* next_separator() {
    if (first_event_) {
      first_event_ = false;
      return "";
    }
    return ",\n";
  }

  std::FILE* file_ = nullptr;
  std::mutex mutex_;
  bool first_event_ = true;
  std::atomic<bool> enabled_{false};
};

namespace detail {

// Flushes and closes the JSON array at static destruction.
class Closer {
 public:
  explicit Closer(TraceWriter* target) : target_{target} {}
  ~Closer() { target_->close(); }
  Closer(Closer const&) = delete;
  Closer& operator=(Closer const&) = delete;
  Closer(Closer&&) = delete;
  Closer& operator=(Closer&&) = delete;

 private:
  TraceWriter* target_;
};

}  // namespace detail

inline TraceWriter& writer() {
  // Intentionally leaked so mutex_ and enabled_ outlive any worker thread or
  // earlier-constructed static/thread_local object emitting trace events during
  // teardown. The closer is built inside the one-time initialisation, so a late
  // call never passes through its definition after it has been destroyed
  // ([basic.start.term]).
  static auto* const instance = [] {
    auto* const target = new TraceWriter();
    static detail::Closer const closer{target};
    return target;
  }();
  return *instance;
}

inline void write_complete(char const* cat, char const* name, long long ts,
                           long long dur) {
  writer().write_complete(cat, name, ts, dur);
}

inline void write_counter(char const* cat, char const* name, long long value) {
  writer().write_counter(cat, name, value);
}

inline void set_thread_name(std::string const& name) {
  writer().set_thread_name(name);
}

class ScopedEvent {
 public:
  ScopedEvent(char const* cat, char const* name)
      : cat_{cat}, name_{name}, enabled_{writer().enabled()} {
    if (enabled_) {
      start_ = now_us();
    }
  }

  ~ScopedEvent() {
    if (enabled_) {
      auto const end = now_us();
      writer().write_complete(cat_, name_, start_, end - start_);
    }
  }

  ScopedEvent(ScopedEvent const&) = delete;
  ScopedEvent& operator=(ScopedEvent const&) = delete;
  ScopedEvent(ScopedEvent&&) = delete;
  ScopedEvent& operator=(ScopedEvent&&) = delete;

 private:
  char const* cat_;
  char const* name_;
  long long start_ = 0;
  bool enabled_;
};

}  // namespace SHiP::aegir::trace

#define AEGIR_TRACE_CONCAT_(a, b) a##b
#define AEGIR_TRACE_CONCAT(a, b) AEGIR_TRACE_CONCAT_(a, b)
#define AEGIR_TRACE_EVENT(cat, name)                                        \
  ::SHiP::aegir::trace::ScopedEvent const AEGIR_TRACE_CONCAT(_aegir_trace_, \
                                                             __LINE__) {    \
    cat, name                                                               \
  }
#define AEGIR_TRACE_COUNTER(cat, name, value) \
  ::SHiP::aegir::trace::write_counter(cat, name, static_cast<long long>(value))
#define AEGIR_TRACE_THREAD_NAME(name) \
  ::SHiP::aegir::trace::set_thread_name(name)

#else  // !AEGIR_ENABLE_TRACE

#define AEGIR_TRACE_EVENT(cat, name) ((void)0)
#define AEGIR_TRACE_COUNTER(cat, name, value) ((void)0)
#define AEGIR_TRACE_THREAD_NAME(name) ((void)0)

#endif
