#include <rex/platform.h>

#if REX_PLATFORM_MAC

#include "vulkan_moltenvk.h"

#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <rex/platform/process.h>
#include <rex/platform/file.h>

#include "gpu/xenos/host/library_name.h"

namespace rex::gpu::vulkan {
namespace {

namespace fs = std::filesystem;

constexpr std::array<std::string_view, 2> kRootSuffixes = {".", "macOS"};
constexpr std::array<std::string_view, 3> kRootMarkers = {
    "lib/libvulkan.1.dylib", "Frameworks/vulkan.framework/vulkan", "lib/libMoltenVK.dylib"};
constexpr std::array<std::string_view, 4> kLoaderFiles = {
    "lib/libvulkan.1.dylib", "lib/libvulkan.dylib", "Frameworks/vulkan.framework/vulkan",
    "lib/libMoltenVK.dylib"};
constexpr std::array<std::string_view, 2> kSPIRVToolsFiles = {
    "lib/libSPIRV-Tools-shared.dylib", "Frameworks/libSPIRV-Tools-shared.dylib"};
constexpr std::array<std::string_view, 3> kICDFiles = {"share/vulkan/icd.d/MoltenVK_icd.json",
                                                       "Resources/vulkan/icd.d/MoltenVK_icd.json",
                                                       "vulkan/icd.d/MoltenVK_icd.json"};
constexpr std::array<std::string_view, 2> kSDKEnvironmentVariables = {"REX_VULKAN_SDK",
                                                                      "VULKAN_SDK"};
constexpr std::array<std::string_view, 2> kFallbackRoots = {"/usr/local", "/opt/homebrew"};
constexpr std::array<std::pair<std::string_view, std::string_view>, 3> kSubmissionVariables = {{
    {"MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS", "1"},
    {"MVK_CONFIG_VK_SEMAPHORE_SUPPORT_STYLE", "3"},
    {"MVK_CONFIG_PRESENT_WITH_COMMAND_BUFFER", "1"},
}};

bool PathExists(const fs::path& path) {
  std::error_code ec;
  return fs::exists(path, ec);
}

bool IsDirectory(const fs::path& path) {
  std::error_code ec;
  return fs::is_directory(path, ec);
}

void AppendUnique(std::vector<fs::path>& paths, const fs::path& path) {
  if (path.empty()) {
    return;
  }
  if (std::find(paths.begin(), paths.end(), path) == paths.end()) {
    paths.push_back(path);
  }
}

void AppendExisting(std::vector<fs::path>& paths, const fs::path& path) {
  if (PathExists(path)) {
    AppendUnique(paths, path);
  }
}

fs::path NormalizeSDKRoot(const fs::path& candidate) {
  if (candidate.empty()) {
    return {};
  }

  for (std::string_view suffix : kRootSuffixes) {
    fs::path root = suffix == "." ? candidate : candidate / suffix;
    for (std::string_view marker : kRootMarkers) {
      if (PathExists(root / marker)) {
        return root;
      }
    }
  }

  return {};
}

void AppendNormalizedRoot(std::vector<fs::path>& roots, const fs::path& candidate) {
  AppendUnique(roots, NormalizeSDKRoot(candidate));
}

void CollectExecutableRoots(std::vector<fs::path>& roots) {
  const fs::path executable_dir = rex::platform::GetExecutableFolder();
  if (executable_dir.empty()) {
    return;
  }

  AppendNormalizedRoot(roots, executable_dir);
  AppendNormalizedRoot(roots, executable_dir / "vulkan");

  // A project with a library folder has them in there, beside the loaded rexbase library.
  const fs::path library_folder = rex::platform::GetLibraryFolder();
  AppendNormalizedRoot(roots, library_folder / "vulkan");

  // The libraries of an installed SDK are in the lib folder of its prefix, which holds the loaded
  // rexbase library, wherever the executable is.
  const fs::path library_prefix = library_folder.parent_path();
  if (!library_prefix.empty()) {
    AppendNormalizedRoot(roots, library_prefix);
    AppendNormalizedRoot(roots, library_prefix / "vulkan");
  }

  const fs::path install_prefix = executable_dir.parent_path();
  if (!install_prefix.empty()) {
    AppendNormalizedRoot(roots, install_prefix);
    AppendNormalizedRoot(roots, install_prefix / "vulkan");
  }

  if (executable_dir.filename() == "MacOS") {
    const fs::path bundle_contents = executable_dir.parent_path();
    AppendNormalizedRoot(roots, bundle_contents);
    AppendNormalizedRoot(roots, bundle_contents / "Resources" / "vulkan");
  }
}

template <typename Candidates>
void AssignIfExists(fs::path& destination, const fs::path& root, const Candidates& candidates) {
  if (!destination.empty()) {
    return;
  }

  for (std::string_view relative_path : candidates) {
    fs::path candidate = root / relative_path;
    if (PathExists(candidate)) {
      destination = candidate;
      return;
    }
  }
}

std::vector<fs::path> CollectSDKRoots() {
  std::vector<fs::path> roots;

  CollectExecutableRoots(roots);

  for (std::string_view environment_variable : kSDKEnvironmentVariables) {
    auto sdk_root = rex::platform::GetEnvironmentValue(environment_variable);
    if (sdk_root && !sdk_root->empty()) {
      AppendNormalizedRoot(roots, *sdk_root);
    }
  }

  auto home = rex::platform::GetEnvironmentValue("HOME");
  if (home && !home->empty()) {
    fs::path user_sdk_dir = fs::path(*home) / "VulkanSDK";
    if (IsDirectory(user_sdk_dir)) {
      std::vector<fs::path> version_dirs;
      std::error_code ec;
      std::error_code list_ec;
      const fs::directory_iterator end;
      for (fs::directory_iterator it(user_sdk_dir, list_ec); !list_ec && it != end;
           it.increment(list_ec)) {
        const fs::directory_entry& entry = *it;
        if (entry.is_directory(ec)) {
          version_dirs.push_back(entry.path());
        }
      }
      std::sort(version_dirs.begin(), version_dirs.end(),
                [](const fs::path& a, const fs::path& b) { return a > b; });
      for (const fs::path& version_dir : version_dirs) {
        AppendNormalizedRoot(roots, version_dir);
      }
    }
  }

  for (std::string_view fallback_root : kFallbackRoots) {
    AppendNormalizedRoot(roots, fallback_root);
  }

  return roots;
}

void SetIfUnset(std::string_view name, const fs::path& value) {
  auto current = rex::platform::GetEnvironmentValue(name);
  if (!current || current->empty()) {
    rex::platform::SetEnvironmentValue(name, value.string());
  }
}

}  // namespace

MacOSVulkanRuntimePaths DetectMacOSVulkanRuntimePaths() {
  MacOSVulkanRuntimePaths paths;

  for (const std::filesystem::path& root : CollectSDKRoots()) {
    if (paths.sdk_root.empty()) {
      paths.sdk_root = root;
    }

    for (std::string_view loader_file : kLoaderFiles) {
      AppendExisting(paths.loader_candidates, root / loader_file);
    }

    AssignIfExists(paths.spirv_tools_library, root, kSPIRVToolsFiles);
    AssignIfExists(paths.moltenvk_icd, root, kICDFiles);
  }

  return paths;
}

void ConfigureMacOSVulkanEnvironment(const MacOSVulkanRuntimePaths& paths) {
  if (!paths.sdk_root.empty()) {
    SetIfUnset("VULKAN_SDK", paths.sdk_root);
  }
  if (!paths.moltenvk_icd.empty()) {
    SetIfUnset("VK_DRIVER_FILES", paths.moltenvk_icd);
    SetIfUnset("VK_ICD_FILENAMES", paths.moltenvk_icd);
  }
}

void ConfigureMoltenVKSubmission() {
  for (const auto& [name, value] : kSubmissionVariables) {
    SetIfUnset(name, value);
  }
}

Result<std::filesystem::path> LoadMacOSVulkanLoader(const MacOSVulkanRuntimePaths& paths,
                                                    rex::platform::DynamicLibrary& loader) {
  std::vector<std::filesystem::path> candidates = paths.loader_candidates;
  candidates.emplace_back(kVulkanLoader);
  candidates.emplace_back("libvulkan.dylib");
  candidates.emplace_back("libMoltenVK.dylib");

  std::string tried;
  for (const std::filesystem::path& candidate : candidates) {
    if (loader.Load(candidate)) {
      return candidate;
    }
    tried += std::format(" {}", candidate.string());
  }
  return Err<std::filesystem::path>(
      ErrorCategory::kRuntime,
      std::format("no Vulkan runtime loads on macOS, these were tried:{}", tried));
}

}  // namespace rex::gpu::vulkan

#endif  // REX_PLATFORM_MAC
