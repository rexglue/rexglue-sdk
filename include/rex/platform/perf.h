/**
 * @file        platform/perf.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's xenia/base/debugging.h (Ben Vanik, 2014).
 */

#pragma once

#include <atomic>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <rex/platform.h>
#include <rex/result.h>
#include <rex/types.h>

namespace rex::platform {

/** Performance counter slots. A module registers its own counters with RegisterCounter. */
enum class CounterID : u8 {
  kFrameTimeUs,
  kFps,
};

/** How SnapshotFrameCounters treats a counter. */
enum class CounterType : u8 {
  kAccumulator, /**< Zeroed each frame after its value is snapshotted. */
  kGauge,       /**< Keeps its live value across frames. */
};

/** The number of counter slots, registered counters included. */
inline constexpr size_t kMaxCounters = 64;

/**
 * Registers a counter, or finds the one registered under the name. CSV columns follow
 * registration order.
 *
 * @param name The snake case name, shorter than 48 characters.
 * @param type How SnapshotFrameCounters treats the counter. A repeated name keeps its first type.
 * @return The counter, or an error when all kMaxCounters slots are used and the name is new.
 */
[[nodiscard]] REX_API Result<CounterID> RegisterCounter(
    const char* name, CounterType type = CounterType::kAccumulator);

/**
 * Finds a registered counter.
 *
 * @return The counter, or empty when no counter has the name.
 */
REX_API std::optional<CounterID> FindCounter(std::string_view name);

/**
 * @return The snake case name, or "unknown".
 */
REX_API const char* GetCounterName(CounterID id);

REX_API void SetCounter(CounterID id, i64 value);

/**
 * Atomically adds to the live value of a counter.
 *
 * @param delta The signed amount to add.
 */
REX_API void IncrementCounter(CounterID id, i64 delta = 1);

/** Returns the live value of a counter. */
REX_API i64 GetCounter(CounterID id);

/** Copies every live value into the snapshot and zeroes the accumulators. Gauges keep theirs. */
REX_API void SnapshotFrameCounters();

/** Returns the value of a counter from the last snapshot, which stays stable between frames. */
REX_API i64 GetCounterSnapshot(CounterID id);

/** Zeroes every live and snapshot value. */
REX_API void ResetCounters();

/**
 * Closes any open CSV log and opens a new one, empty until the first frame. The frame index starts
 * again at 0, and the keys set with SetRunInfo are cleared.
 *
 * @param path The CSV file path. Its folders are created. Empty closes logging.
 */
REX_API void OpenCSVLog(const std::filesystem::path& path);

/**
 * Appends a row of snapshot values to the CSV log, after its frame_index. The first row after an
 * open writes the header, which fixes the columns to the counters registered by then, and the run
 * info file. The file is flushed every 60 rows.
 */
REX_API void WriteCSVLogRow();

/** Flushes and closes the CSV log, and rewrites its run info file when the info changed. */
REX_API void CloseCSVLog();

/**
 * Sets a key of the run info file written beside the CSV log, `<csv>.info`. That file is
 * written at the first CSV frame and again at close. Opening a CSV log clears the keys. rex::Init
 * opens it once, before the modules init, and a reload keeps it open with its keys. Any thread.
 *
 * @param key The key. A repeated key replaces its value and keeps its place.
 * @param value The value. It must hold no folder path, host name or user name.
 */
REX_API void SetRunInfo(std::string_view key, std::string_view value);

/**
 * A function the run limit calls once when perf.exit_after_seconds and _frames are met. The CSV
 * log is closed before the call, so its last row is the frame that met the limit.
 */
using RunLimitHandler = void (*)();

/**
 * Sets the function called when the run limit is reached. Any thread.
 *
 * @param handler The function, called on the thread that ends the frame. Null removes it.
 */
REX_API void SetRunLimitHandler(RunLimitHandler handler);

/** True when perf.gpu_timing is set. The command processors then write GPU timestamps. */
REX_API bool IsGPUTimingRequested();

namespace detail {

/** Counts a frame end against the run limit, which Profiler::EndFrame calls. */
REX_API void OnRunFrameEnd();

/**
 * Counts a frame end at a given time, for tests.
 *
 * @param now_ns A monotonic time in nanoseconds.
 */
REX_API void OnRunFrameEndAt(u64 now_ns);

/** Clears the run limit, which reads its settings again at the next frame end. */
REX_API void ResetRunLimit();

/** True when a run limit handler is set. */
REX_API bool HasRunLimitHandler();

/**
 * Finds the live value of a counter, for REX_PERF_APPLY.
 *
 * @param name The snake case name.
 * @return The value, or for a name that is not registered a spare value that nothing reads. Both
 *         live as long as the process.
 */
REX_API std::atomic<i64>& FindCounterValue(std::string_view name);

/**
 * Returns the value a call site keeps, and looks it up on the first call. A name that is not
 * registered then keeps the spare value.
 *
 * @param kept The pointer of the call site, which starts as null.
 * @param name The snake case name.
 * @return The value.
 */
inline std::atomic<i64>& GetCounterValue(std::atomic<std::atomic<i64>*>& kept,
                                         std::string_view name) {
  std::atomic<i64>* value = kept.load(std::memory_order_relaxed);
  if (value == nullptr) {
    value = &FindCounterValue(name);
    kept.store(value, std::memory_order_relaxed);
  }
  return *value;
}

}  // namespace detail

/** How the profiler formats the values of a plot, for REX_PROFILE_PLOT_CONFIG. */
enum class PlotFormat : u8 {
  kNumber,  /**< Plain numbers. */
  kMemory,  /**< Byte counts. */
  kPercent, /**< Percentages. */
};

}  // namespace rex::platform

#ifdef REXGLUE_ENABLE_PERF_COUNTERS

/**
 * Looks the counter up once per call site, then applies an operation. A name that is not
 * registered at the first call applies it to a value that nothing reads.
 *
 * @param name The snake case counter name, a string literal.
 * @param call The operation, which sees the live value as the reference rex_perf_value.
 */
#define REX_PERF_APPLY(name, call)                                                     \
  do {                                                                                 \
    static constinit ::std::atomic<::std::atomic<::rex::i64>*> rex_perf_kept{nullptr}; \
    ::std::atomic<::rex::i64>& rex_perf_value =                                        \
        ::rex::platform::detail::GetCounterValue(rex_perf_kept, name);                 \
    call;                                                                              \
  } while (false)

/**
 * Sets a perf counter to a value. Compiles to nothing when counters are disabled.
 *
 * @param name The counter name in snake case, a string literal.
 * @param value The new value.
 *
 * @code
 * REX_PERF_SET("fps", frames_per_second);
 * @endcode
 */
#define REX_PERF_SET(name, value) \
  REX_PERF_APPLY(name, rex_perf_value.store(value, ::std::memory_order_relaxed))

/**
 * Adds 1 to a perf counter. Compiles to nothing when counters are disabled.
 *
 * @param name The counter name in snake case, a string literal.
 *
 * @code
 * REX_PERF_INC("draw_calls");
 * @endcode
 */
#define REX_PERF_INC(name) \
  REX_PERF_APPLY(name, rex_perf_value.fetch_add(1, ::std::memory_order_relaxed))

/**
 * Adds a delta to a perf counter. Compiles to nothing when counters are disabled.
 *
 * @param name The counter name in snake case, a string literal.
 * @param delta The signed amount to add.
 *
 * @code
 * REX_PERF_ADD("vertices_processed", vertex_count);
 * @endcode
 */
#define REX_PERF_ADD(name, delta) \
  REX_PERF_APPLY(name, rex_perf_value.fetch_add(delta, ::std::memory_order_relaxed))

#else

/**
 * Disabled perf counter macros, which expand to nothing without REXGLUE_ENABLE_PERF_COUNTERS.
 *
 * @param name Ignored.
 * @param value Ignored.
 * @param delta Ignored.
 *
 * @code
 * REX_PERF_INC("draw_calls");
 * @endcode
 */
#define REX_PERF_SET(name, value)
#define REX_PERF_INC(name)
#define REX_PERF_ADD(name, delta)

#endif

#ifdef REXGLUE_ENABLE_PROFILING

#include <tracy/Tracy.hpp>

/**
 * Opens a Tracy CPU zone that lasts until the end of the enclosing scope.
 *
 * @param name The zone name, a string literal.
 *
 * @code
 * REX_PROFILE_SCOPE("CommandProcessor::ExecutePacket");
 * @endcode
 */
#define REX_PROFILE_SCOPE(name) ZoneNamedN(___tracy_cpu_zone, name, TracyIsStarted)

/**
 * Opens a Tracy CPU zone with a text annotation that lasts until the end of the enclosing scope.
 *
 * @param name The zone name, a string literal.
 * @param detail A null terminated string attached to the zone.
 *
 * @code
 * REX_PROFILE_SCOPE_TEXT("APU::SubmitFrame", client_name);
 * @endcode
 */
#define REX_PROFILE_SCOPE_TEXT(name, detail)             \
  ZoneNamedN(___tracy_cpu_zone_i, name, TracyIsStarted); \
  ZoneTextV(___tracy_cpu_zone_i, detail, std::strlen(detail))

/**
 * Names the calling thread in the profiler.
 *
 * @param name A null terminated thread name.
 *
 * @code
 * REX_PROFILE_THREAD("XMA Decoder");
 * @endcode
 */
#define REX_PROFILE_THREAD(name)  \
  do {                            \
    if (TracyIsStarted)           \
      tracy::SetThreadName(name); \
  } while (0)

#ifdef TRACY_FIBERS
/**
 * Marks the calling thread as running the named fiber.
 *
 * @param name A null terminated fiber name that stays valid while the fiber exists.
 *
 * @code
 * REX_PROFILE_FIBER_ENTER(fiber->name());
 * @endcode
 */
#define REX_PROFILE_FIBER_ENTER(name) \
  do {                                \
    if (TracyIsStarted)               \
      TracyFiberEnter(name);          \
  } while (0)

/**
 * Marks the calling thread as leaving its current fiber.
 *
 * @code
 * REX_PROFILE_FIBER_LEAVE();
 * @endcode
 */
#define REX_PROFILE_FIBER_LEAVE() \
  do {                            \
    if (TracyIsStarted)           \
      TracyFiberLeave;            \
  } while (0)
#else
/**
 * Disabled fiber macros without TRACY_FIBERS. The enter form only type checks its name.
 *
 * @param name The fiber name, never evaluated.
 *
 * @code
 * REX_PROFILE_FIBER_ENTER(fiber->name());
 * REX_PROFILE_FIBER_LEAVE();
 * @endcode
 */
#define REX_PROFILE_FIBER_ENTER(name) ((void)sizeof(decltype(name)))
/**
 * Expands to nothing.
 *
 * @code
 * REX_PROFILE_FIBER_LEAVE();
 * @endcode
 */
#define REX_PROFILE_FIBER_LEAVE()
#endif

/**
 * Plots a value on a named Tracy graph.
 *
 * @param name The plot name, a string literal.
 * @param value The value, converted to a 64 bit integer.
 *
 * @code
 * REX_PROFILE_PLOT("GPU Queue Depth", queue.size());
 * @endcode
 */
#define REX_PROFILE_PLOT(name, value)                  \
  do {                                                 \
    if (TracyIsStarted)                                \
      TracyPlot(name, static_cast<::rex::i64>(value)); \
  } while (0)

/**
 * Plots a floating point value on a named Tracy graph.
 *
 * @param name The plot name, a string literal.
 * @param value The value, converted to a 64 bit float.
 *
 * @code
 * REX_PROFILE_PLOT_F64("Frame Time", frame_seconds);
 * @endcode
 */
#define REX_PROFILE_PLOT_F64(name, value)              \
  do {                                                 \
    if (TracyIsStarted)                                \
      TracyPlot(name, static_cast<::rex::f64>(value)); \
  } while (0)

namespace rex::platform::detail {

/**
 * Returns the Tracy plot format of a PlotFormat.
 *
 * @param format The format.
 * @return The Tracy plot format.
 */
constexpr ::tracy::PlotFormatType ToTracyPlotFormat(PlotFormat format) {
  switch (format) {
    case PlotFormat::kMemory:
      return ::tracy::PlotFormatType::Memory;
    case PlotFormat::kPercent:
      return ::tracy::PlotFormatType::Percentage;
    case PlotFormat::kNumber:
      break;
  }
  return ::tracy::PlotFormatType::Number;
}

}  // namespace rex::platform::detail

/**
 * Sets how Tracy formats the values of a named plot.
 *
 * @param name The plot name, a string literal.
 * @param type A rex::platform::PlotFormat value as a bare token: kNumber, kMemory or kPercent.
 *
 * @code
 * REX_PROFILE_PLOT_CONFIG("GPU Memory", kMemory);
 * @endcode
 */
#define REX_PROFILE_PLOT_CONFIG(name, type)                                                    \
  do {                                                                                         \
    if (TracyIsStarted)                                                                        \
      TracyPlotConfig(                                                                         \
          name, ::rex::platform::detail::ToTracyPlotFormat(::rex::platform::PlotFormat::type), \
          false, true, 0);                                                                     \
  } while (0)

/**
 * Reports an allocation to the unnamed Tracy memory pool.
 *
 * @param size The size in bytes, evaluated only while the profiler runs.
 *
 * @code
 * REX_PROFILE_ALLOC(block, size);
 * @endcode
 */
#define REX_PROFILE_ALLOC(ptr, size) \
  do {                               \
    if (TracyIsStarted)              \
      TracyAlloc(ptr, size);         \
  } while (0)

/**
 * Reports a free to the unnamed Tracy memory pool.
 *
 * @code
 * REX_PROFILE_FREE(block);
 * @endcode
 */
#define REX_PROFILE_FREE(ptr) \
  do {                        \
    if (TracyIsStarted)       \
      TracyFree(ptr);         \
  } while (0)

/**
 * Reports an allocation to a named Tracy memory pool.
 *
 * @param size The size in bytes, evaluated only while the profiler runs.
 * @param pool The pool name, a string literal or another pointer that stays valid and has the
 * same value for every call of the pool.
 *
 * @code
 * REX_PROFILE_ALLOC_NAMED(block, size, "GPU");
 * @endcode
 */
#define REX_PROFILE_ALLOC_NAMED(ptr, size, pool) \
  do {                                           \
    if (TracyIsStarted)                          \
      TracyAllocN(ptr, size, pool);              \
  } while (0)

/**
 * Reports a free to a named Tracy memory pool.
 *
 * @param pool The pool name given to REX_PROFILE_ALLOC_NAMED.
 *
 * @code
 * REX_PROFILE_FREE_NAMED(block, "GPU");
 * @endcode
 */
#define REX_PROFILE_FREE_NAMED(ptr, pool) \
  do {                                    \
    if (TracyIsStarted)                   \
      TracyFreeN(ptr, pool);              \
  } while (0)

/**
 * Reports an allocation to the unnamed pool with a call stack.
 *
 * @param size The size in bytes, evaluated only while the profiler runs.
 * @param depth The number of stack frames to capture, 0 captures none.
 *
 * @code
 * REX_PROFILE_ALLOC_STACK(block, size, 8);
 * @endcode
 */
#define REX_PROFILE_ALLOC_STACK(ptr, size, depth) \
  do {                                            \
    if (TracyIsStarted)                           \
      TracyAllocS(ptr, size, depth);              \
  } while (0)

/**
 * Reports a free to the unnamed pool with a call stack.
 *
 * @param depth The number of stack frames to capture, 0 captures none.
 *
 * @code
 * REX_PROFILE_FREE_STACK(block, 8);
 * @endcode
 */
#define REX_PROFILE_FREE_STACK(ptr, depth) \
  do {                                     \
    if (TracyIsStarted)                    \
      TracyFreeS(ptr, depth);              \
  } while (0)

/**
 * Reports an allocation to a named pool with a call stack.
 *
 * @param size The size in bytes, evaluated only while the profiler runs.
 * @param depth The number of stack frames to capture, 0 captures none.
 * @param pool The pool name, as for REX_PROFILE_ALLOC_NAMED.
 *
 * @code
 * REX_PROFILE_ALLOC_NAMED_STACK(block, size, 8, "GPU");
 * @endcode
 */
#define REX_PROFILE_ALLOC_NAMED_STACK(ptr, size, depth, pool) \
  do {                                                        \
    if (TracyIsStarted)                                       \
      TracyAllocNS(ptr, size, depth, pool);                   \
  } while (0)

/**
 * Reports a free to a named pool with a call stack.
 *
 * @param depth The number of stack frames to capture, 0 captures none.
 * @param pool The pool name given to REX_PROFILE_ALLOC_NAMED_STACK.
 *
 * @code
 * REX_PROFILE_FREE_NAMED_STACK(block, 8, "GPU");
 * @endcode
 */
#define REX_PROFILE_FREE_NAMED_STACK(ptr, depth, pool) \
  do {                                                 \
    if (TracyIsStarted)                                \
      TracyFreeNS(ptr, depth, pool);                   \
  } while (0)

/**
 * Opens a Tracy CPU zone named at run time that lasts until the end of the enclosing scope.
 *
 * @param name A std::string_view or std::string naming the zone, evaluated once.
 *
 * @code
 * REX_PROFILE_SCOPE_DYNAMIC(function->name());
 * @endcode
 */
#define REX_PROFILE_SCOPE_DYNAMIC(name)                 \
  ZoneNamed(___tracy_cpu_zone_d, TracyIsStarted);       \
  const std::string_view ___tracy_zone_name_d = (name); \
  ZoneNameV(___tracy_cpu_zone_d, ___tracy_zone_name_d.data(), ___tracy_zone_name_d.size())

/**
 * Marks the end of a frame on the main Tracy frame track.
 *
 * @code
 * REX_PROFILE_FRAME();
 * @endcode
 */
#define REX_PROFILE_FRAME() \
  do {                      \
    if (TracyIsStarted)     \
      FrameMark;            \
  } while (0)

/**
 * Marks the end of a frame of a second frame set in Tracy, beside the one of REX_PROFILE_FRAME.
 *
 * @param name The name of the frame set, a string literal.
 *
 * @code
 * REX_PROFILE_FRAME_NAMED("Presented frame");
 * @endcode
 */
#define REX_PROFILE_FRAME_NAMED(name) \
  do {                                \
    if (TracyIsStarted)               \
      FrameMarkNamed(name);           \
  } while (0)

namespace rex::platform::detail {

/**
 * Ends a GPU zone at the end of the enclosing scope.
 *
 * @tparam Zones The zones of a command list, with Begin and End.
 */
template <typename Zones>
class GPUProfileScope {
 public:
  GPUProfileScope(Zones& zones, const ::tracy::SourceLocationData* location)
      : zones_(zones), zone_(zones.Begin(location)) {}
  GPUProfileScope(const GPUProfileScope&) = delete;
  GPUProfileScope& operator=(const GPUProfileScope&) = delete;
  ~GPUProfileScope() { zones_.End(zone_); }

 private:
  Zones& zones_;
  const u32 zone_;
};

}  // namespace rex::platform::detail

/**
 * Opens a Tracy GPU zone that lasts until the end of the enclosing scope. It covers the commands
 * recorded in the scope.
 *
 * @param zones The zones of the command list, evaluated once.
 * @param name The zone name, a string literal.
 *
 * @code
 * REX_PROFILE_GPU_SCOPE(command_list.GetProfileZones(), "Texture load");
 * @endcode
 */
#define REX_PROFILE_GPU_SCOPE(zones, name)                                                \
  static constexpr ::tracy::SourceLocationData TracyConcat(rex_gpu_location_, TracyLine){ \
      name, TracyFunction, TracyFile, static_cast<uint32_t>(TracyLine), 0};               \
  const ::rex::platform::detail::GPUProfileScope TracyConcat(rex_gpu_scope_, TracyLine)(  \
      zones, &TracyConcat(rex_gpu_location_, TracyLine))

/**
 * Opens a Tracy GPU zone that lasts until REX_PROFILE_GPU_RUN_END or the end of the submission.
 * Does nothing while the run is open.
 *
 * @param zones The zones of the command list.
 * @param name The zone name, a string literal.
 *
 * @code
 * REX_PROFILE_GPU_RUN(command_list.GetProfileZones(), "Draws");
 * @endcode
 */
#define REX_PROFILE_GPU_RUN(zones, name)                                      \
  do {                                                                        \
    static constexpr ::tracy::SourceLocationData rex_gpu_location{            \
        name, TracyFunction, TracyFile, static_cast<uint32_t>(TracyLine), 0}; \
    (zones).BeginRun(&rex_gpu_location);                                      \
  } while (0)

/**
 * Ends the zone of REX_PROFILE_GPU_RUN if it is open.
 *
 * @param zones The zones of the command list.
 *
 * @code
 * REX_PROFILE_GPU_RUN_END(command_list.GetProfileZones());
 * @endcode
 */
#define REX_PROFILE_GPU_RUN_END(zones) (zones).EndRun()

/**
 * Reports whether a Tracy profiler is connected.
 *
 * @return True when a profiler is connected, always false without REXGLUE_ENABLE_PROFILING.
 *
 * @code
 * if (REX_PROFILE_IS_CONNECTED()) {
 *   CaptureExtraStatistics();
 * }
 * @endcode
 */
#define REX_PROFILE_IS_CONNECTED() (TracyIsStarted && TracyIsConnected)

#else

/**
 * Disabled profiling macros without REXGLUE_ENABLE_PROFILING. REX_PROFILE_FIBER_ENTER only type
 * checks its name.
 *
 * @param name Ignored, or never evaluated for REX_PROFILE_FIBER_ENTER.
 * @param detail Ignored.
 * @param value Ignored.
 * @param ptr Ignored.
 * @param size Ignored.
 * @param depth Ignored.
 * @param pool Ignored.
 * @param zones Ignored.
 *
 * @code
 * REX_PROFILE_SCOPE("CommandProcessor::ExecutePacket");
 * @endcode
 */
#define REX_PROFILE_SCOPE(name)
#define REX_PROFILE_SCOPE_TEXT(name, detail)
#define REX_PROFILE_THREAD(name)
#define REX_PROFILE_FIBER_ENTER(name) ((void)sizeof(decltype(name)))
#define REX_PROFILE_FIBER_LEAVE()
#define REX_PROFILE_PLOT(name, value)
#define REX_PROFILE_PLOT_F64(name, value)
#define REX_PROFILE_PLOT_CONFIG(name, type)
#define REX_PROFILE_ALLOC(ptr, size)
#define REX_PROFILE_FREE(ptr)
#define REX_PROFILE_ALLOC_NAMED(ptr, size, pool)
#define REX_PROFILE_FREE_NAMED(ptr, pool)
#define REX_PROFILE_ALLOC_STACK(ptr, size, depth)
#define REX_PROFILE_FREE_STACK(ptr, depth)
#define REX_PROFILE_ALLOC_NAMED_STACK(ptr, size, depth, pool)
#define REX_PROFILE_FREE_NAMED_STACK(ptr, depth, pool)
#define REX_PROFILE_SCOPE_DYNAMIC(name)
#define REX_PROFILE_FRAME()
#define REX_PROFILE_FRAME_NAMED(name)
#define REX_PROFILE_GPU_SCOPE(zones, name)
#define REX_PROFILE_GPU_RUN(zones, name)
#define REX_PROFILE_GPU_RUN_END(zones)
#define REX_PROFILE_IS_CONNECTED() (false)

#endif  // REXGLUE_ENABLE_PROFILING

namespace rex::platform {

/** Static hooks for Tracy frame marks and the per frame counter snapshot. */
class Profiler {
 public:
  /** Starts the Tracy profiler when compiled in and not running. */
  static void Init() {
#ifdef REXGLUE_ENABLE_PROFILING
    if (!tracy::IsProfilerStarted())
      tracy::StartupProfiler();
#endif
  }

  /**
   * Names the calling thread in Tracy when the profiler is running.
   *
   * @param name The thread name. Null leaves the name unchanged.
   */
  static void OnThreadEnter(const char* name = nullptr) {
#ifdef REXGLUE_ENABLE_PROFILING
    if (name && tracy::IsProfilerStarted())
      tracy::SetThreadName(name);
#else
    (void)name;
#endif
  }

  static void OnThreadExit() {}

  /**
   * Ends a frame with a Tracy frame mark, a counter snapshot, a CSV row and the run limit check
   * when compiled in.
   */
  static void EndFrame() {
#ifdef REXGLUE_ENABLE_PROFILING
    if (tracy::IsProfilerStarted()) {
      FrameMark;
    }
#endif
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
    SnapshotFrameCounters();
    WriteCSVLogRow();
    detail::OnRunFrameEnd();
#endif
  }

  static void Flush() {}

  /** Stops the Tracy profiler and closes the CSV log when compiled in. */
  static void Shutdown() {
#ifdef REXGLUE_ENABLE_PROFILING
    if (tracy::IsProfilerStarted())
      tracy::ShutdownProfiler();
#endif
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
    CloseCSVLog();
#endif
  }

  /** Reports whether the Tracy profiler is running. */
  static bool IsEnabled() {
#ifdef REXGLUE_ENABLE_PROFILING
    return tracy::IsProfilerStarted();
#else
    return false;
#endif
  }
};

}  // namespace rex::platform
