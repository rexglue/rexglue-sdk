#include "manifest.h"

#include "config_keys.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <toml++/toml.hpp>

#include <rex/logging/log_category.h>
#include "codegen_categories.h"
#include <rex/platform/file.h>
#include <rex/string/text.h>
#include <rex/string/path.h>

namespace rex::codegen {

std::string CanonicalizeModuleGuestPath(std::string_view path, std::string_view project_name) {
  std::string guest_path = rex::string::NormalizeGuestPath(path);

  if (!project_name.empty()) {
    std::string lower_project(project_name);
    std::transform(lower_project.begin(), lower_project.end(), lower_project.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string project_assets_prefix = lower_project + "/assets/";
    if (guest_path.rfind(project_assets_prefix, 0) == 0) {
      guest_path.erase(0, project_assets_prefix.size());
    }
  }

  return guest_path;
}

namespace {

bool IsValidProjectName(std::string_view name) {
  if (name.empty())
    return false;
  if (!(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_')) {
    return false;
  }
  return std::all_of(name.begin(), name.end(),
                     [](unsigned char c) { return std::isalnum(c) || c == '_'; });
}

/** The most variants a manifest holds. The hook macros of the SDK loop over up to 8 names. */
constexpr size_t kMaxVariants = 8;

/**
 * True when a variant name is reserved or a compiler defines it as a macro. The name is written
 * into rex_variants.h and into macro arguments, where such a name would expand.
 *
 * @param name The variant name.
 * @return True when the name cannot name a variant.
 */
bool IsUnusableVariantName(std::string_view name) {
  constexpr std::array kPredefined = {"linux", "unix", "i386", "sun",   "sparc",    "mips",
                                      "vax",   "near", "far",  "small", "interface"};
  return name.starts_with('_') || std::ranges::find(kPredefined, name) != kPredefined.end();
}

/** Top level keys that hold guest addresses. A manifest with variants refuses them. */
constexpr std::array kAddressKeys = {"functions",
                                     "switch_tables",
                                     "midasm_hook",
                                     "invalid_instructions",
                                     "shim",
                                     "setjmp_address",
                                     "longjmp_address",
                                     "function_table_base",
                                     "addresses",
                                     "mmio"};

/** The keys of the `[shaders]` section, in the order the error message lists them. */
constexpr std::string_view kShadersKeys[] = {"dxc_directory", "include_directories", "input",
                                             "layout",        "out_directory_path",  "targets"};

bool ReadShadersString(const toml::table& section, std::string_view key, std::string& out,
                       const std::string& path) {
  const auto* node = section.get(key);
  if (!node) {
    return true;
  }
  const auto value = node->value<std::string>();
  if (!value) {
    REXCG_FAIL(false, "Manifest [shaders].{} must be a string: {}", key, path);
  }
  out = *value;
  return true;
}

bool ReadShadersList(const toml::table& section, std::string_view key,
                     std::vector<std::string>& out, const std::string& path) {
  const auto* node = section.get(key);
  if (!node) {
    return true;
  }
  const auto* array = node->as_array();
  if (!array) {
    REXCG_FAIL(false, "Manifest [shaders].{} must be an array of strings: {}", key, path);
  }
  for (const auto& item : *array) {
    const auto value = item.value<std::string>();
    if (!value || value->empty()) {
      REXCG_FAIL(false, "Manifest [shaders].{} must hold non empty strings: {}", key, path);
    }
    out.push_back(*value);
  }
  return true;
}

std::optional<ShadersConfig> LoadShadersConfig(const toml::table& section,
                                               const std::string& path) {
  std::string allowed;
  for (const std::string_view key : kShadersKeys) {
    allowed += (allowed.empty() ? "" : ", ");
    allowed += key;
  }
  for (const auto& [key, value] : section) {
    const std::string_view name = key.str();
    if (std::find(std::begin(kShadersKeys), std::end(kShadersKeys), name) ==
        std::end(kShadersKeys)) {
      REXCG_FAIL(std::nullopt,
                 "Manifest [shaders] has the key '{}' that is not known; the allowed keys are {}: "
                 "{}",
                 name, allowed, path);
    }
  }
  ShadersConfig config;
  if (!ReadShadersString(section, "input", config.input, path) ||
      !ReadShadersString(section, "layout", config.layout, path) ||
      !ReadShadersString(section, "out_directory_path", config.out_directory_path, path) ||
      !ReadShadersString(section, "dxc_directory", config.dxc_directory, path) ||
      !ReadShadersList(section, "include_directories", config.include_directories, path) ||
      !ReadShadersList(section, "targets", config.targets, path)) {
    return std::nullopt;
  }
  if (config.input.empty()) {
    REXCG_FAIL(std::nullopt, "Manifest [shaders] is missing the key 'input': {}", path);
  }
  if (config.out_directory_path.empty()) {
    REXCG_FAIL(std::nullopt, "Manifest [shaders] is missing the key 'out_directory_path': {}",
               path);
  }
  return config;
}

bool LoadBinaryConfig(const toml::table& tbl, const std::filesystem::path& base_dir,
                      std::string_view project_name, const RecompilerConfig& shared,
                      BinaryConfig& out, const std::string& source) {
  out.recompiler = shared;
  out.recompiler.ClearAddressEntries();
  out.recompiler.load_warnings.clear();
  out.recompiler.project_name = std::string(project_name);
  if (!out.recompiler.LoadFromTable(tbl, base_dir, source)) {
    return false;
  }
  return true;
}

}  // namespace

std::optional<ManifestConfig> ManifestConfig::Load(const std::filesystem::path& path) {
  toml::table tbl;
  try {
    tbl = toml::parse_file(path.string());
  } catch (const toml::parse_error& err) {
    REXCG_FAIL(std::nullopt, "Failed to parse manifest {}: {}", path.string(), err.what());
  }

  ManifestConfig manifest;
  manifest.manifest_dir = path.parent_path();
  manifest.manifest_path = path;

  auto* project = tbl["project"].as_table();
  if (!project) {
    REXCG_FAIL(std::nullopt, "Manifest missing [project] section: {}", path.string());
  }
  CheckProjectKeys(*project, path.string() + " [project]", manifest.warnings);
  for (const auto& warning : manifest.warnings) {
    REXCG_WARN("manifest {}", warning);
  }
  manifest.project_name = (*project)["name"].value_or<std::string>("");
  if (manifest.project_name.empty()) {
    REXCG_FAIL(std::nullopt, "Manifest missing [project].name: {}", path.string());
  }
  if (!IsValidProjectName(manifest.project_name)) {
    REXCG_FAIL(std::nullopt,
               "Manifest [project].name '{}' is not a valid identifier "
               "(letters, digits and underscore, and must not start with a digit): {}",
               manifest.project_name, path.string());
  }
  if (auto stamp = (*project)["sdk_version"].value<std::string>(); stamp && !stamp->empty()) {
    manifest.sdk_version = *stamp;
  }
  if (auto root = (*project)["game_root"].value<std::string>(); root && !root->empty()) {
    manifest.game_root = *root;
  }
  if (auto* sources = (*project)["hook_sources"].as_array()) {
    for (const auto& source : *sources) {
      auto folder = source.value<std::string>();
      if (!folder || folder->empty()) {
        REXCG_FAIL(std::nullopt,
                   "Manifest [project].hook_sources must hold non empty folder strings: {}",
                   path.string());
      }
      manifest.hook_sources.push_back(*folder);
    }
  } else if ((*project).contains("hook_sources")) {
    REXCG_FAIL(std::nullopt, "Manifest [project].hook_sources must be an array: {}", path.string());
  }

  if (const auto* shaders = tbl.get("shaders")) {
    const auto* section = shaders->as_table();
    if (!section) {
      REXCG_FAIL(std::nullopt, "Manifest [shaders] must be a table: {}", path.string());
    }
    manifest.shaders = LoadShadersConfig(*section, path.string());
    if (!manifest.shaders) {
      return std::nullopt;
    }
  }

  const bool has_variants = tbl.contains("variant");
  auto* variant_tables = tbl["variant"].as_table();
  if (variant_tables && variant_tables->size() > kMaxVariants) {
    REXCG_FAIL(std::nullopt, "A manifest holds at most {} variants, it has {}: {}", kMaxVariants,
               variant_tables->size(), path.string());
  }
  if (has_variants && (!variant_tables || variant_tables->empty())) {
    REXCG_FAIL(std::nullopt, "Manifest [variant] must hold one table for each variant: {}",
               path.string());
  }
  auto* entrypoint = tbl["entrypoint"].as_table();
  if (has_variants) {
    if (tbl.contains("entrypoint")) {
      REXCG_FAIL(std::nullopt,
                 "A manifest with variants cannot have a top level [entrypoint], give each "
                 "[variant.<name>] its own entrypoint table: {}",
                 path.string());
    }
    if (tbl.contains("modules")) {
      REXCG_FAIL(std::nullopt, "A manifest with variants cannot have guest DLL modules: {}",
                 path.string());
    }
    for (const char* key : kAddressKeys) {
      if (tbl.contains(key)) {
        REXCG_FAIL(std::nullopt,
                   "A manifest with variants cannot have a top level '{}', it is keyed by guest "
                   "addresses. Put it in a file that a variant includes: {}",
                   key, path.string());
      }
    }
  } else if (!entrypoint) {
    REXCG_FAIL(std::nullopt, "Manifest missing [entrypoint] section: {}", path.string());
  }
  toml::table shared_table = tbl;
  for (const char* key : {"project", "entrypoint", "modules", "variant", "shaders"}) {
    shared_table.erase(key);
  }
  if (!manifest.shared.LoadShared(shared_table, manifest.manifest_dir, path.string())) {
    return std::nullopt;
  }

  if (has_variants) {
    if (manifest.shared.out_directory_path.empty()) {
      REXCG_FAIL(std::nullopt,
                 "A manifest with variants needs a top level out_directory_path, which holds a "
                 "tree for each variant: {}",
                 path.string());
    }
    if (!manifest.shared.functions.empty() || !manifest.shared.switch_tables.empty() ||
        !manifest.shared.mid_asm_hooks.empty() ||
        !manifest.shared.invalid_instruction_hints.empty() ||
        !manifest.shared.shim_functions.empty() || manifest.shared.longjmp_address != 0 ||
        manifest.shared.setjmp_address != 0 || manifest.shared.function_table_base != 0 ||
        !manifest.shared.named_addresses.empty() ||
        !manifest.shared.declared_mmio_accesses.empty() ||
        !manifest.shared.exception_handler_func_hints.empty()) {
      REXCG_FAIL(std::nullopt,
                 "A manifest with variants cannot have top level entries keyed by guest "
                 "addresses, a file that the top level includes holds one: {}",
                 path.string());
    }
    // The table keeps its keys sorted. The file order comes from the source positions.
    std::vector<std::pair<const toml::key*, const toml::node*>> in_file_order;
    for (const auto& [name, node] : *variant_tables) {
      in_file_order.emplace_back(&name, &node);
    }
    std::ranges::stable_sort(in_file_order, [](const auto& a, const auto& b) {
      const auto& left = a.second->source().begin;
      const auto& right = b.second->source().begin;
      return left.line != right.line ? left.line < right.line : left.column < right.column;
    });
    for (const auto& [key_ptr, node_ptr] : in_file_order) {
      const std::string variant_name(key_ptr->str());
      const toml::node& node = *node_ptr;
      if (!IsValidProjectName(variant_name)) {
        REXCG_FAIL(std::nullopt,
                   "Manifest variant '{}' is not a valid identifier (letters, digits and "
                   "underscore, and must not start with a digit): {}",
                   variant_name, path.string());
      }
      if (IsUnusableVariantName(variant_name)) {
        REXCG_FAIL(std::nullopt,
                   "Manifest variant '{}' cannot be a variant name, a compiler defines it as a "
                   "macro or it starts with an underscore (linux, unix, i386, sun, sparc, mips, "
                   "vax, near, far, small and interface are refused): {}",
                   variant_name, path.string());
      }
      const auto* table = node.as_table();
      if (!table) {
        REXCG_FAIL(std::nullopt, "Manifest [variant.{}] is not a table: {}", variant_name,
                   path.string());
      }
      for (const auto& [key, value] : *table) {
        if (key.str() != "entrypoint" && key.str() != "game_root") {
          REXCG_FAIL(std::nullopt, "Manifest [variant.{}] has the unknown key '{}': {}",
                     variant_name, std::string(key.str()), path.string());
        }
      }
      const auto* variant_entry = (*table)["entrypoint"].as_table();
      if (!variant_entry) {
        REXCG_FAIL(std::nullopt, "Manifest missing [variant.{}.entrypoint] section: {}",
                   variant_name, path.string());
      }
      for (const char* key : {"out_directory_path", "template_dir"}) {
        if (variant_entry->contains(key)) {
          REXCG_FAIL(std::nullopt,
                     "[variant.{}.entrypoint] cannot set {}, set it at the top level: {}",
                     variant_name, key, path.string());
        }
      }
      if (variant_entry->contains("project_name")) {
        REXCG_FAIL(std::nullopt,
                   "[variant.{}.entrypoint] cannot set project_name, every variant uses "
                   "[project].name: {}",
                   variant_name, path.string());
      }
      VariantConfig variant;
      variant.name = variant_name;
      if (!LoadBinaryConfig(
              *variant_entry, manifest.manifest_dir, manifest.project_name, manifest.shared,
              variant.binary,
              std::format("{} [variant.{}.entrypoint]", path.string(), variant_name))) {
        return std::nullopt;
      }
      const auto& loaded = variant.binary.recompiler;
      if (loaded.project_name != manifest.project_name ||
          loaded.template_dir != manifest.shared.template_dir) {
        REXCG_FAIL(std::nullopt,
                   "[variant.{}.entrypoint] cannot set project_name or template_dir through an "
                   "included file, every variant uses the top level values: {}",
                   variant_name, path.string());
      }
      if (auto root = (*table)["game_root"].value<std::string>(); root && !root->empty()) {
        variant.game_root = *root;
      }
      manifest.variants.push_back(std::move(variant));
    }
    for (const VariantConfig& first : manifest.variants) {
      for (const VariantConfig& second : manifest.variants) {
        if (&first < &second && std::ranges::equal(
                                    first.name, second.name,
                                    [](unsigned char a, unsigned char b) {
                                      return std::tolower(a) == std::tolower(b);
                                    })) {
          REXCG_FAIL(std::nullopt,
                     "Manifest variants '{}' and '{}' differ only in case. They name one folder "
                     "on Windows and macOS: {}",
                     first.name, second.name, path.string());
        }
        if (second.name.size() > first.name.size() && second.name.starts_with(first.name + "_")) {
          REXCG_FAIL(std::nullopt,
                     "Manifest variant '{}' starts with the name of variant '{}' and an "
                     "underscore. Their generated names collide: {}",
                     second.name, first.name, path.string());
        }
      }
    }
    return manifest;
  }

  if (!LoadBinaryConfig(*entrypoint, manifest.manifest_dir, manifest.project_name, manifest.shared,
                        manifest.entrypoint, path.string() + " [entrypoint]")) {
    return std::nullopt;
  }

  if (auto modules = tbl["modules"].as_array()) {
    size_t index = 0;
    for (const auto& mod : *modules) {
      auto* mod_tbl = mod.as_table();
      if (!mod_tbl) {
        REXCG_FAIL(std::nullopt, "Manifest [[modules]] entry #{} is not a table", index);
      }
      BinaryConfig binary;
      if (!LoadBinaryConfig(*mod_tbl, manifest.manifest_dir, manifest.project_name, manifest.shared,
                            binary, std::format("{} [[modules]] #{}", path.string(), index))) {
        return std::nullopt;
      }
      if (!binary.recompiler.named_addresses.empty() ||
          !binary.recompiler.named_address_errors.empty()) {
        REXCG_FAIL(std::nullopt,
                   "Manifest [[modules]] entry #{} has an [addresses] table, which only the "
                   "entrypoint and the top level use: {}",
                   index, path.string());
      }
      auto guest_path = (*mod_tbl)[kModuleGuestPathKey].value_or<std::string>("");
      if (guest_path.empty()) {
        REXCG_FAIL(std::nullopt, "Manifest [[modules]] entry #{} missing {}", index,
                   kModuleGuestPathKey);
      }
      binary.guest_path = CanonicalizeModuleGuestPath(guest_path, manifest.project_name);
      for (const auto& existing : manifest.modules) {
        if (existing.guest_path == binary.guest_path) {
          REXCG_FAIL(std::nullopt, "Manifest [[modules]] duplicate {} '{}' (entry #{})",
                     kModuleGuestPathKey, binary.guest_path, index);
        }
      }
      manifest.modules.push_back(std::move(binary));
      ++index;
    }
  }

  return manifest;
}

bool ManifestConfig::IsManifest(const std::filesystem::path& path) {
  try {
    auto tbl = toml::parse_file(path.string());
    return tbl.contains("project");
  } catch (const toml::parse_error&) {
    return false;
  }
}

namespace {

std::optional<std::string> ParseSectionHeader(std::string_view line) {
  auto first = line.find_first_not_of(" \t");
  if (first == std::string_view::npos)
    return std::nullopt;
  if (line[first] != '[' || (first + 1 < line.size() && line[first + 1] == '['))
    return std::nullopt;
  auto end = line.find(']', first + 1);
  if (end == std::string_view::npos)
    return std::nullopt;
  return std::string(line.substr(first + 1, end - first - 1));
}

bool LineSetsKey(std::string_view line, std::string_view key) {
  auto first = line.find_first_not_of(" \t");
  if (first == std::string_view::npos)
    return false;
  if (line.compare(first, key.size(), key) != 0)
    return false;
  auto after = first + key.size();
  while (after < line.size() && (line[after] == ' ' || line[after] == '\t'))
    ++after;
  return after < line.size() && line[after] == '=';
}

}  // namespace

bool ManifestConfig::WriteSDKVersionStamp(const std::filesystem::path& path,
                                          std::string_view version) {
  std::ifstream in(path);
  if (!in) {
    REXCG_FAIL(false, "Failed to open manifest for stamping: {}", path.string());
  }
  std::vector<std::string> lines;
  std::string buf;
  while (std::getline(in, buf)) {
    lines.push_back(std::move(buf));
    buf.clear();
  }
  in.close();

  const std::string stamp_line = "sdk_version = \"" + std::string(version) + "\"";

  std::optional<size_t> project_header_idx;
  std::optional<size_t> stamp_idx;
  bool in_project = false;
  for (size_t i = 0; i < lines.size(); ++i) {
    auto sec = ParseSectionHeader(lines[i]);
    if (sec) {
      in_project = (*sec == "project");
      if (in_project) {
        project_header_idx = i;
        stamp_idx.reset();
      }
      continue;
    }
    if (in_project && !stamp_idx && LineSetsKey(lines[i], "sdk_version")) {
      stamp_idx = i;
    }
  }

  if (stamp_idx) {
    if (lines[*stamp_idx] == stamp_line) {
      return true;
    }
    lines[*stamp_idx] = stamp_line;
  } else if (project_header_idx) {
    lines.insert(std::next(lines.begin(), static_cast<std::ptrdiff_t>(*project_header_idx + 1)),
                 stamp_line);
  } else {
    if (!lines.empty() && !lines.back().empty())
      lines.emplace_back();
    lines.emplace_back("[project]");
    lines.push_back(stamp_line);
  }

  std::string content;
  for (const auto& line : lines) {
    content += line;
    content += '\n';
  }
  auto written = rex::platform::WriteHostFile(
      path, std::span(reinterpret_cast<const u8*>(content.data()), content.size()));
  if (!written) {
    REXCG_FAIL(false, "Failed to write the manifest: {}", written.error().message);
  }
  return true;
}

}  // namespace rex::codegen
