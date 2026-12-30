#include "codegen_writer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <format>
#include <inja/inja.hpp>

#include "call_usage.h"
#include "variant_info.h"
#include "function_graph.h"
#include "output_partition.h"
#include "template_registry.h"
#include <rex/logging/log_category.h>
#include <rex/module.h>
#include "codegen_categories.h"
#include <rex/kernel/shim.h>

#include "file_io.h"
#include "mmio_analysis.h"
#include "template_render.h"

namespace {

/** Warns for each shim whose function reads an argument register the shim does not take. */
void CheckShimArguments(const rex::codegen::RecompilerConfig& cfg,
                        const std::unordered_map<u32, rex::codegen::CallUsage>& usages) {
  for (const auto& entry : rex::kernel::shim::kRegistry) {
    if (entry.gpr_mask == 0) {
      continue;
    }
    const auto shim = cfg.shim_functions.find(std::string(entry.name));
    if (shim == cfg.shim_functions.end() || shim->second == 0) {
      continue;
    }
    const auto used = usages.find(shim->second);
    if (used == usages.end()) {
      continue;
    }
    const u32 gpr = u32{used->second.gpr_mask} & ~u32{entry.gpr_mask};
    const u32 fpr = u32{used->second.fpr_mask} & ~u32{entry.fpr_mask};
    std::string registers;
    const auto append = [&registers](char file, u32 number) {
      registers += std::format("{}{}{}", registers.empty() ? "" : ", ", file, number);
    };
    for (u32 bit = 0; bit < 8; ++bit) {
      if (gpr & (1u << bit)) {
        append('r', 3 + bit);
      }
    }
    for (u32 bit = 0; bit < 13; ++bit) {
      if (fpr & (1u << bit)) {
        append('f', 1 + bit);
      }
    }
    if (!registers.empty()) {
      REXCG_WARN("[shim] {} at 0x{:08X} reads {}, which the shim does not take. Check the address",
                 entry.name, shim->second, registers);
    }
  }
}

nlohmann::json BuildTemplateData(const rex::codegen::CodegenContext& ctx,
                                 const std::vector<const rex::codegen::FunctionNode*>& functions,
                                 const std::unordered_map<u32, std::string>& shim_by_addr) {
  const auto& cfg = ctx.GetConfig();

  size_t code_min = ~static_cast<size_t>(0);
  size_t code_max = 0;
  for (const auto& section : ctx.GetBinary().GetSections()) {
    if (section.executable) {
      if (section.base_address < code_min)
        code_min = section.base_address;
      if ((section.base_address + section.size) > code_max)
        code_max = section.base_address + section.size;
    }
  }

  const std::string& variant = cfg.variant;
  nlohmann::json functions_json = nlohmann::json::array();
  for (const auto* fn : functions) {
    std::string plain_name;
    bool defined = true;

    auto shim_it = shim_by_addr.find(fn->GetBase());
    if (shim_it != shim_by_addr.end()) {
      plain_name = shim_it->second;
      defined = false;
    } else if (fn->GetBase() == ctx.GetAnalysisState().entry_point) {
      plain_name = "xstart";
    } else if (!fn->GetName().empty()) {
      plain_name = fn->GetName();
      defined = !fn->HasExternalName();
    } else {
      plain_name = std::format("sub_{:08X}", fn->GetBase());
    }
    const std::string func_name =
        defined ? rex::codegen::DefinedName(variant, plain_name) : plain_name;

    const auto& module_imports = ctx.GetAnalysisState().module_imports;
    const auto module_import = module_imports.find(fn->GetBase());
    const bool is_module_import = module_import != module_imports.end();
    functions_json.push_back({
        {"address", std::format("0x{:X}", fn->GetBase())},
        {"name", func_name},
        {"below_code_base", (fn->GetBase() < code_min)},
        {"is_import", fn->GetAuthority() == rex::codegen::FunctionAuthority::kImport},
        {"is_module_import", is_module_import},
        {"import_library", is_module_import ? module_import->second.library : std::string()},
        {"import_ordinal", is_module_import ? module_import->second.ordinal : 0},
    });
  }

  std::unordered_set<u32> millicode_entries;
  for (const auto* fn : functions) {
    if (fn->GetMillicode()) {
      millicode_entries.insert(fn->GetBase());
    }
  }

  std::vector<const rex::codegen::FunctionNode*> analysed;
  for (const auto* fn : functions) {
    if (fn->GetAuthority() != rex::codegen::FunctionAuthority::kImport &&
        fn->GetBase() >= code_min) {
      analysed.push_back(fn);
    }
  }
  const auto usages = rex::codegen::ComputeCallUsages(analysed, millicode_entries);
  CheckShimArguments(cfg, usages);
  std::vector<std::pair<u32, rex::codegen::CallUsage>> usage_entries(usages.begin(), usages.end());
  std::ranges::sort(usage_entries, {}, &decltype(usage_entries)::value_type::first);
  nlohmann::json call_usage_json = nlohmann::json::array();
  for (const auto& [address, usage] : usage_entries) {
    call_usage_json.push_back({
        {"address", std::format("0x{:X}", address)},
        {"gpr_mask", std::format("0x{:X}", usage.gpr_mask)},
        {"fpr_mask", std::format("0x{:X}", usage.fpr_mask)},
    });
  }

  const auto section_digest = ctx.GetBinary().GetSectionDigest();
  std::string section_digest_text = "{";
  for (size_t i = 0; i < section_digest.size(); ++i) {
    section_digest_text += std::format("{}0x{:02X}", i ? ", " : "", section_digest[i]);
  }
  section_digest_text += "}";

  nlohmann::json config_flags = {
      {"skip_lr", cfg.skip_lr},
      {"ctr_as_local", cfg.ctr_as_local_variable},
      {"xer_as_local", cfg.xer_as_local_variable},
      {"reserved_as_local", cfg.reserved_register_as_local_variable},
      {"skip_msr", cfg.skip_msr},
      {"cr_as_local", cfg.cr_registers_as_local_variables},
      {"non_argument_as_local", cfg.non_argument_registers_as_local_variables},
      {"non_volatile_as_local", cfg.non_volatile_registers_as_local_variables},
  };

  return {
      {"project", cfg.project_name},
      {"image_base", std::format("0x{:X}", ctx.GetBinary().GetBaseAddress())},
      {"image_size", std::format("0x{:X}", ctx.GetBinary().GetImageSize())},
      {"function_table_base",
       std::format("0x{:X}", cfg.function_table_base ? cfg.function_table_base
                                                     : ctx.GetBinary().GetBaseAddress() +
                                                           ctx.GetBinary().GetImageSize())},
      {"code_base", std::format("0x{:X}", code_min)},
      {"code_size", std::format("0x{:X}", code_max - code_min)},
      {"shim_heap", cfg.UsesShimHeap() ? 1 : 0},
      {"thunk_reserve_size", std::format("0x{:X}", 0x10000u)},
      {"has_dll_modules", ctx.HasDLLModules()},
      {"is_dll", ctx.IsDLLModule()},
      {"config_flags", config_flags},
      {"functions", functions_json},
      {"call_usage", call_usage_json},
      {"section_digest", section_digest_text},
      {"recomp_files", nlohmann::json::array()},
  };
}

}  // namespace

namespace rex::codegen {

namespace {

bool IsDigits(std::string_view text) {
  return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

bool IsPrefixedGeneratedName(std::string_view filename) {
  constexpr std::array<std::string_view, 5> kSuffixes{"_pch.h", "_funcs.h", "_init.h", "_init.cpp",
                                                      "_register.cpp"};
  for (auto suffix : kSuffixes) {
    if (filename.size() > suffix.size() && filename.ends_with(suffix))
      return true;
  }
  constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kIndexed{
      {{"_funcs.", ".h"}, {"_recomp.", ".cpp"}}};
  for (auto [stem, ext] : kIndexed) {
    if (!filename.ends_with(ext))
      continue;
    const auto at = filename.rfind(stem);
    if (at == std::string_view::npos || at == 0)
      continue;
    const auto index =
        filename.substr(at + stem.size(), filename.size() - at - stem.size() - ext.size());
    if (IsDigits(index))
      return true;
  }
  return false;
}

}  // namespace

bool IsGeneratedOutputName(std::string_view filename, std::string_view project_name) {
  auto dot = filename.rfind('.');
  if (dot == std::string_view::npos)
    return false;
  auto ext = filename.substr(dot);
  if (ext != ".cpp" && ext != ".h" && ext != ".cmake")
    return false;

  if (filename == "sources.cmake")
    return true;

  constexpr std::array<std::string_view, 4> kPrefixes{"ppc_recomp", "ppc_func_mapping",
                                                      "function_table_init", "ppc_config"};
  for (auto prefix : kPrefixes) {
    if (filename.starts_with(prefix))
      return true;
  }

  std::string project_prefix(project_name);
  project_prefix += '_';
  return filename.starts_with(project_prefix) || IsPrefixedGeneratedName(filename);
}

constexpr size_t kOutputBufferReserveSize = size_t{32} * 1024 * 1024;

namespace {

std::string HexAddress(u32 address) {
  return std::format("0x{:08X}", address);
}

std::string_view BlockName(MMIOAccess access) {
  return access == MMIOAccess::kGPU ? "GPU" : "APU";
}

nlohmann::json BuildMMIOReport(const std::vector<MMIOReportSite>& sites) {
  nlohmann::json report{{"matched", nlohmann::json::array()},
                        {"declared", nlohmann::json::array()},
                        {"guarded", nlohmann::json::array()},
                        {"unserved", nlohmann::json::array()},
                        {"unsupported", nlohmann::json::array()}};
  for (const MMIOReportSite& entry : sites) {
    nlohmann::json row{{"function", HexAddress(entry.function)},
                       {"address", HexAddress(entry.site.address)},
                       {"access", entry.site.write ? "write" : "read"}};
    switch (entry.site.reason) {
      case MMIOReason::kMatched:
        row["block"] = BlockName(entry.site.access);
        row["target"] = HexAddress(entry.site.target);
        report["matched"].push_back(std::move(row));
        break;
      case MMIOReason::kOffset:
        row["reason"] = "offset";
        report["guarded"].push_back(std::move(row));
        break;
      case MMIOReason::kBarrier:
        row["reason"] = "eieio";
        report["guarded"].push_back(std::move(row));
        break;
      case MMIOReason::kDeclared:
        row["block"] = BlockName(entry.site.access);
        report["declared"].push_back(std::move(row));
        break;
      case MMIOReason::kUnserved:
        row["target"] = HexAddress(entry.site.target);
        report["unserved"].push_back(std::move(row));
        break;
      case MMIOReason::kUnsupported:
        row["target"] = HexAddress(entry.site.target);
        report["unsupported"].push_back(std::move(row));
        break;
    }
  }
  return report;
}

/**
 * Lists the names the tree defines, sorted. A name is a function with a name beyond its address,
 * and the entry point as xstart. Kernel exports, shims and save and restore helpers are left out.
 */
std::vector<std::string> ListNamedFunctions(
    std::span<const FunctionNode* const> functions,
    const std::unordered_map<u32, std::string>& shim_by_addr, u32 entry_point) {
  std::vector<std::string> names;
  for (const FunctionNode* fn : functions) {
    if (shim_by_addr.contains(fn->GetBase()) || fn->HasExternalName() || fn->GetMillicode()) {
      continue;
    }
    if (fn->GetBase() == entry_point) {
      names.emplace_back("xstart");
    } else if (!fn->GetName().empty() &&
               fn->GetName() != std::format("sub_{:08X}", fn->GetBase())) {
      names.push_back(fn->GetName());
    }
  }
  std::ranges::sort(names);
  names.erase(std::ranges::unique(names).begin(), names.end());
  return names;
}

/** A function that a shim replaces and whose recompiled body the shim can call. */
struct OriginalFunction {
  std::string_view name; /**< The name in the shim registry. */
  const FunctionNode* node;
};

const rex::kernel::shim::GroupTraits& GetGroupTraits(rex::kernel::shim::Group group) {
  return *std::ranges::find(rex::kernel::shim::kGroups, group, &rex::kernel::shim::GroupTraits::id);
}

/**
 * Names the function at each [shim] address. A function of a group that keeps its body calls the
 * shim from its own definition and goes to original_functions. Any other function takes the name of
 * the shim, and its address goes to shim_by_addr.
 */
bool ApplyShims(CodegenContext& ctx, std::unordered_map<u32, std::string>& shim_by_addr,
                std::vector<OriginalFunction>& original_functions) {
  const RecompilerConfig& config = ctx.GetConfig();
  std::unordered_map<u32, const rex::kernel::shim::Entry*> entries_by_address;
  for (const auto& entry : rex::kernel::shim::kRegistry) {
    const auto configured = config.shim_functions.find(std::string(entry.name));
    if (configured == config.shim_functions.end() || configured->second == 0) {
      continue;
    }
    const u32 address = configured->second;
    const auto& traits = GetGroupTraits(entry.group);
    const auto [other, added] = entries_by_address.try_emplace(address, &entry);
    if (!added && (traits.keeps_original || GetGroupTraits(other->second->group).keeps_original)) {
      REXCG_FAIL(false, "[shim] '{}' and '{}' have the same address 0x{:08X}, set one of them to 0",
                 other->second->name, entry.name, address);
    }

    auto* node = ctx.graph.GetFunction(address);
    const std::string shim_name = std::format("rexshim_{}", entry.name);
    if (!traits.keeps_original) {
      shim_by_addr[address] = shim_name;
      if (node) {
        node->SetName(shim_name);
        node->SetExternalName();
      } else {
        REXCG_WARN("[shim] {} at 0x{:08X} has no function, skipped", entry.name, address);
      }
      continue;
    }
    if (ctx.IsDLLModule()) {
      REXCG_FAIL(false,
                 "[shim] '{}' at 0x{:08X} is in '{}', functions of the group {} are only "
                 "supported in the executable",
                 entry.name, address, std::filesystem::path(config.file_path).filename().string(),
                 traits.name);
    }
    if (!node) {
      REXCG_FAIL(false, "[shim] {} at 0x{:08X} has no function", entry.name, address);
    }
    if (node->GetName().empty() || node->GetName() == std::format("sub_{:08X}", address)) {
      node->SetName(std::string(entry.name));
    }
    node->SetShimName(shim_name);
    original_functions.push_back({entry.name, node});
  }
  return true;
}

/** The offsets an XD3D renderer reads, from the first library build that has them. */
struct XD3DDeviceOffsets {
  u32 first_build;
  u32 constants_offset;
  std::optional<u32> registers_offset;
  u32 dirty_masks_offset;
  u32 ring_buffer_offset;
};

constexpr std::array<XD3DDeviceOffsets, 5> kXD3DDeviceOffsets = {{
    {2099, 0x480, std::nullopt, 0x10, 0x0},
    {2571, 0x480, 0x2820, 0x0, 0x50},
    {2732, 0x400, 0x2800, 0x0, 0x28},
    {4025, 0x400, 0x2800, 0x0, 0x30},
    {5632, 0x480, 0x2880, 0x0, 0x30},
}};

const XD3DDeviceOffsets* FindXD3DDeviceOffsets(u32 build) {
  const XD3DDeviceOffsets* layout = nullptr;
  for (const XD3DDeviceOffsets& row : kXD3DDeviceOffsets) {
    if (build >= row.first_build) {
      layout = &row;
    }
  }
  return layout;
}

/** Adds the values of the group xd3d, from [xd3d] and the layout of the library build. */
void AppendXD3DValues(const CodegenContext& ctx, nlohmann::json& values) {
  const XD3DConfig& configured = ctx.GetConfig().xd3d;
  const u32 build = ctx.GetXD3DLibraryBuild();
  const XD3DDeviceOffsets* layout = FindXD3DDeviceOffsets(build);
  if (!layout && !(configured.constants_offset && configured.registers_offset &&
                   configured.dirty_masks_offset && configured.ring_buffer_offset)) {
    if (build == 0) {
      REXCG_WARN(
          "[xd3d] the version of the Direct3D library of the game is unknown. Set all offsets in "
          "[xd3d] to use the XD3D renderer");
    } else {
      REXCG_WARN(
          "[xd3d] the offsets for version {} of the Direct3D library are unknown. Set all offsets "
          "in "
          "[xd3d] to use the XD3D renderer",
          build);
    }
  }

  if (build != 0) {
    values.push_back({{"name", "xd3d.library_build"}, {"value", std::to_string(build)}});
  }
  const auto append = [&values](const char* name, std::optional<u32> value_set,
                                std::optional<u32> known) {
    if (const std::optional<u32> value = value_set ? value_set : known) {
      values.push_back({{"name", name}, {"value", std::format("0x{:X}", *value)}});
    }
  };
  const auto known = [layout](auto member) -> std::optional<u32> {
    return layout ? std::optional<u32>(layout->*member) : std::nullopt;
  };
  append("xd3d.constants_offset", configured.constants_offset,
         known(&XD3DDeviceOffsets::constants_offset));
  append("xd3d.registers_offset", configured.registers_offset,
         layout ? layout->registers_offset : std::nullopt);
  append("xd3d.dirty_masks_offset", configured.dirty_masks_offset,
         known(&XD3DDeviceOffsets::dirty_masks_offset));
  append("xd3d.ring_buffer_offset", configured.ring_buffer_offset,
         known(&XD3DDeviceOffsets::ring_buffer_offset));
}

/** Adds the tables of the shimmed functions and of their values to the template data. */
void AddShimTables(const CodegenContext& ctx,
                   const std::vector<OriginalFunction>& original_functions, nlohmann::json& data) {
  const RecompilerConfig& config = ctx.GetConfig();
  nlohmann::json originals = nlohmann::json::array();
  nlohmann::json values = nlohmann::json::array();
  bool uses_xd3d = false;
  bool has_swap = false;
  for (const OriginalFunction& original : original_functions) {
    originals.push_back({{"name", original.name},
                         {"function", "__imp__" + original.node->GetSymbol(config.variant)}});
    const auto* entry = rex::kernel::shim::Find(original.name);
    uses_xd3d = uses_xd3d || entry->group == rex::kernel::shim::Group::kXD3D;
    has_swap = has_swap || original.name == "D3DDevice_Swap";
  }
  if (uses_xd3d) {
    if (!has_swap) {
      REXCG_WARN(
          "[shim] D3DDevice_Swap has no address, so an XD3D renderer shows no frames. Add its "
          "address to [shim]");
    }
    AppendXD3DValues(ctx, values);
  }
  if (!original_functions.empty()) {
    for (const auto& entry : rex::kernel::shim::kRegistry) {
      const auto& traits = GetGroupTraits(entry.group);
      const auto configured = config.shim_functions.find(std::string(entry.name));
      if (traits.keeps_original && configured != config.shim_functions.end() &&
          configured->second == 0) {
        values.push_back(
            {{"name", std::format("{}.absent.{}", traits.name, entry.name)}, {"value", "1"}});
      }
    }
  }
  data["has_shim_tables"] = !original_functions.empty();
  data["shim_originals"] = std::move(originals);
  data["shim_values"] = std::move(values);
}

}  // namespace

std::vector<std::string_view> FindMissingXD3DOffsets(const XD3DConfig& configured, u32 build) {
  const XD3DDeviceOffsets* layout = FindXD3DDeviceOffsets(build);
  std::vector<std::string_view> missing;
  if (!configured.constants_offset && !layout) {
    missing.emplace_back("constants_offset");
  }
  if (!configured.registers_offset && !(layout && layout->registers_offset)) {
    missing.emplace_back("registers_offset");
  }
  if (!configured.dirty_masks_offset && !layout) {
    missing.emplace_back("dirty_masks_offset");
  }
  return missing;
}

CodegenWriter::CodegenWriter(CodegenContext& ctx) : ctx_(ctx) {}

FunctionGraph& CodegenWriter::GetGraph() {
  return ctx_.graph;
}
const FunctionGraph& CodegenWriter::GetGraph() const {
  return ctx_.graph;
}
const BinaryView& CodegenWriter::GetBinary() const {
  return ctx_.GetBinary();
}
RecompilerConfig& CodegenWriter::GetConfig() {
  return ctx_.GetConfig();
}
const RecompilerConfig& CodegenWriter::GetConfig() const {
  return ctx_.GetConfig();
}
AnalysisState& CodegenWriter::GetAnalysisState() {
  return ctx_.GetAnalysisState();
}
const AnalysisState& CodegenWriter::GetAnalysisState() const {
  return ctx_.GetAnalysisState();
}

bool CodegenWriter::Write(bool force, u32 threads) {
  deleted_files_.clear();
  written_files_.clear();
  unchanged_files_.clear();

  if (ctx_.errors.HasErrors() && !force) {
    REXCG_FAIL(false, "Code generation blocked: {} validation errors. Use --force to override.",
               ctx_.errors.Count());
  }

  const std::string& project_name = GetConfig().project_name;
  const std::string& variant = GetConfig().variant;
  const std::string module_name = variant.empty() ? project_name : project_name + "-" + variant;
  if (!ModuleName::IsValid(module_name)) {
    REXCG_FAIL(false,
               "'{}' cannot be a module name. It joins project name '{}' and variant '{}', and a "
               "module name has 1 to 63 letters, digits, '-', '_' and '.'",
               module_name, project_name, variant);
  }

  std::filesystem::path output_path = ctx_.GetConfigDir() / GetConfig().out_directory_path;
  REXCG_TRACE("Output path: {}", output_path.string());
  std::filesystem::create_directories(output_path);

  REXCG_TRACE("Recompile: starting");
  out_.reserve(kOutputBufferReserveSize);

  std::vector<const FunctionNode*> functions;
  functions.reserve(GetGraph().GetFunctionCount());
  for (const auto& [addr, node] : GetGraph().GetFunctions()) {
    functions.push_back(node.get());
  }
  std::sort(functions.begin(), functions.end(),
            [](const auto* a, const auto* b) { return a->GetBase() < b->GetBase(); });

  std::unordered_map<u32, std::string> shim_by_addr;
  std::vector<OriginalFunction> original_functions;
  if (!ApplyShims(ctx_, shim_by_addr, original_functions)) {
    return false;
  }

  TemplateRegistry registry;
  if (!GetConfig().template_dir.empty())
    registry.LoadOverrides(ctx_.GetConfigDir() / GetConfig().template_dir);

  auto tmpl_data = BuildTemplateData(ctx_, functions, shim_by_addr);
  const std::string prefix = variant.empty() ? std::string() : variant + "_";
  tmpl_data["variant"] = variant;
  tmpl_data["has_variant"] = !variant.empty();
  tmpl_data["image_name"] = prefix + "kPPCImageConfig";
  tmpl_data["func_mappings_name"] = prefix + "kPPCFuncMappings";
  tmpl_data["call_usage_name"] = prefix + "kPPCCallUsage";
  tmpl_data["shim_originals_name"] = prefix + "kPPCShimOriginals";
  tmpl_data["shim_values_name"] = prefix + "kPPCShimValues";
  tmpl_data["has_shader_cache"] = ctx_.HasShaderCache();
  AddShimTables(ctx_, original_functions, tmpl_data);
  tmpl_data["module_accessor"] = prefix + "GetRecompiledModule";
  tmpl_data["module_name"] = module_name;
  tmpl_data["register_function"] =
      variant.empty() ? std::format("{}_RegisterFunctions", project_name)
                      : std::format("{}_{}_RegisterFunctions", project_name, variant);
  tmpl_data["init_include"] =
      variant.empty() ? project_name + "_init.h" : project_name + "_funcs.h";

  if (variant.empty()) {
    REXCG_TRACE("Recompile: generating {}_pch.h", project_name);
    out_ = RenderWithJSON(registry, "codegen/pch_h", tmpl_data);
    QueueOutput(std::format("{}_pch.h", project_name));
  } else {
    REXCG_TRACE("Recompile: generating {}_image.h", project_name);
    out_ = RenderWithJSON(registry, "codegen/image_h", tmpl_data);
    QueueOutput(std::format("{}_image.h", project_name));
  }

  REXCG_TRACE("Recompile: generating {}_funcs.h", project_name);
  out_ = RenderWithJSON(registry, "codegen/funcs_h", tmpl_data);
  QueueOutput(std::format("{}_funcs.h", project_name));

  if (variant.empty()) {
    REXCG_TRACE("Recompile: generating {}_init.h", project_name);
    out_ = RenderWithJSON(registry, "codegen/init_h", tmpl_data);
    QueueOutput(std::format("{}_init.h", project_name));
    if (!ctx_.IsDLLModule()) {
      out_ = RenderWithJSON(registry, "codegen/rex_variants_h", nlohmann::json{{"count", 1}});
      QueueOutput(kVariantsHeaderName);
      if (!GetConfig().named_addresses.empty()) {
        nlohmann::json addresses = nlohmann::json::array();
        for (const auto& [name, value] : GetConfig().named_addresses) {
          addresses.push_back({{"name", name}, {"value", std::format("0x{:08X}", value)}});
        }
        out_ = RenderWithJSON(registry, "codegen/addresses_h",
                              nlohmann::json{{"named", false}, {"addresses", addresses}});
        QueueOutput(std::format("{}_addresses.h", project_name));
      }
    }
  }

  REXCG_TRACE("Recompile: generating {}_init.cpp", project_name);
  out_ = RenderWithJSON(registry, "codegen/init_cpp", tmpl_data);
  QueueOutput(std::format("{}_init.cpp", project_name));

  REXCG_TRACE("Recompile: generating {}_register.cpp", project_name);
  tmpl_data["is_dll"] = ctx_.IsDLLModule();
  out_ = RenderWithJSON(registry, "codegen/register_cpp", tmpl_data);
  QueueOutput(std::format("{}_register.cpp", project_name));

  const std::vector<const FunctionNode*> all_functions = functions;
  std::erase_if(functions, [](const FunctionNode* fn) {
    return fn->GetAuthority() == FunctionAuthority::kImport;
  });
  std::erase_if(functions, [&shim_by_addr](const FunctionNode* fn) {
    return shim_by_addr.contains(fn->GetBase());
  });

  EmitContext emit_ctx{GetBinary(), GetConfig(), GetGraph(), ctx_.GetLimits(),
                       static_cast<u32>(GetAnalysisState().entry_point)};

  REXCG_TRACE("Recompiling {} functions...", functions.size());

  const size_t max_file_bytes = ctx_.GetLimits().max_file_size_bytes;
  const size_t count = functions.size();
  std::vector<std::string> bodies(count);
  std::vector<FunctionSize> sizes(count);
  std::vector<std::unordered_set<std::string>> references(count);
  std::vector<std::vector<MMIOReportSite>> function_sites(count);
  const size_t workers =
      std::min<size_t>(threads != 0 ? threads : std::max(1u, std::thread::hardware_concurrency()),
                       std::max<size_t>(count, 1));
  GetGraph().SolveNoReturn();
  std::atomic<size_t> next{0};
  std::mutex failure_mutex;
  std::optional<std::string> failure;
  const auto fail = [&](std::string_view text) {
    next.store(count);
    const std::scoped_lock lock(failure_mutex);
    if (!failure)
      failure.emplace(text);
  };
  const auto emit_functions = [&] {
    EmitContext local = emit_ctx;
    // Only the text crosses threads. Clang on Windows can lose an exception's copy function.
    try {
      for (size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1)) {
        local.referenced = &references[i];
        local.mmio_sites = &function_sites[i];
        std::string code = functions[i]->EmitCpp(local);
        if (code.size() > max_file_bytes) {
          REXCG_WARN("Function 0x{:08X} is {} bytes, exceeds max_file_size_bytes ({})",
                     functions[i]->GetBase(), code.size(), max_file_bytes);
        }
        sizes[i] = {functions[i]->GetBase(), code.size()};
        bodies[i] = std::move(code);
      }
    } catch (const std::exception& error) {
      fail(error.what());
    } catch (...) {
      fail("unknown exception");
    }
  };
  {
    std::vector<std::jthread> pool;
    pool.reserve(workers - 1);
    for (size_t t = 1; t < workers; ++t)
      pool.emplace_back(emit_functions);
    emit_functions();
  }
  if (failure)
    throw std::runtime_error(*failure);

  std::vector<MMIOReportSite> mmio_sites;
  for (auto& sites : function_sites)
    mmio_sites.insert(mmio_sites.end(), std::make_move_iterator(sites.begin()),
                      std::make_move_iterator(sites.end()));

  for (const auto& [address, declared] : GetConfig().declared_mmio_accesses) {
    const std::string_view block = declared.block == rex::ppc::MMIOBlock::kGPU ? "gpu" : "apu";
    const std::string_view list = declared.write ? "write" : "read";
    const auto site = std::ranges::find_if(mmio_sites, [address](const MMIOReportSite& entry) {
      return entry.site.address == address;
    });
    if (site == mmio_sites.end() || site->site.reason == MMIOReason::kUnsupported) {
      REXCG_FAIL(false, "[mmio.{}] {} 0x{:08X} is not a load or store codegen routes", block, list,
                 address);
    }
    if (site->site.write != declared.write) {
      REXCG_FAIL(false, "[mmio.{}] {} 0x{:08X} is a {}", block, list, address,
                 site->site.write ? "store" : "load");
    }
    const MMIOAccess expected =
        declared.block == rex::ppc::MMIOBlock::kGPU ? MMIOAccess::kGPU : MMIOAccess::kAPU;
    if (site->site.access != expected) {
      REXCG_FAIL(false, "[mmio.{}] {} 0x{:08X} reaches the {} block", block, list, address,
                 BlockName(site->site.access));
    }
  }

  auto partition = OutputPartition::Load(output_path / kPartitionFileName);
  auto buckets = partition.Assign(sizes, max_file_bytes);

  for (size_t index = 0; index < buckets.size(); ++index) {
    // Buckets are address ordered, so a call can precede its definition.
    std::unordered_set<std::string> required;
    for (size_t entry : buckets[index]) {
      required.insert(references[entry].begin(), references[entry].end());
    }

    std::vector<std::string> ordered(required.begin(), required.end());
    std::sort(ordered.begin(), ordered.end());
    Println("#pragma once\n");
    Println("#include \"{}_pch.h\"", project_name);
    if (!variant.empty()) {
      Println("#include \"{}_image.h\"", project_name);
    }
    Println("");
    for (const auto& name : ordered) {
      Println("DECLARE_REX_FUNC({});", name);
    }
    QueueOutput(std::format("{}_funcs.{}.h", project_name, index));

    Println("#include \"{}_funcs.{}.h\"\n", project_name, index);
    for (size_t entry : buckets[index]) {
      out_ += bodies[entry];
    }
    QueueOutput(std::format("{}_recomp.{}.cpp", project_name, index));
  }

  out_ = partition.Serialize();
  QueueOutput(kPartitionFileName);

  out_ = BuildMMIOReport(mmio_sites).dump(2);
  QueueOutput(kMMIOReportFileName);

  REXCG_TRACE("Recompilation complete.");

  auto& recomp_files = tmpl_data["recomp_files"];
  recomp_files = nlohmann::json::array();
  for (size_t i = 0; i < buckets.size(); ++i) {
    recomp_files.push_back(std::format("{}_recomp.{}.cpp", project_name, i));
  }
  if (variant.empty()) {
    REXCG_TRACE("Recompile: generating sources.cmake");
    out_ = RenderWithJSON(registry, "codegen/sources_cmake", tmpl_data);
    QueueOutput("sources.cmake");
  } else {
    VariantInfo info;
    info.name = variant;
    info.section_digest = GetBinary().GetSectionDigest();
    info.addresses = GetConfig().named_addresses;
    info.named_functions = ListNamedFunctions(all_functions, shim_by_addr,
                                              static_cast<u32>(GetAnalysisState().entry_point));
    info.sources = {std::format("{}_init.cpp", project_name),
                    std::format("{}_register.cpp", project_name)};
    for (const auto& file : recomp_files) {
      info.sources.push_back(file.get<std::string>());
    }
    out_ = info.ToJSON().dump(2);
    QueueOutput(kVariantInfoFileName);
  }

  return FlushPendingWrites();
}

void CodegenWriter::QueueOutput(const std::string_view name) {
  if (!out_.empty()) {
    pending_writes_.emplace_back(std::string(name), std::move(out_));
    out_.clear();
  }
}

bool CodegenWriter::FlushPendingWrites() {
  const std::string& project = GetConfig().project_name;
  std::vector<std::string> kept;
  if (!GetConfig().variant.empty()) {
    kept = {std::format("{}_slots.h", project), std::format("{}_slots.cpp", project)};
  }
  const bool ok =
      FlushOutputs(ctx_.GetConfigDir() / GetConfig().out_directory_path, project, pending_writes_,
                   written_files_, unchanged_files_, deleted_files_, kept);
  pending_writes_.clear();
  return ok;
}

bool FlushOutputs(const std::filesystem::path& output_path, std::string_view project_name,
                  const std::vector<std::pair<std::string, std::string>>& writes,
                  std::vector<std::string>& written, std::vector<std::string>& unchanged,
                  std::vector<std::string>& deleted, std::span<const std::string> kept) {
  std::unordered_set<std::string> emitted(kept.begin(), kept.end());
  emitted.reserve(writes.size());

  // A swallowed failure would be stamped as success and skipped on the next run.
  bool ok = true;

  for (const auto& [filename, content] : writes) {
    emitted.insert(filename);
    auto file_path = output_path / filename;

    switch (WriteIfChanged(file_path, content)) {
      case WriteOutcome::kFailed:
        REXCG_ERROR("Failed to write {}", file_path.string());
        ok = false;
        break;
      case WriteOutcome::kUnchanged:
        REXCG_TRACE("Unchanged, skipping write: {}", file_path.string());
        unchanged.push_back(filename);
        break;
      case WriteOutcome::kWritten:
        REXCG_TRACE("Wrote {} bytes to {}", content.size(), file_path.string());
        written.push_back(filename);
        break;
    }
  }

  for (const auto& entry : std::filesystem::directory_iterator(output_path)) {
    if (!entry.is_regular_file())
      continue;
    auto filename = entry.path().filename().string();
    if (emitted.contains(filename))
      continue;
    if (!IsGeneratedOutputName(filename, project_name))
      continue;

    std::error_code ec;
    std::filesystem::remove(entry.path(), ec);
    if (ec) {
      REXCG_ERROR("Failed to delete stale output {}: {}", entry.path().string(), ec.message());
      continue;
    }
    REXCG_TRACE("Deleted stale output: {}", entry.path().string());
    deleted.push_back(filename);
  }
  return ok;
}

}  // namespace rex::codegen
