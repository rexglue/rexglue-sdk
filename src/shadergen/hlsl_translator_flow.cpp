/**
 * @file        shadergen/hlsl_translator_flow.cpp
 * @brief       Control flow of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     The structuring rules follow XenosRecomp (hedge-dev and contributors, 2025, MIT
 *              license).
 */

#include <algorithm>
#include <format>
#include <utility>
#include <vector>

#include "shadergen/hlsl_translator.h"

namespace rex::gpu {

namespace {

enum class Shape : u8 { kNone, kCond, kUncond, kLoopStart, kLoopEnd };

struct Summary {
  Shape shape = Shape::kNone;
  u32 target = 0;
};

/**
 * Walks the control flow of a program and decides where its blocks open and close. Xenos control
 * flow in practice is structured code lowered to forward jumps, namely a conditional jump over a
 * then block, a then block that ends in an unconditional jump over an else block, and pairs of loop
 * start and loop end. The compiler may retarget the jump that ends a then block at an enclosing
 * merge point.
 */
class Structurer {
 public:
  Structurer(const std::vector<Summary>& summary, const std::map<u32, u32>& loop_end_for,
             std::map<u32, u32>& close_before, std::set<u32>& else_at)
      : summary_(summary),
        loop_end_for_(loop_end_for),
        close_before_(close_before),
        else_at_(else_at) {}

  /**
   * Structures the region [lo, hi) whose control flow continues at `cont` after hi.
   *
   * @param lo The first instruction of the region.
   * @param hi One past the last instruction of the region.
   * @param cont Where control flows after the region.
   * @return False when a shape in the region has no structured form.
   */
  bool Region(u32 lo, u32 hi, u32 cont) {
    u32 i = lo;
    while (i < hi) {
      const Summary& item = summary_[i];
      switch (item.shape) {
        case Shape::kUncond:
          // A jump that ends a region and goes to its continuation does nothing once structured.
          if (i + 1 == hi && (item.target == cont || item.target == hi)) {
            i = hi;
          } else {
            return false;
          }
          break;
        case Shape::kCond: {
          const u32 target = item.target;
          if (target > hi) {
            if (target != cont) {
              return false;
            }
            ++close_before_[hi];
            if (!Region(i + 1, hi, cont)) {
              return false;
            }
            i = hi;
          } else if (target < hi && target - 1 > i &&
                     summary_[target - 1].shape == Shape::kUncond &&
                     summary_[target - 1].target != target) {
            // The instruction before the target jumps over an else block to a merge point.
            const u32 merge = summary_[target - 1].target;
            if (merge == cont || merge == hi) {
              else_at_.insert(target);
              ++close_before_[hi];
              if (!Region(i + 1, target - 1, merge == cont ? cont : hi)) {
                return false;
              }
              if (!Region(target, hi, cont)) {
                return false;
              }
              i = hi;
            } else if (merge < hi) {
              else_at_.insert(target);
              ++close_before_[merge];
              if (!Region(i + 1, target - 1, merge)) {
                return false;
              }
              if (!Region(target, merge, merge)) {
                return false;
              }
              i = merge;
            } else {
              return false;
            }
          } else {
            // A plain if. A then block that ends in a jump to the target has an empty else, and
            // that jump does nothing once structured.
            ++close_before_[target];
            if (!Region(i + 1, target, target == hi ? cont : target)) {
              return false;
            }
            i = target;
          }
          break;
        }
        case Shape::kLoopStart: {
          const auto loop_end = loop_end_for_.find(i);
          if (loop_end == loop_end_for_.end() || loop_end->second >= hi) {
            return false;
          }
          if (!Region(i + 1, loop_end->second, loop_end->second)) {
            return false;
          }
          i = loop_end->second + 1;
          break;
        }
        case Shape::kLoopEnd:
          return false;
        case Shape::kNone:
          ++i;
          break;
      }
    }
    return true;
  }

 private:
  const std::vector<Summary>& summary_;
  const std::map<u32, u32>& loop_end_for_;
  std::map<u32, u32>& close_before_;
  std::set<u32>& else_at_;
};

}  // namespace

void HLSLShaderTranslator::ProcessLabel(u32 /*cf_index*/) {
  label_pending_ = true;
}

void HLSLShaderTranslator::ProcessControlFlowInstructionBegin(u32 /*cf_index*/) {
  if (label_pending_) {
    ForgetAllCompareTaps();
  }
  exported_color_mask_ |= exec_color_mask_;
  exec_color_mask_ = 0;
  nodes_.emplace_back();
  nodes_.back().is_label = label_pending_;
  label_pending_ = false;
  indent_ = 0;
}

void HLSLShaderTranslator::ProcessControlFlowInstructionEnd(u32 /*cf_index*/) {
  indent_ = 0;
}

void HLSLShaderTranslator::BeginExecPredicate(const ParsedExecInstruction& instr) {
  switch (instr.type) {
    case ParsedExecInstruction::Type::kUnconditional:
      break;
    case ParsedExecInstruction::Type::kConditional:
      OpenBlock(std::format("if ({})", GetBoolTest(instr.bool_constant_index, instr.condition)));
      break;
    case ParsedExecInstruction::Type::kPredicated:
      OpenBlock(std::format("if ({})", GetPredicateTest(instr.condition)));
      break;
  }
}

void HLSLShaderTranslator::ProcessExecInstructionBegin(const ParsedExecInstruction& instr) {
  instruction_address_ = instr.instruction_address;
  nodes_.back().kind = CfNode::Kind::kExec;
  exec_condition_ = {instr.type == ParsedExecInstruction::Type::kConditional,
                     instr.bool_constant_index, instr.condition};
  exec_is_predicated_ = instr.type == ParsedExecInstruction::Type::kPredicated;
  BeginExecPredicate(instr);
}

void HLSLShaderTranslator::ProcessExecInstructionEnd(const ParsedExecInstruction& instr) {
  CfNode& node = nodes_.back();
  if (instr.is_end) {
    node.is_end = true;
    node.end_at = node.lines.size();
    node.end_indent = indent_;
  }
  if (instr.type != ParsedExecInstruction::Type::kUnconditional) {
    CloseBlock();
  }
  exec_condition_ = {};
  exec_is_predicated_ = false;
}

void HLSLShaderTranslator::ProcessJumpInstruction(const ParsedJumpInstruction& instr) {
  CfNode& node = nodes_.back();
  ForgetAllCompareTaps();
  node.kind = CfNode::Kind::kJump;
  node.target = instr.target_address;
  switch (instr.type) {
    case ParsedJumpInstruction::Type::kUnconditional:
      break;
    case ParsedJumpInstruction::Type::kConditional:
      node.taken = GetBoolTest(instr.bool_constant_index, instr.condition);
      node.not_taken = GetBoolTest(instr.bool_constant_index, !instr.condition);
      break;
    case ParsedJumpInstruction::Type::kPredicated:
      node.taken = GetPredicateTest(instr.condition);
      node.not_taken = GetPredicateTest(!instr.condition);
      break;
  }
}

void HLSLShaderTranslator::ProcessLoopStartInstruction(const ParsedLoopStartInstruction& instr) {
  CfNode& node = nodes_.back();
  ForgetAllCompareTaps();
  node.kind = CfNode::Kind::kLoopStart;
  node.target = instr.loop_skip_address;
  node.is_repeat = instr.is_repeat;
  node.loop_constant = GetLoopConstant(instr.loop_constant_index);
}

void HLSLShaderTranslator::ProcessLoopEndInstruction(const ParsedLoopEndInstruction& instr) {
  CfNode& node = nodes_.back();
  ForgetAllCompareTaps();
  node.kind = CfNode::Kind::kLoopEnd;
  node.target = instr.loop_body_address;
  node.loop_constant = GetLoopConstant(instr.loop_constant_index);
  if (instr.is_predicated_break) {
    node.break_condition = GetPredicateTest(instr.predicate_condition);
  }
}

void HLSLShaderTranslator::ProcessCallInstruction(const ParsedCallInstruction& /*instr*/) {
  Refuse("call");
}

void HLSLShaderTranslator::ProcessReturnInstruction(const ParsedReturnInstruction& /*instr*/) {
  Refuse("return");
}

bool HLSLShaderTranslator::Structure(StructurePlan& plan) const {
  const u32 count = static_cast<u32>(nodes_.size());
  std::vector<Summary> summary(count);
  std::vector<u32> loop_starts;
  std::map<u32, u32> loop_end_for;
  for (u32 i = 0; i < count; ++i) {
    const CfNode& node = nodes_[i];
    switch (node.kind) {
      case CfNode::Kind::kJump:
        // Only forward jumps structure.
        if (node.target <= i) {
          return false;
        }
        summary[i] = {node.taken.empty() ? Shape::kUncond : Shape::kCond, node.target};
        break;
      case CfNode::Kind::kLoopStart:
        loop_starts.push_back(i);
        summary[i].shape = Shape::kLoopStart;
        break;
      case CfNode::Kind::kLoopEnd:
        if (loop_starts.empty()) {
          return false;
        }
        loop_end_for[loop_starts.back()] = i;
        loop_starts.pop_back();
        summary[i].shape = Shape::kLoopEnd;
        break;
      case CfNode::Kind::kNone:
      case CfNode::Kind::kExec:
        break;
    }
  }
  if (!loop_starts.empty()) {
    return false;
  }
  // The skip address of a loop start must follow its loop end, and the repeat address of a loop
  // end must follow its loop start, because the structured loop has no other way out or back.
  for (const auto& [start, end] : loop_end_for) {
    if (nodes_[start].target != end + 1 || nodes_[end].target != start + 1) {
      return false;
    }
  }
  Structurer structurer(summary, loop_end_for, plan.close_before, plan.else_at);
  return structurer.Region(0, count, count);
}

void HLSLShaderTranslator::TrackColorExport(const ParsedALUInstruction& instr) {
  u32 mask = 0;
  for (const InstructionResult* result :
       {&instr.vector_and_constant_result, &instr.scalar_result}) {
    if (result->storage_target == InstructionStorageTarget::kColor && result->storage_index == 0) {
      mask |= result->GetUsedWriteMask();
    }
  }
  usage_.rewrites_color |= mask != 0 && exported_color_mask_ == 0b1111;
  if (!is_pixel_ || instr.is_predicated || exec_condition_.is_bool || exec_is_predicated_) {
    return;
  }
  const bool can_skip = std::ranges::any_of(nodes_, [](const CfNode& node) {
    return node.kind != CfNode::Kind::kNone && node.kind != CfNode::Kind::kExec;
  });
  if (!can_skip) {
    exec_color_mask_ |= mask;
  }
}

bool HLSLShaderTranslator::IsColorExported() const {
  const Shader& shader = GetCurrentShader();
  return omits_late_kills_ && exported_color_mask_ == 0b1111 &&
         shader.GetWritesColorTargets() == 0b0001 && !shader.IsDepthWritten();
}

bool HLSLShaderTranslator::HasAlphaTest() const {
  const bool writes_color_0 = ((container_.GetPixelOutputs() & 0xFu) | color_outputs_) & 1u;
  return is_pixel_ && layout_.alpha_test && writes_color_0;
}

bool HLSLShaderTranslator::DeclaresVertexIndex() const {
  return !is_pixel_ && GetRegisterCount() > 0 &&
         (!layout_.trim_output || registers_used_.count(0) != 0);
}

void HLSLShaderTranslator::TrackVertexIndexWrite(const InstructionResult& result) {
  if (is_pixel_ || result.storage_target != InstructionStorageTarget::kRegister ||
      result.storage_index != 0 || !(result.original_write_mask & 0b0001)) {
    return;
  }
  vertex_index_written_ = true;
  vertex_index_write_nodes_.insert(static_cast<u32>(nodes_.size() - 1));
}

void HLSLShaderTranslator::FindLoopedVertexFetches() {
  if (input_fetch_nodes_.empty() || vertex_index_write_nodes_.empty()) {
    return;
  }
  std::vector<std::pair<u32, u32>> ranges;
  for (u32 i = 0; i < nodes_.size(); ++i) {
    const CfNode& node = nodes_[i];
    const bool repeats = node.kind == CfNode::Kind::kLoopEnd || node.kind == CfNode::Kind::kJump;
    if (repeats && node.target <= i) {
      ranges.emplace_back(node.target, i);
    }
  }
  std::sort(ranges.begin(), ranges.end());
  std::vector<std::pair<u32, u32>> merged;
  for (const auto& range : ranges) {
    if (!merged.empty() && range.first <= merged.back().second) {
      merged.back().second = std::max(merged.back().second, range.second);
    } else {
      merged.push_back(range);
    }
  }
  for (const auto& [first, last] : merged) {
    const auto in_range = [&](u32 node) { return node >= first && node <= last; };
    if (!std::any_of(vertex_index_write_nodes_.begin(), vertex_index_write_nodes_.end(),
                     in_range)) {
      continue;
    }
    for (const auto& [address, node] : input_fetch_nodes_) {
      if (in_range(node)) {
        found_looped_fetches_.insert(address);
      }
    }
  }
}

std::string_view HLSLShaderTranslator::GetMissingSharedConstant() const {
  if (!is_pixel_ && layout_.half_pixel_offset && !layout_.FindSharedConstant(kHalfPixelOffset)) {
    return kHalfPixelOffset;
  }
  if (!is_pixel_ && !layout_.FindSharedConstant(kPointSize)) {
    return kPointSize;
  }
  if (writes_point_size_) {
    for (const std::string_view name : {kPointSizeMin, kPointSizeMax}) {
      if (!layout_.FindSharedConstant(name)) {
        return name;
      }
    }
  }
  if (DeclaresVertexIndex() || has_vertex_fetch_) {
    for (const std::string_view name : {kVertexIndexOffset, kVertexIndexMin, kVertexIndexMax}) {
      if (!layout_.FindSharedConstant(name)) {
        return name;
      }
    }
  }
  if (reads_texture_fetch_constants_ &&
      !layout_.FindSharedConstant(xenos::kTextureFetchConstantsName)) {
    return xenos::kTextureFetchConstantsName;
  }
  if (uses_exact_textures_ && !layout_.FindSharedConstant(xenos::kExactTextureIndexesName)) {
    return xenos::kExactTextureIndexesName;
  }
  if (reads_vertex_buffers_ && !layout_.FindSharedConstant(xenos::kVertexElementsName)) {
    return xenos::kVertexElementsName;
  }
  return {};
}

std::vector<std::string> HLSLShaderTranslator::GetEpilogue(u32 indent) const {
  const std::string tabs(indent, '\t');
  std::vector<std::string> lines;
  if (is_pixel_) {
    if (kills_pixel_) {
      lines.push_back("#ifdef __spirv__");
      lines.push_back(tabs + "if (pixelKilled)");
      lines.push_back(tabs + "{");
      lines.push_back(tabs + "\tdiscard;");
      lines.push_back(tabs + "}");
      lines.push_back("#endif");
    }
    if (HasAlphaTest()) {
      if (layout_.alpha_test_variants) {
        lines.push_back(std::format("#ifndef {}", kNoAlphaTestDefine));
      }
      lines.push_back(tabs + "rexAlphaTest(oC0.w);");
      if (layout_.alpha_test_variants) {
        lines.push_back("#endif");
      }
    }
  } else {
    if (layout_.FindSharedConstant(kPositionScale)) {
      lines.push_back(tabs + std::format("oPos.xy = oPos.xy * {} + {} * oPos.w;", kPositionScale,
                                         kPositionOffset));
    }
    if (layout_.half_pixel_offset) {
      lines.push_back(tabs + std::format("oPos.xy += {} * oPos.w;", kHalfPixelOffset));
    }
  }
  return lines;
}

std::string HLSLShaderTranslator::RenderStructured(const StructurePlan& plan) const {
  std::string out;
  u32 level = 1;
  u32 loop_depth = 0;
  std::vector<bool> loop_has_scope;

  const auto emit = [&out](u32 tabs, const std::string& text) {
    out.append(tabs, '\t');
    out += text;
    out += '\n';
  };
  const auto close_blocks = [&](size_t index) {
    const auto found = plan.close_before.find(static_cast<u32>(index));
    if (found == plan.close_before.end()) {
      return;
    }
    for (u32 i = 0; i < found->second; ++i) {
      --level;
      emit(level, "}");
    }
  };

  // The shader finishes by falling out of the last instruction. An end anywhere else, or inside a
  // loop, has to do what the end of the shader does and return.
  size_t last_code = nodes_.size();
  for (size_t i = 0; i < nodes_.size(); ++i) {
    if (nodes_[i].kind != CfNode::Kind::kNone) {
      last_code = i;
    }
  }

  for (size_t index = 0; index < nodes_.size(); ++index) {
    close_blocks(index);
    if (plan.else_at.count(static_cast<u32>(index))) {
      --level;
      emit(level, "}");
      emit(level, "else");
      emit(level, "{");
      ++level;
    }
    const CfNode& node = nodes_[index];
    switch (node.kind) {
      case CfNode::Kind::kNone:
        break;
      case CfNode::Kind::kExec: {
        const std::string loop_address =
            loop_depth ? std::format("loopAddress{}", loop_depth) : std::string("0");
        const auto emit_end = [&]() {
          if (index == last_code && loop_depth == 0) {
            return;
          }
          const u32 tabs = level + node.end_indent;
          for (const std::string& line : GetEpilogue(tabs)) {
            out += line;
            out += '\n';
          }
          emit(tabs, "return;");
        };
        for (size_t i = 0; i < node.lines.size(); ++i) {
          if (node.is_end && i == node.end_at) {
            emit_end();
          }
          emit(level + node.lines[i].indent,
               ReplaceAll(node.lines[i].text, "loopAddress.x", loop_address));
        }
        if (node.is_end && node.end_at >= node.lines.size()) {
          emit_end();
        }
        break;
      }
      case CfNode::Kind::kJump:
        // An unconditional jump is the end of a then block. The else block takes its place.
        if (!node.taken.empty()) {
          emit(level, std::format("if ({})", node.not_taken));
          emit(level, "{");
          ++level;
        }
        break;
      case CfNode::Kind::kLoopStart: {
        ++loop_depth;
        const std::string count = std::format("(uint({}.x) & 0xFFu)", node.loop_constant);
        const std::string counter = std::format("loopIndex{}", loop_depth);
        loop_has_scope.push_back(reads_loop_address_);
        if (reads_loop_address_) {
          const std::string start =
              node.is_repeat ? (loop_depth > 1 ? std::format("loopAddress{}", loop_depth - 1)
                                               : std::string("0"))
                             : std::format("{}.y & 0xFF", node.loop_constant);
          emit(level, "{");
          ++level;
          emit(level, std::format("int loopBase{} = {};", loop_depth, start));
        }
        emit(level, std::format("for (uint {0} = 0u; {0} < {1}; ++{0})", counter, count));
        emit(level, "{");
        ++level;
        if (reads_loop_address_) {
          emit(level, std::format("int loopAddress{0} = loopBase{0} + int({1}) * {2}.z;",
                                  loop_depth, counter, node.loop_constant));
        }
        break;
      }
      case CfNode::Kind::kLoopEnd:
        if (!node.break_condition.empty()) {
          emit(level, std::format("if ({})", node.break_condition));
          emit(level + 1, "break;");
        }
        --level;
        emit(level, "}");
        if (loop_has_scope.back()) {
          --level;
          emit(level, "}");
        }
        loop_has_scope.pop_back();
        --loop_depth;
        break;
    }
  }
  close_blocks(nodes_.size());
  return out;
}

std::string HLSLShaderTranslator::RenderSwitch() const {
  std::string out;
  const auto emit = [&out](u32 tabs, const std::string& text) {
    out.append(tabs, '\t');
    out += text;
    out += '\n';
  };
  emit(1, "uint pc = 0u;");
  emit(1, "while (true)");
  emit(1, "{");
  emit(2, "switch (pc)");
  emit(2, "{");
  emit(2, "case 0:");
  for (size_t index = 0; index < nodes_.size(); ++index) {
    const CfNode& node = nodes_[index];
    if (index != 0 && node.is_label) {
      emit(2, std::format("case {}:", index));
    }
    switch (node.kind) {
      case CfNode::Kind::kNone:
        break;
      case CfNode::Kind::kExec:
        if (node.lines.empty() && !node.is_end) {
          break;
        }
        // A later case label cannot jump past a declaration of the same scope.
        emit(3, "{");
        for (size_t i = 0; i < node.lines.size(); ++i) {
          if (node.is_end && i == node.end_at) {
            emit(4 + node.end_indent, "break;");
          }
          emit(4 + node.lines[i].indent, node.lines[i].text);
        }
        if (node.is_end && node.end_at >= node.lines.size()) {
          emit(4 + node.end_indent, "break;");
        }
        emit(3, "}");
        break;
      case CfNode::Kind::kJump:
        if (node.taken.empty()) {
          emit(3, std::format("pc = {}u;", node.target));
          emit(3, "continue;");
        } else {
          emit(3, std::format("if ({})", node.taken));
          emit(3, "{");
          emit(4, std::format("pc = {}u;", node.target));
          emit(4, "continue;");
          emit(3, "}");
        }
        break;
      case CfNode::Kind::kLoopStart:
        emit(3, "{");
        emit(4, std::format("int4 loopConstant = {};", node.loop_constant));
        // A count of 0 skips the loop before the push to keep the count of an enclosing loop.
        emit(4, "uint count = uint(loopConstant.x) & 0xFFu;");
        emit(4, "if (count == 0u)");
        emit(4, "{");
        emit(5, std::format("pc = {}u;", node.target));
        emit(5, "continue;");
        emit(4, "}");
        emit(4, "loopCount = uint4(count, loopCount.xyz);");
        emit(4, std::format("loopAddress = int4({}, loopAddress.xyz);",
                            node.is_repeat ? "loopAddress.x" : "loopConstant.y & 0xFF"));
        emit(3, "}");
        break;
      case CfNode::Kind::kLoopEnd:
        emit(3, "{");
        emit(4, std::format("int4 loopConstant = {};", node.loop_constant));
        emit(4, "uint count = loopCount.x - 1u;");
        emit(4,
             std::format("bool breakLoop = {};", node.break_condition.empty()
                                                     ? std::string("count == 0u")
                                                     : "count == 0u || " + node.break_condition));
        emit(4, "if (breakLoop)");
        emit(4, "{");
        emit(5, "loopCount = uint4(loopCount.yzw, 0u);");
        emit(5, "loopAddress = int4(loopAddress.yzw, 0);");
        emit(4, "}");
        emit(4, "else");
        emit(4, "{");
        emit(5, "loopCount.x = count;");
        emit(5, "loopAddress.x += loopConstant.z;");
        emit(5, std::format("pc = {}u;", node.target));
        emit(5, "continue;");
        emit(4, "}");
        emit(3, "}");
        break;
    }
  }
  emit(2, "}");
  emit(2, "break;");
  emit(1, "}");
  return out;
}

}  // namespace rex::gpu
