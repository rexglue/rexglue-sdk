#include "variant_writer.h"

#include <algorithm>
#include <format>
#include <iterator>

#include <nlohmann/json.hpp>

#include "codegen_categories.h"
#include "codegen_writer.h"
#include "file_io.h"
#include "template_render.h"

namespace rex::codegen {

namespace {

/** Logs each named function of one variant that another variant lacks. */
void ReportMissingNames(const std::vector<VariantInfo>& variants) {
  for (const VariantInfo& lacking : variants) {
    for (const VariantInfo& other : variants) {
      if (&other == &lacking) {
        continue;
      }
      std::vector<std::string> missing;
      std::ranges::set_difference(other.named_functions, lacking.named_functions,
                                  std::back_inserter(missing));
      for (const std::string& name : missing) {
        REXCG_INFO("Variant '{}' has no function named '{}', which variant '{}' has", lacking.name,
                   name, other.name);
      }
    }
  }
}

/** Returns the names that every variant defines, sorted. */
std::vector<std::string> CommonNames(const std::vector<VariantInfo>& variants) {
  std::vector<std::string> common = variants.front().named_functions;
  for (const VariantInfo& variant : variants) {
    std::vector<std::string> kept;
    std::ranges::set_intersection(common, variant.named_functions, std::back_inserter(kept));
    common = std::move(kept);
  }
  return common;
}

}  // namespace

Result<void> WriteSharedFiles(const SharedFiles& files, WrittenFiles& written) {
  ReportMissingNames(files.variants);

  const std::vector<VariantInfo>& variants = files.variants;
  for (const VariantInfo& variant : variants) {
    for (const auto& [name, value] : variants.front().addresses) {
      if (!variant.addresses.contains(name)) {
        return Err<void>(ErrorCategory::kValidation,
                         std::format("Variant '{}' has no address name '{}', which variant '{}' "
                                     "has. Every variant needs the same [addresses] names",
                                     variant.name, name, variants.front().name));
      }
    }
    for (const auto& [name, value] : variant.addresses) {
      if (!variants.front().addresses.contains(name)) {
        return Err<void>(ErrorCategory::kValidation,
                         std::format("Variant '{}' has no address name '{}', which variant '{}' "
                                     "has. Every variant needs the same [addresses] names",
                                     variants.front().name, name, variant.name));
      }
    }
  }
  nlohmann::json address_names = nlohmann::json::array();
  nlohmann::json address_list = nlohmann::json::array();
  for (const auto& [name, value] : variants.front().addresses) {
    address_names.push_back(name);
    address_list.push_back({{"name", name}, {"value", std::format("0x{:08X}", value)}});
  }
  const std::vector<std::string> common = CommonNames(files.variants);
  nlohmann::json names = nlohmann::json::array();
  nlohmann::json slots = nlohmann::json::array();
  for (const std::string& name : common) {
    names.push_back(name);
    slots.push_back({{"symbol", name}, {"index", slots.size()}});
    slots.push_back({{"symbol", "__imp__" + name}, {"index", slots.size()}});
  }

  nlohmann::json variant_names = nlohmann::json::array();
  nlohmann::json sources = nlohmann::json::array();
  sources.push_back(std::format("{}_variants.cpp", files.project));
  sources.push_back(std::format("{}_slots.cpp", files.project));
  for (const VariantInfo& variant : files.variants) {
    variant_names.push_back(variant.name);
    for (const std::string& source : variant.sources) {
      sources.push_back(std::format("{}/{}", variant.name, source));
    }
    sources.push_back(std::format("{}/{}_slots.cpp", variant.name, files.project));
  }
  const nlohmann::json data = {
      {"project", files.project},
      {"has_variant", true},
      {"count", files.variants.size()},
      {"variants", variant_names},
      {"files", sources},
      {"names", names},
      {"slots", slots},
      {"slot_count", slots.size()},
      {"address_names", address_names},
  };

  std::vector<std::pair<std::string, std::string>> writes;
  writes.emplace_back(std::format("{}_pch.h", files.project),
                      RenderWithJSON(*files.registry, "codegen/pch_h", data));
  writes.emplace_back(std::string(kVariantsHeaderName),
                      RenderWithJSON(*files.registry, "codegen/rex_variants_h", data));
  writes.emplace_back(std::format("{}_init.h", files.project),
                      RenderWithJSON(*files.registry, "codegen/init_variants_h", data));
  writes.emplace_back(std::format("{}_variants.cpp", files.project),
                      RenderWithJSON(*files.registry, "codegen/variants_cpp", data));
  if (!address_list.empty()) {
    writes.emplace_back(
        std::format("{}_addresses.h", files.project),
        RenderWithJSON(*files.registry, "codegen/addresses_h",
                       nlohmann::json{{"named", true}, {"addresses", address_list}}));
  }
  writes.emplace_back(std::format("{}_funcs.h", files.project),
                      RenderWithJSON(*files.registry, "codegen/funcs_variants_h", data));
  writes.emplace_back(std::format("{}_slots.cpp", files.project),
                      RenderWithJSON(*files.registry, "codegen/slots_cpp", data));
  writes.emplace_back("sources.cmake",
                      RenderWithJSON(*files.registry, "codegen/variants_sources_cmake", data));

  for (const VariantInfo& variant : files.variants) {
    nlohmann::json tree = data;
    tree["variant"] = variant.name;
    nlohmann::json tree_slots = nlohmann::json::array();
    for (const std::string& name : common) {
      tree_slots.push_back({{"symbol", std::format("{}_{}", variant.name, name)}});
      tree_slots.push_back({{"symbol", std::format("__imp__{}_{}", variant.name, name)}});
    }
    tree["slots"] = tree_slots;
    tree["marked"] = variant.named_functions;
    nlohmann::json values = nlohmann::json::array();
    for (const auto& [name, value] : variant.addresses) {
      values.push_back(std::format("0x{:08X}u", value));
    }
    tree["address_values"] = values;
    tree["address_count"] = values.size();
    const std::filesystem::path folder = files.out_dir / variant.name;
    const std::pair<std::string, const char*> tree_files[] = {
        {std::format("{}_slots.h", files.project), "codegen/tree_slots_h"},
        {std::format("{}_slots.cpp", files.project), "codegen/tree_slots_cpp"},
    };
    for (const auto& [name, id] : tree_files) {
      const std::string content = RenderWithJSON(*files.registry, id, tree);
      switch (WriteIfChanged(folder / name, content)) {
        case WriteOutcome::kFailed:
          return Err<void>(ErrorCategory::kIO,
                           std::format("Failed to write {}", (folder / name).string()));
        case WriteOutcome::kUnchanged:
          written.unchanged.push_back(name);
          break;
        case WriteOutcome::kWritten:
          written.written.push_back(name);
          break;
      }
    }
  }

  std::error_code ec;
  std::filesystem::create_directories(files.out_dir, ec);
  if (!FlushOutputs(files.out_dir, files.project, writes, written.written, written.unchanged,
                    written.deleted)) {
    return Err<void>(ErrorCategory::kIO,
                     std::format("Failed to write the shared files in {}", files.out_dir.string()));
  }
  return Ok();
}

}  // namespace rex::codegen
