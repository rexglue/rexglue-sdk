/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <system_error>

#include <format>

#include <rex/filesystem/mount.h>
#include <rex/filesystem/file_system.h>
#include <rex/filesystem/stfs.h>
#include <rex/kernel/types/content.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/kernel/module.h>
#include <rex/string/text.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/object_pin.h>
#include <rex/kernel/object/object_table.h>
#include <rex/xam/app_manager.h>
#include <rex/xam/device.h>
#include <rex/xam/user_profile.h>
#include <rex/kernel/object/file_object.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object.h>

#include "xam/content_manager.h"
#include <rex/kernel/types/xex.h>
#include <rex/xam/title_lifecycle.h>
#include <rex/filesystem/file_system_factory.h>

namespace rex::xam {

ContentPackage::ContentPackage(filesystem::IFileSystem& file_system, u32 device_index,
                               const std::string_view root_name,
                               const kernel::XCONTENT_AGGREGATE_DATA& data,
                               const std::filesystem::path& package_path)
    : file_system_(file_system), root_name_(root_name), package_path_(package_path), license_(0) {
  device_path_ = std::format("\\Device\\Content\\{0}\\", device_index);
  content_data_ = data;

  auto* fs = &file_system_;
  std::error_code ec;
  const bool folder = std::filesystem::is_directory(package_path, ec);
  filesystem::MountEntry entry;
  entry.path = device_path_;
  entry.type = folder ? filesystem::ProviderType::kHostDirectory : filesystem::ProviderType::kSTFS;
  entry.source = package_path;
  entry.flags = filesystem::MountFlags::kSTFS |
                (folder ? filesystem::MountFlags::kWritable : filesystem::MountFlags::kNone);
  if (auto mounted = fs->Mount(entry); !mounted) {
    REXSYS_WARN("content package '{}' is not mounted, {}", rex::string::PathToUTF8(package_path),
                mounted.error().message);
  }
  if (auto linked = fs->AddSymbolicLink(root_name_ + ":", device_path_); !linked) {
    REXSYS_WARN("content root '{}:' is not linked, {}", root_name_, linked.error().message);
  }
}

ContentPackage::~ContentPackage() {
  log::RunAndLogExceptions(log::system, [this] {
    auto* fs = &file_system_;
    if (auto unlinked = fs->RemoveSymbolicLink(root_name_ + ":"); !unlinked) {
      REXSYS_DEBUG("{}", unlinked.error().message);
    }
    if (auto unmounted = fs->Unmount(device_path_); !unmounted) {
      REXSYS_DEBUG("{}", unmounted.error().message);
    }
  });
}

void ContentPackage::LoadPackageLicenseMask(const std::filesystem::path& header_path) {
  std::error_code exists_ec;
  if (!std::filesystem::exists(header_path, exists_ec)) {
    if (exists_ec) {
      REXSYS_WARN("content header '{}' is not checked, {}", rex::string::PathToUTF8(header_path),
                  exists_ec.message());
    }
    return;
  }

  std::ifstream file(header_path, std::ios::binary);
  if (!file) {
    return;
  }

  std::error_code ec;
  auto file_size = std::filesystem::file_size(header_path, ec);
  if (ec || file_size < sizeof(kernel::XCONTENT_AGGREGATE_DATA) + sizeof(license_)) {
    return;
  }

  file.seekg(sizeof(kernel::XCONTENT_AGGREGATE_DATA));
  file.read(reinterpret_cast<char*>(&license_), sizeof(license_));
}

namespace {

constexpr std::string_view kGameUserContentDirName = "profile";

bool IsContentFileName(std::string_view name) {
  constexpr std::string_view kRefused = ":<>\"|?*\\/";
  return !name.empty() && name.back() != '.' && name.back() != ' ' &&
         std::ranges::none_of(name, [&](char c) {
           return static_cast<u8>(c) < 0x20 || c == 0x7F || kRefused.contains(c);
         });
}

bool IsSamePackagePath(const std::filesystem::path& left, const std::filesystem::path& right) {
  return rex::string::utf8_equal_ignore_case(rex::string::PathToUTF8(left),
                                             rex::string::PathToUTF8(right));
}

}  // namespace

ContentManager::ContentManager(const XAMTitle& title, rex::xam::UserProfile& user_profile)
    : title_(title), root_path_(title.user_data_root), user_profile_(user_profile) {}

ContentManager::~ContentManager() = default;

std::filesystem::path ContentManager::ResolvePackageRoot(u64 xuid,
                                                         rex::kernel::XContentType content_type,
                                                         u32 title_id) const {
  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }
  auto xuid_str = std::format("{:016X}", xuid);
  auto title_id_str = std::format("{:08X}", title_id);
  auto content_type_str = std::format("{:08X}", static_cast<u32>(content_type));

  // Layout is content_root/xuid/title_id/content_type/
  return detail::ResolveChain(root_path_, xuid_str, title_id_str, content_type_str);
}

std::filesystem::path ContentManager::ResolvePackagePath(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  if (!IsContentFileName(data.GetFileName())) {
    return {};
  }

  u64 used_xuid =
      (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;

  if (data.content_type == rex::kernel::XContentType::kMarketplaceContent) {
    used_xuid = 0;
  }

  auto package_root = ResolvePackageRoot(used_xuid, data.content_type, data.title_id);
  return rex::platform::ResolveEntryCase(package_root, data.GetFileName());
}

std::filesystem::path ContentManager::ResolvePackageHeaderPath(
    const std::string_view file_name, u64 xuid, u32 title_id,
    rex::kernel::XContentType content_type) const {
  if (!IsContentFileName(file_name)) {
    return {};
  }

  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }

  if (content_type == rex::kernel::XContentType::kMarketplaceContent) {
    xuid = 0;
  }

  auto xuid_str = std::format("{:016X}", xuid);
  auto title_id_str = std::format("{:08X}", title_id);
  auto content_type_str = std::format("{:08X}", static_cast<u32>(content_type));
  std::string final_name = std::string(file_name) + ".header";

  // Layout is content_root/xuid/title_id/Headers/content_type/filename.header
  return detail::ResolveChain(root_path_, xuid_str, title_id_str, detail::kGameContentHeaderDirName,
                              content_type_str, final_name);
}

std::filesystem::path ContentManager::ResolveHeaderPathFor(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  const u64 used_xuid =
      (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;
  return ResolvePackageHeaderPath(data.GetFileName(), used_xuid, data.title_id, data.content_type);
}

std::vector<kernel::XCONTENT_AGGREGATE_DATA> ContentManager::ListContent(
    u32 device_id, u64 xuid, rex::kernel::XContentType content_type, u32 title_id) {
  std::vector<kernel::XCONTENT_AGGREGATE_DATA> result;

  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }

  WaitForInstalls();
  auto package_root = ResolvePackageRoot(xuid, content_type, title_id);
  std::error_code ec;
  std::error_code list_ec;
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator it(package_root, list_ec); !list_ec && it != end;
       it.increment(list_ec)) {
    const std::filesystem::directory_entry& child = *it;
    if (!child.is_directory(ec)) {
      continue;
    }
    const std::filesystem::path name = child.path().filename();
    if (!IsContentEnabled(title_id, content_type, rex::string::PathToUTF8(name))) {
      continue;
    }

    kernel::XCONTENT_AGGREGATE_DATA content_data{};
    if (auto header =
            ReadContentHeaderFile(rex::string::PathToUTF8(name), xuid, title_id, content_type)) {
      result.emplace_back(*header);
    } else {
      content_data.device_id = device_id;
      content_data.content_type = content_type;
      content_data.SetDisplayName(rex::string::PathToUTF16(name));
      content_data.SetFileName(rex::string::PathToUTF8(name));
      content_data.title_id = title_id;
      content_data.xuid = xuid;
      result.emplace_back(content_data);
    }
  }
  if (list_ec && list_ec != std::errc::no_such_file_or_directory &&
      list_ec != std::errc::not_a_directory) {
    REXSYS_WARN("content listing of '{}' stopped, {}", rex::string::PathToUTF8(package_root),
                list_ec.message());
  }

  return result;
}

std::unique_ptr<ContentPackage> ContentManager::ResolvePackage(
    const std::string_view root_name, u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  std::error_code ec;
  if (!std::filesystem::exists(package_path, ec)) {
    if (ec) {
      REXSYS_WARN("content package '{}' is not checked, {}", rex::string::PathToUTF8(package_path),
                  ec.message());
    }
    return nullptr;
  }
  if (const std::optional<std::filesystem::path> source = FindInPlaceSource(xuid, data)) {
    if (!std::filesystem::exists(*source, ec)) {
      if (ec) {
        REXSYS_WARN("content source '{}' is not checked, {}", rex::string::PathToUTF8(*source),
                    ec.message());
      }
      return nullptr;
    }
    package_path = *source;
  }
  auto package = std::make_unique<ContentPackage>(title_.file_system, ++device_count_, root_name,
                                                  data, package_path);
  return package;
}

bool ContentManager::HasContent(u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  const std::filesystem::path path = ResolvePackagePath(xuid, data);
  if (path.empty()) {
    return false;
  }
  WaitForInstall(path);
  const u32 title_id =
      data.title_id == kernel::kRunningTitleID ? GetTitleID() : static_cast<u32>(data.title_id);
  if (!IsContentEnabled(title_id, data.content_type, data.GetFileName())) {
    return false;
  }
  std::error_code ec;
  const bool found = std::filesystem::exists(path, ec);
  if (ec) {
    REXSYS_WARN("content package '{}' is not checked, {}", rex::string::PathToUTF8(path),
                ec.message());
    return false;
  }
  return found;
}

Result<void> ContentManager::WriteContentHeaderFile(u64 xuid, kernel::XCONTENT_AGGREGATE_DATA data,
                                                    u32 license_mask) {
  if (data.title_id == static_cast<u32>(-1)) {
    data.title_id = this->GetTitleID();
  }
  if (data.xuid == static_cast<u64>(-1)) {
    data.xuid = xuid;
  }
  auto header_path = ResolveHeaderPathFor(xuid, data);
  if (header_path.empty()) {
    return Err(kernel::XResultError(kernel::X_ERROR_INVALID_PARAMETER));
  }
  auto parent_path = header_path.parent_path();

  std::error_code ec;
  if (!std::filesystem::exists(parent_path, ec) && !ec) {
    std::filesystem::create_directories(parent_path, ec);
  }
  if (ec) {
    return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
  }

  std::vector<u8> header(sizeof(kernel::XCONTENT_AGGREGATE_DATA) +
                         (license_mask != 0 ? sizeof(license_mask) : 0));
  std::memcpy(header.data(), &data, sizeof(kernel::XCONTENT_AGGREGATE_DATA));
  if (license_mask != 0) {
    std::memcpy(header.data() + sizeof(kernel::XCONTENT_AGGREGATE_DATA), &license_mask,
                sizeof(license_mask));
  }
  if (!platform::WriteHostFile(header_path, header)) {
    return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  return Ok();
}

Result<kernel::XCONTENT_AGGREGATE_DATA> ContentManager::ReadContentHeaderFile(
    const std::string_view file_name, u64 xuid, u32 title_id,
    rex::kernel::XContentType content_type) const {
  WaitForInstalls();
  auto header_file_path = ResolvePackageHeaderPath(file_name, xuid, title_id, content_type);
  if (header_file_path.empty()) {
    return Err<kernel::XCONTENT_AGGREGATE_DATA>(
        kernel::XResultError(kernel::X_ERROR_INVALID_PARAMETER));
  }
  constexpr u32 kHeaderSize = sizeof(kernel::XCONTENT_AGGREGATE_DATA);

  std::error_code ec;
  if (!std::filesystem::exists(header_file_path, ec)) {
    return Err<kernel::XCONTENT_AGGREGATE_DATA>(
        kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }

  std::ifstream file(header_file_path, std::ios::binary);
  if (!file) {
    return Err<kernel::XCONTENT_AGGREGATE_DATA>(
        kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }

  std::array<u8, kHeaderSize> buffer;
  if (!file.read(reinterpret_cast<char*>(buffer.data()), kHeaderSize)) {
    return Err<kernel::XCONTENT_AGGREGATE_DATA>(
        kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }

  kernel::XCONTENT_AGGREGATE_DATA data;
  std::memcpy(&data, buffer.data(), buffer.size());
  return data;
}

Result<void> ContentManager::CreateContent(const std::string_view root_name, u64 xuid,
                                           const kernel::XCONTENT_AGGREGATE_DATA& data) {
  std::filesystem::path package_path = ResolvePackagePath(xuid, data);
  if (package_path.empty()) {
    return Err(kernel::XResultError(kernel::X_ERROR_INVALID_PARAMETER));
  }
  REX_TRY_VOID(BeginOpen(root_name, package_path));
  const rex::ScopeGuard end_open([this, root_name] { EndOpen(root_name); });
  package_path = ResolvePackagePath(xuid, data);

  std::error_code ec;
  const bool exists = std::filesystem::exists(package_path, ec);
  if (ec) {
    return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
  }
  if (exists) {
    return Err(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
  }
  if (!std::filesystem::create_directories(package_path, ec) || ec) {
    return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
  }
  auto package = ResolvePackage(root_name, xuid, data);
  REX_ASSERT(package != nullptr);

  {
    std::lock_guard lock(mutex_);
    open_packages_.emplace(string::StringKeyIgnoreCase::Create(root_name), std::move(package));
  }
  return Ok();
}

Result<u32> ContentManager::OpenContent(const std::string_view root_name, u64 xuid,
                                        const kernel::XCONTENT_AGGREGATE_DATA& data) {
  std::filesystem::path package_path = ResolvePackagePath(xuid, data);
  if (package_path.empty()) {
    return Err<u32>(kernel::XResultError(kernel::X_ERROR_INVALID_PARAMETER));
  }
  REX_TRY_VOID(BeginOpen(root_name, package_path));
  const rex::ScopeGuard end_open([this, root_name] { EndOpen(root_name); });
  package_path = ResolvePackagePath(xuid, data);

  const u32 title_id =
      data.title_id == kernel::kRunningTitleID ? GetTitleID() : static_cast<u32>(data.title_id);
  std::error_code ec;
  if (!std::filesystem::exists(package_path, ec) ||
      !IsContentEnabled(title_id, data.content_type, data.GetFileName())) {
    return Err<u32>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  auto package = ResolvePackage(root_name, xuid, data);
  if (!package) {
    return Err<u32>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  package->LoadPackageLicenseMask(ResolveHeaderPathFor(xuid, data));
  const u32 license = package->GetPackageLicense();

  {
    std::lock_guard lock(mutex_);
    open_packages_.emplace(string::StringKeyIgnoreCase::Create(root_name), std::move(package));
  }
  return license;
}

Result<void> ContentManager::CloseContent(const std::string_view root_name) {
  std::string open_root_name;
  {
    std::lock_guard lock(mutex_);
    auto it = open_packages_.find(string::StringKeyIgnoreCase(root_name));
    if (it == open_packages_.end()) {
      return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }
    open_root_name = it->first.GetView();
  }
  CloseOpenedFilesFromContent(open_root_name);
  DetachPackage(open_root_name);
  return Ok();
}

Result<std::vector<u8>> ContentManager::GetContentThumbnail(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  if (package_path.empty()) {
    return Err<std::vector<u8>>(kernel::XResultError(kernel::X_ERROR_INVALID_PARAMETER));
  }
  auto thumb_path = package_path / detail::kThumbnailFileName;
  std::unique_lock lock(mutex_);
  install_done_.wait(lock, [&] { return !IsInstalling(package_path); });
  std::error_code ec;
  if (std::filesystem::exists(thumb_path, ec)) {
    return platform::ReadHostFile(thumb_path);
  } else {
    return Err<std::vector<u8>>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
}

Result<void> ContentManager::SetContentThumbnail(u64 xuid,
                                                 const kernel::XCONTENT_AGGREGATE_DATA& data,
                                                 std::vector<u8> buffer) {
  auto package_path = ResolvePackagePath(xuid, data);
  if (package_path.empty()) {
    return Err(kernel::XResultError(kernel::X_ERROR_INVALID_PARAMETER));
  }
  std::unique_lock lock(mutex_);
  install_done_.wait(lock, [&] { return !IsInstalling(package_path); });
  std::error_code ec;
  std::filesystem::create_directories(package_path, ec);
  if (ec) {
    return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
  }
  if (std::filesystem::exists(package_path, ec)) {
    auto thumb_path = package_path / detail::kThumbnailFileName;
    if (!platform::WriteHostFile(thumb_path, buffer)) {
      return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
    }
    return Ok();
  } else {
    return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
}

Result<void> ContentManager::DeleteContent(u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  if (package_path.empty()) {
    return Err(kernel::XResultError(kernel::X_ERROR_INVALID_PARAMETER));
  }
  u64 used_xuid =
      (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;
  auto header_path =
      ResolvePackageHeaderPath(data.GetFileName(), used_xuid, data.title_id, data.content_type);
  const std::filesystem::path manifest_path = ResolveManifestPath(used_xuid, data);
  const u32 title_id =
      data.title_id == kernel::kRunningTitleID ? GetTitleID() : static_cast<u32>(data.title_id);

  std::vector<std::string> warnings;
  {
    const rex::ScopeGuard log_warnings([&warnings] { detail::LogWarnings(warnings); });
    std::unique_lock lock(mutex_);
    install_done_.wait(lock, [&] { return !IsInstalling(package_path); });

    if (IsContentOpen(data) || IsOpening(package_path)) {
      return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
    }

    std::error_code ec;
    auto dir_removed = std::filesystem::remove_all(package_path, ec);
    if (ec ||
        std::filesystem::status(package_path, ec).type() != std::filesystem::file_type::not_found) {
      return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
    }

    std::error_code ec2;
    bool header_removed = std::filesystem::remove(header_path, ec2);
    std::filesystem::remove(manifest_path, ec2);

    std::vector<EnableEntry>& entries = LoadEnableEntriesLocked(warnings);
    const std::string file_name = data.GetFileName();
    if (std::erase_if(entries, [&](const EnableEntry& entry) {
          return entry.title_id == title_id && entry.content_type == data.content_type &&
                 entry.file_name == file_name;
        }) != 0) {
      SaveEnableEntriesLocked(warnings);
    }

    if (dir_removed == 0 && !header_removed) {
      return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }
  }
  NotifyContentChanged();
  return Ok();
}

std::filesystem::path ContentManager::GetUserContentPath() {
  auto title_id = std::format("{:08X}", this->GetTitleID());
  auto user_name = rex::string::to_path(user_profile_.GetName());

  return root_path_ / title_id / kGameUserContentDirName / user_name;
}

std::unique_ptr<ContentPackage> ContentManager::DetachPackage(const std::string_view root_name) {
  std::lock_guard lock(mutex_);
  auto it = open_packages_.find(string::StringKeyIgnoreCase(root_name));
  if (it == open_packages_.end()) {
    return nullptr;
  }
  std::unique_ptr<ContentPackage> package = std::move(it->second);
  open_packages_.erase(it);
  return package;
}

void ContentManager::WaitForInstall(const std::filesystem::path& install_path) const {
  std::unique_lock lock(mutex_);
  install_done_.wait(lock, [&] { return !IsInstalling(install_path); });
}

void ContentManager::WaitForInstalls() const {
  std::unique_lock lock(mutex_);
  install_done_.wait(lock, [&] { return installing_.empty(); });
}

bool ContentManager::IsInstalling(const std::filesystem::path& install_path) const {
  return std::ranges::any_of(installing_, [&install_path](const std::filesystem::path& installing) {
    return IsSamePackagePath(installing, install_path);
  });
}

bool ContentManager::IsOpening(const std::filesystem::path& package_path) const {
  return std::ranges::any_of(opening_, [&package_path](const OpeningEntry& opening) {
    return IsSamePackagePath(opening.package_path, package_path);
  });
}

Result<void> ContentManager::BeginOpen(const std::string_view root_name,
                                       const std::filesystem::path& package_path) {
  std::unique_lock lock(mutex_);
  install_done_.wait(lock, [&] { return !IsInstalling(package_path); });
  if (open_packages_.count(string::StringKeyIgnoreCase(root_name)) ||
      std::ranges::any_of(opening_, [root_name](const OpeningEntry& opening) {
        return rex::string::utf8_equal_ignore_case(opening.root_name, root_name);
      })) {
    return Err(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
  }
  opening_.push_back({std::string(root_name), package_path});
  return Ok();
}

void ContentManager::EndOpen(const std::string_view root_name) {
  std::lock_guard lock(mutex_);
  std::erase_if(opening_, [root_name](const OpeningEntry& opening) {
    return rex::string::utf8_equal_ignore_case(opening.root_name, root_name);
  });
}

bool ContentManager::IsContentOpen(const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  return std::any_of(open_packages_.cbegin(), open_packages_.cend(), [&data](const auto& content) {
    return data == content.second->GetPackageContentData();
  });
}

void ContentManager::CloseOpenedFilesFromContent(const std::string_view root_name) {
  const std::optional<std::string> resolved_path =
      title_.file_system.FindSymbolicLink(std::string(root_name) + ':');
  if (!resolved_path || resolved_path->empty()) {
    return;
  }

  const auto is_separator = [](char c) { return c == '\\' || c == '/'; };
  const std::string_view root = *resolved_path;
  const std::vector<kernel::Pinned<kernel::IOpenedFile>> all_files_handles =
      title_.objects.GetAll<kernel::IOpenedFile>();
  for (const kernel::Pinned<kernel::IOpenedFile>& file : all_files_handles) {
    const std::string file_path = file->GetAbsolutePath();
    if (!rex::string::utf8_starts_with_ignore_case(file_path, root)) {
      continue;
    }
    const std::string_view rest = std::string_view(file_path).substr(root.size());
    if (rest.empty() || is_separator(rest.front()) || is_separator(root.back())) {
      if (file.GetHandle()) {
        kernel::CloseOwned(title_.objects, file.GetHandle());
      }
    }
  }
}

Result<u32> ContentManager::GetContentDeviceID(const std::string_view root_name) const {
  std::lock_guard lock(mutex_);
  auto it = open_packages_.find(string::StringKeyIgnoreCase(root_name));
  if (it == open_packages_.end()) {
    return Err<u32>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  return it->second->GetPackageContentData().device_id;
}

u32 ContentManager::GetTitleID() const {
  auto module =
      title_.objects.Get<kernel::ILoadedModule>(title_.modules.GetExecutable().value_or(0));
  REX_ASSERT(module);

  kernel::XEXOptExecutionInfo* exec_info = 0;
  module->GetOptHeader(kernel::kXEXHeaderExecutionInfo, &exec_info);

  if (exec_info) {
    return exec_info->title_id;
  }

  return 0;
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> ContentManager::GetTitleXDBF() const {
  auto module =
      title_.objects.Get<kernel::ILoadedModule>(title_.modules.GetExecutable().value_or(0));
  REX_ASSERT(module);
  return GetModuleXDBF(*module);
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> ContentManager::GetModuleXDBF(
    const kernel::ILoadedModule& exec_module) const {
  u32 resource_data = 0;
  u32 resource_size = 0;
  if (kernel::XSUCCEEDED(exec_module.GetSection(std::format("{:08X}", exec_module.GetTitleID()),
                                                &resource_data, &resource_size))) {
    return title_.file_system_factory.OpenXDBF(title_.membase.TranslateVirtual(resource_data),
                                               resource_size);
  }
  return title_.file_system_factory.OpenXDBF(nullptr, resource_size);
}

}  // namespace rex::xam
