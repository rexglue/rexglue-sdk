#include <rex/platform/perf.h>

#include <rex/logging/log_category.h>
#include <rex/string/text.h>
#include <rex/settings_registry.h>
#include <rex/version.h>

#include "base/core_settings.h"
#include "base/perf/run_info.h"
#include "base/perf/run_limit.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace rex {

PerfSettings& GetPerfSettings() {
  static PerfSettings& settings = [] -> PerfSettings& {
    static PerfSettings owner;
    if (auto registered = REX_SETTINGS().Register(owner); !registered) {
      std::fprintf(stderr, "perf settings are not registered, %s\n",
                   registered.error().message.c_str());
    }
    return owner;
  }();
  return settings;
}

}  // namespace rex

namespace rex::platform {

namespace {

std::array<std::atomic<i64>, kMaxCounters> g_counters{};
std::array<std::atomic<i64>, kMaxCounters> g_snapshot{};
std::atomic<i64> g_spare_counter{0};

constexpr size_t kNameCapacity = 48;
using CounterName = std::array<char, kNameCapacity>;

constexpr CounterName MakeName(std::string_view text) noexcept {
  CounterName name{};
  for (size_t i = 0; i < text.size() && i + 1 < name.size(); ++i) {
    name[i] = text[i];
  }
  return name;
}

constinit std::array<CounterName, kMaxCounters> g_names = {MakeName("frame_time_us"),
                                                           MakeName("fps")};
constinit std::array<CounterType, kMaxCounters> g_types{};
constinit std::atomic<size_t> g_count{2};
constinit std::mutex g_register_mutex;

size_t CounterCount() {
  return g_count.load(std::memory_order_acquire);
}

bool IsGauge(size_t index) {
  return g_types[index] == CounterType::kGauge;
}

using InfoRows = std::vector<std::pair<std::string, std::string>>;

struct CSVLog {
  std::ofstream file;
  u64 frames = 0;
  size_t columns = 0;
  bool header_written = false;
  bool overflow_warned = false;
  std::filesystem::path info_path;
  std::string start_utc;
  std::map<std::string, std::string> setting_rows;
  std::string info_text;
  bool info_written = false;
};

CSVLog& CSV() {
  static CSVLog log;
  return log;
}

constinit std::mutex g_csv_mutex;
constinit std::atomic<bool> g_csv_open{false};

constinit std::mutex g_run_info_mutex;

InfoRows& RunInfoRows() {
  static InfoRows rows;
  return rows;
}

// Settings that went back to their default lose their row. Unregistered ones keep theirs.
void ListSettings(CSVLog& csv) {
  for (SettingBase* setting : REX_SETTINGS().Enumerate()) {
    const std::string text = setting->GetText();
    if (text == setting->GetDefaultText()) {
      csv.setting_rows.erase(setting->GetName());
      continue;
    }
    csv.setting_rows.insert_or_assign(
        setting->GetName(),
        detail::RedactSettingText(setting->GetType(), !setting->GetConstraints().allowed.empty(),
                                  text));
  }
}

std::string BuildRunInfo(CSVLog& csv) {
  ListSettings(csv);
  InfoRows rows;
  rows.emplace_back("schema", "1");
  rows.emplace_back("build", GetBuildStamp());
  rows.emplace_back("start_utc", csv.start_utc);
  std::string gauges;
  for (size_t i = 0; i < csv.columns; ++i) {
    if (IsGauge(i)) {
      if (!gauges.empty())
        gauges += ';';
      gauges += g_names[i].data();
    }
  }
  rows.emplace_back("gauges", std::move(gauges));
  {
    std::lock_guard lock(g_run_info_mutex);
    rows.insert(rows.end(), RunInfoRows().begin(), RunInfoRows().end());
  }
  for (const auto& [name, text] : csv.setting_rows) {
    rows.emplace_back("setting." + name, text);
  }
  return detail::FormatRunInfo(rows);
}

void WriteRunInfo(CSVLog& csv) {
  std::string text = BuildRunInfo(csv);
  if (csv.info_written && text == csv.info_text)
    return;
  std::ofstream file(csv.info_path, std::ios::out | std::ios::trunc | std::ios::binary);
  file.write(text.data(), static_cast<std::streamsize>(text.size()));
  if (!file) {
    REXLOG_WARN("perf: failed to write the run info at {}", rex::string::PathToUTF8(csv.info_path));
    return;
  }
  csv.info_text = std::move(text);
  csv.info_written = true;
}

void CloseCSVLogLocked(CSVLog& csv) {
  g_csv_open.store(false, std::memory_order_release);
  if (csv.file.is_open()) {
    csv.file.flush();
    csv.file.close();
    if (csv.info_written) {
      WriteRunInfo(csv);
    }
  }
  csv.file.clear();
}

}  // namespace

Result<CounterID> RegisterCounter(const char* name, CounterType type) {
  std::lock_guard lock(g_register_mutex);
  const size_t count = CounterCount();
  for (size_t i = 0; i < count; ++i) {
    if (std::strcmp(g_names[i].data(), name) == 0) {
      return static_cast<CounterID>(i);
    }
  }
  if (count >= kMaxCounters) {
    return Err<CounterID>(ErrorCategory::kRuntime,
                          std::format("no free counter slot for {}", name));
  }
  if (std::strlen(name) >= kNameCapacity) {
    return Err<CounterID>(
        ErrorCategory::kRuntime,
        std::format("the counter name {} is longer than {} characters", name, kNameCapacity - 1));
  }
  g_names[count] = MakeName(name);
  g_types[count] = type;
  g_count.store(count + 1, std::memory_order_release);
  return static_cast<CounterID>(count);
}

std::optional<CounterID> FindCounter(std::string_view name) {
  const size_t count = CounterCount();
  for (size_t i = 0; i < count; ++i) {
    if (name == g_names[i].data()) {
      return static_cast<CounterID>(i);
    }
  }
  return std::nullopt;
}

const char* GetCounterName(CounterID id) {
  auto idx = static_cast<size_t>(id);
  if (idx < CounterCount())
    return g_names[idx].data();
  return "unknown";
}

void SetCounter(CounterID id, i64 value) {
  const size_t idx = static_cast<size_t>(id);
  if (idx < kMaxCounters)
    g_counters[idx].store(value, std::memory_order_relaxed);
}

void IncrementCounter(CounterID id, i64 delta) {
  const size_t idx = static_cast<size_t>(id);
  if (idx < kMaxCounters)
    g_counters[idx].fetch_add(delta, std::memory_order_relaxed);
}

i64 GetCounter(CounterID id) {
  const size_t idx = static_cast<size_t>(id);
  return idx < kMaxCounters ? g_counters[idx].load(std::memory_order_relaxed) : 0;
}

void SnapshotFrameCounters() {
  const size_t count = CounterCount();
  for (size_t i = 0; i < count; ++i) {
    if (IsGauge(i)) {
      g_snapshot[i].store(g_counters[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
    } else {
      g_snapshot[i].store(g_counters[i].exchange(0, std::memory_order_relaxed),
                          std::memory_order_relaxed);
    }
  }
}

i64 GetCounterSnapshot(CounterID id) {
  const size_t idx = static_cast<size_t>(id);
  return idx < kMaxCounters ? g_snapshot[idx].load(std::memory_order_relaxed) : 0;
}

std::atomic<i64>& detail::FindCounterValue(std::string_view name) {
  const std::optional<CounterID> id = FindCounter(name);
  return id ? g_counters[static_cast<size_t>(*id)] : g_spare_counter;
}

void ResetCounters() {
  for (auto& c : g_counters)
    c.store(0, std::memory_order_relaxed);
  for (auto& s : g_snapshot)
    s.store(0, std::memory_order_relaxed);
}

void OpenCSVLog(const std::filesystem::path& path) {
  std::lock_guard lock(g_csv_mutex);
  CSVLog& csv = CSV();
  CloseCSVLogLocked(csv);
  csv.frames = 0;
  csv.columns = 0;
  csv.header_written = false;
  csv.overflow_warned = false;
  csv.info_path.clear();
  csv.setting_rows.clear();
  csv.info_text.clear();
  csv.info_written = false;

  if (path.empty())
    return;

  {
    std::lock_guard info_lock(g_run_info_mutex);
    RunInfoRows().clear();
  }
  csv.start_utc =
      std::format("{:%Y-%m-%dT%H:%M:%SZ}",
                  std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
  csv.info_path = path;
  csv.info_path += ".info";

  if (path.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  csv.file.open(path, std::ios::out | std::ios::trunc | std::ios::binary);
  if (!csv.file) {
    csv.file.clear();
    REXLOG_WARN("perf: failed to open CSV log at {}", rex::string::PathToUTF8(path));
    return;
  }
  g_csv_open.store(true, std::memory_order_release);
}

void WriteCSVLogRow() {
  if (!g_csv_open.load(std::memory_order_acquire))
    return;
  std::lock_guard lock(g_csv_mutex);
  CSVLog& csv = CSV();
  if (!csv.file.is_open())
    return;

  const size_t count = CounterCount();
  const bool first_frame = !csv.header_written;
  std::string row;
  if (first_frame) {
    csv.columns = count;
    csv.header_written = true;
    row = "frame_index";
    for (size_t i = 0; i < count; ++i) {
      row += ',';
      row += g_names[i].data();
    }
    row += '\n';
  } else if (count > csv.columns && !csv.overflow_warned) {
    csv.overflow_warned = true;
    std::string names;
    for (size_t i = csv.columns; i < count; ++i) {
      if (!names.empty())
        names += ", ";
      names += g_names[i].data();
    }
    REXLOG_WARN("perf: counters registered after the first frame are not in the CSV: {}", names);
  }

  std::format_to(std::back_inserter(row), "{}", csv.frames);
  for (size_t i = 0; i < csv.columns; ++i) {
    std::format_to(std::back_inserter(row), ",{}", g_snapshot[i].load(std::memory_order_relaxed));
  }
  row += '\n';
  csv.file.write(row.data(), static_cast<std::streamsize>(row.size()));

  if (++csv.frames % 60 == 0) {
    csv.file.flush();
  }
  if (first_frame) {
    WriteRunInfo(csv);
  }
}

void CloseCSVLog() {
  std::lock_guard lock(g_csv_mutex);
  CloseCSVLogLocked(CSV());
}

void SetRunInfo(std::string_view key, std::string_view value) {
  std::lock_guard lock(g_run_info_mutex);
  InfoRows& rows = RunInfoRows();
  for (auto& [row_key, row_value] : rows) {
    if (row_key == key) {
      row_value = value;
      return;
    }
  }
  rows.emplace_back(std::string(key), std::string(value));
}

namespace {

constinit std::atomic<RunLimitHandler> g_run_limit_handler{nullptr};
constinit detail::RunLimit g_run_limit{};
constinit bool g_run_limit_configured = false;

bool PrepareRunLimit() {
  if (!g_run_limit_configured) {
    PerfSettings& perf = GetPerfSettings();
    g_run_limit.Configure(perf.exit_after_seconds.Get(), perf.exit_after_frames.Get());
    g_run_limit_configured = true;
  }
  return g_run_limit.IsEnabled();
}

void CountRunFrame(u64 now_ns) {
  if (!g_run_limit.OnFrameEnd(now_ns))
    return;
  REXLOG_INFO("perf: run limit reached after {} frames and {:.1f} s", g_run_limit.GetFrames(),
              g_run_limit.GetElapsedSeconds());
  // The limit frame is the last CSV row. Shutdown frames are not measured.
  CloseCSVLog();
  if (const RunLimitHandler handler = g_run_limit_handler.load(std::memory_order_acquire)) {
    handler();
  }
}

}  // namespace

void SetRunLimitHandler(RunLimitHandler handler) {
  g_run_limit_handler.store(handler, std::memory_order_release);
}

bool IsGPUTimingRequested() {
  return GetPerfSettings().gpu_timing.Get();
}

namespace detail {

void OnRunFrameEnd() {
  if (!PrepareRunLimit())
    return;
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  CountRunFrame(
      static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count()));
}

void OnRunFrameEndAt(u64 now_ns) {
  if (PrepareRunLimit()) {
    CountRunFrame(now_ns);
  }
}

void ResetRunLimit() {
  g_run_limit = {};
  g_run_limit_configured = false;
}

bool HasRunLimitHandler() {
  return g_run_limit_handler.load(std::memory_order_acquire) != nullptr;
}

}  // namespace detail

}  // namespace rex::platform
