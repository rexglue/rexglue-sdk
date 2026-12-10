#include "variant_info.h"

#include <charconv>
#include <format>
#include <fstream>

#include <rex/ppc/image.h>

namespace rex::codegen {

nlohmann::json VariantInfo::ToJSON() const {
  return {
      {"name", name},
      {"section_digest", rex::ppc::FormatSectionDigest(section_digest)},
      {"named_functions", named_functions},
      {"sources", sources},
      {"addresses", addresses},
  };
}

std::optional<VariantInfo> VariantInfo::Load(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return std::nullopt;
  }
  const nlohmann::json json = nlohmann::json::parse(in, nullptr, false);
  if (!json.is_object() || !json.contains("name") || !json.contains("section_digest") ||
      !json.contains("named_functions") || !json.contains("sources")) {
    return std::nullopt;
  }
  try {
    VariantInfo info;
    info.name = json["name"].get<std::string>();
    const std::string digest = json["section_digest"].get<std::string>();
    if (digest.size() != info.section_digest.size() * 2) {
      return std::nullopt;
    }
    for (size_t i = 0; i < info.section_digest.size(); ++i) {
      u8 byte = 0;
      const char* first = digest.data() + i * 2;
      if (std::from_chars(first, first + 2, byte, 16).ec != std::errc()) {
        return std::nullopt;
      }
      info.section_digest[i] = byte;
    }
    info.named_functions = json["named_functions"].get<std::vector<std::string>>();
    info.sources = json["sources"].get<std::vector<std::string>>();
    if (json.contains("addresses")) {
      info.addresses = json["addresses"].get<std::map<std::string, u32>>();
    }
    return info;
  } catch (const nlohmann::json::exception&) {
    return std::nullopt;
  }
}

}  // namespace rex::codegen
