#include <rex/platform/file.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <system_error>

#include <rex/string/text.h>

#include "base/platform/host_file_sync.h"
#include "base/platform/program_name.h"
#if REX_PLATFORM_ANDROID
#include "base/platform/document_android.h"
#endif

namespace rex::platform {

namespace {

Error IOError(std::string_view what, const std::filesystem::path& path) {
  return Error(ErrorCategory::kIO, std::format("{} '{}'", what, string::PathToUTF8(path)));
}

}  // namespace

std::filesystem::path GetExecutableFolder() {
  return GetExecutablePath().parent_path();
}

namespace detail {

std::string GetProgramName() {
#if REX_PLATFORM_ANDROID
  if (IsPackagedApp()) {
    // The zygote writes the package name over the first argument of an app process.
    std::string name;
    std::getline(std::ifstream("/proc/self/cmdline", std::ios::binary), name, '\0');
    name = name.substr(0, name.find(':'));
    if (!name.empty()) {
      return name;
    }
  }
#endif
  return string::PathToUTF8(GetExecutablePath().stem());
}

std::filesystem::path GetProgramRoot() {
  std::filesystem::path root = GetAppRoot(GetProgramName());
  return root.empty() ? GetExecutableFolder() : root;
}

}  // namespace detail

std::filesystem::path GetAppRoot(std::string_view app_name) {
  std::filesystem::path folder = GetExecutableFolder();
  if (!IsPackagedApp() && IsDirectoryWritable(folder)) {
    return folder;
  }
  return GetUserConfigFolder(app_name);
}

bool IsReservedDeviceName(std::string_view stem) {
  while (!stem.empty() && stem.back() == ' ') {
    stem.remove_suffix(1);
  }
  for (const std::string_view name : {"CON", "PRN", "AUX", "NUL"}) {
    if (string::utf8_equal_ignore_case(stem, name)) {
      return true;
    }
  }
  if (stem.size() == 4 && stem[3] >= '1' && stem[3] <= '9') {
    return string::utf8_equal_ignore_case(stem.substr(0, 3), "COM") ||
           string::utf8_equal_ignore_case(stem.substr(0, 3), "LPT");
  }
  return false;
}

std::string SanitizeFolderName(std::string_view name, std::string_view fallback) {
  std::string out;
  for (const char c : name) {
    if (static_cast<u8>(c) < 0x20 ||
        std::string_view("/\\:<>\"|?*").find(c) != std::string_view::npos) {
      continue;
    }
    out += c;
  }
  const size_t first = out.find_first_not_of(" .");
  if (first == std::string::npos) {
    return std::string(fallback);
  }
  out = out.substr(first, out.find_last_not_of(" .") - first + 1);
  const size_t stem_end = out.find('.');
  if (IsReservedDeviceName(std::string_view(out).substr(0, stem_end))) {
    out.insert(stem_end == std::string::npos ? out.size() : stem_end, 1, '_');
  }
  return out;
}

bool IsContentURI([[maybe_unused]] const std::filesystem::path& path) {
#if REX_PLATFORM_ANDROID
  return path.native().starts_with("content://");
#else
  return false;
#endif
}

Result<HostFileInfo> GetHostFileInfo(const std::filesystem::path& path) {
#if REX_PLATFORM_ANDROID
  if (IsContentURI(path)) {
    return detail::GetDocumentInfo(path);
  }
#endif
  std::error_code ec;
  const std::filesystem::file_status status = std::filesystem::status(path, ec);
  if (!std::filesystem::exists(status)) {
    return Err<HostFileInfo>(IOError("cannot find", path));
  }
  HostFileInfo info{.name = string::PathToUTF8(path.filename()),
                    .is_directory = std::filesystem::is_directory(status)};
  if (!info.is_directory) {
    info.size = std::filesystem::file_size(path, ec);
    if (ec) {
      return Err<HostFileInfo>(IOError("cannot size", path));
    }
  }
  return info;
}

Result<std::vector<u8>> ReadHostFile(const std::filesystem::path& path, u64 offset, u64 length) {
#if REX_PLATFORM_ANDROID
  if (IsContentURI(path)) {
    return detail::ReadDocument(path, offset, length);
  }
#endif
  std::ifstream stream(path, std::ios::binary | std::ios::ate);
  if (!stream) {
    return Err<std::vector<u8>>(IOError("cannot open", path));
  }
  const std::streamoff end = stream.tellg();
  if (end < 0) {
    return Err<std::vector<u8>>(IOError("cannot size", path));
  }
  const u64 size = static_cast<u64>(end);
  if (offset > size) {
    return Err<std::vector<u8>>(IOError("offset is past the end of", path));
  }
  const u64 available = size - offset;
  const u64 count = length == 0 ? available : std::min(length, available);
  std::vector<u8> bytes(static_cast<size_t>(count));
  if (bytes.empty()) {
    return bytes;
  }
  stream.seekg(static_cast<std::streamoff>(offset));
  if (!stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(count))) {
    return Err<std::vector<u8>>(IOError("cannot read", path));
  }
  return bytes;
}

namespace {

Result<void> ReplaceWithData(const std::filesystem::path& path, std::span<const u8> data,
                             bool to_disk) {
#if REX_PLATFORM_ANDROID
  if (IsContentURI(path)) {
    return detail::WriteDocument(path, data);
  }
#endif
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      return Err(IOError("cannot create the folder of", path));
    }
  }
  static std::atomic<u32> counter{0};
  std::filesystem::path temp = path;
  temp += std::format(".{}.{}.tmp", detail::GetHostProcessId(), counter.fetch_add(1));
  const auto remove_temp = [&temp] {
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
  };
  {
    std::ofstream stream(temp, std::ios::binary | std::ios::trunc);
    if (!stream) {
      return Err(IOError("cannot open", temp));
    }
    if (!data.empty() && !stream.write(reinterpret_cast<const char*>(data.data()),
                                       static_cast<std::streamsize>(data.size()))) {
      stream.close();
      remove_temp();
      return Err(IOError("cannot write", temp));
    }
    stream.close();
    if (!stream) {
      remove_temp();
      return Err(IOError("cannot flush", temp));
    }
  }
  if (to_disk && !detail::FlushHostFile(temp)) {
    remove_temp();
    return Err(IOError("cannot flush", temp));
  }
  ec = detail::ReplaceHostFile(temp, path, to_disk);
  if (ec) {
    remove_temp();
    return Err(ErrorCategory::kIO, std::format("cannot replace '{}', {} ({})",
                                               string::PathToUTF8(path), ec.message(), ec.value()));
  }
  return Ok();
}

}  // namespace

Result<void> WriteHostFile(const std::filesystem::path& path, std::span<const u8> data) {
  return ReplaceWithData(path, data, false);
}

namespace detail {

Result<void> WriteHostFileToDisk(const std::filesystem::path& path, std::string_view text) {
  return ReplaceWithData(
      path, std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size()), true);
}

}  // namespace detail

Result<void> WriteHostFile(const std::filesystem::path& path, std::string_view text) {
  return WriteHostFile(path,
                       std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size()));
}

std::filesystem::path ResolveEntryCase(const std::filesystem::path& parent, std::string_view name) {
  std::error_code ec;
  std::filesystem::path exact = parent / string::to_path(name);
  if (std::filesystem::exists(std::filesystem::symlink_status(exact, ec))) {
    return exact;
  }
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator it(parent, ec); !ec && it != end; it.increment(ec)) {
    if (string::utf8_equal_ignore_case(string::PathToUTF8(it->path().filename()), name)) {
      return it->path();
    }
  }
  return exact;
}

bool OpenStorageFile(std::fstream& file, const std::filesystem::path& path) {
  std::error_code ec;
  const bool exists = std::filesystem::exists(path, ec);
  if (ec) {
    return false;
  }
  if (!exists) {
    std::ofstream create(path, std::ios::binary);
  }
  file.open(path, std::ios::in | std::ios::out | std::ios::binary);
  return file.is_open();
}

size_t ReadStorageFile(std::fstream& file, void* data, size_t size) {
  file.read(static_cast<char*>(data), static_cast<std::streamsize>(size));
  return static_cast<size_t>(file.gcount());
}

void AppendStorageFile(std::fstream& file, const void* data, size_t size) {
  file.seekp(0, std::ios::end);
  file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
}

void ResetStorageFile(std::fstream& file, const std::filesystem::path& path, u64 length) {
  file.close();
  std::error_code error;
  std::filesystem::resize_file(path, length, error);
  file.open(path, std::ios::in | std::ios::out | std::ios::binary);
  file.seekp(0, std::ios::end);
}

}  // namespace rex::platform
