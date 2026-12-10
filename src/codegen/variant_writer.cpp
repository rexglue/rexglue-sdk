#include "variant_writer.h"

#include <algorithm>
#include <format>
#include <iterator>

#include <nlohmann/json.hpp>

#include "codegen_categories.h"
#include "codegen_writer.h"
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

}  // namespace

Result<void> WriteSharedFiles(const SharedFiles& files, WrittenFiles& written) {
  ReportMissingNames(files.variants);

  nlohmann::json variant_names = nlohmann::json::array();
  nlohmann::json sources = nlohmann::json::array();
  sources.push_back(std::format("{}_variants.cpp", files.project));
  for (const VariantInfo& variant : files.variants) {
    variant_names.push_back(variant.name);
    for (const std::string& source : variant.sources) {
      sources.push_back(std::format("{}/{}", variant.name, source));
    }
  }
  const nlohmann::json data = {
      {"project", files.project},  {"has_variant", true}, {"count", files.variants.size()},
      {"variants", variant_names}, {"files", sources},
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
  writes.emplace_back("sources.cmake",
                      RenderWithJSON(*files.registry, "codegen/variants_sources_cmake", data));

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
