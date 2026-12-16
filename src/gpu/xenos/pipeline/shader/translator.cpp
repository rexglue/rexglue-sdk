/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2015 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <span>
#include <atomic>
#include <cstdarg>
#include <cstring>
#include <iterator>
#include <set>
#include <string>
#include <utility>

#include <rex/assert.h>
#include "gpu/xenos/pipeline/shader/translator.h"
#include <rex/logging/log_category.h>
#include <rex/bit.h>

namespace rex::gpu {

using namespace xenos::ucode;

/**
 * Gathers bindings, register and constant usage and memory export state, and formats the ucode
 * disassembly when disassemble is set or dump_path is not empty.
 *
 * Xenos microcode follows the Adreno A2XX ISA with a slightly different format, so freedreno
 * behavior cannot be assumed to match.
 *
 * Any `alloc`, not only `alloc export`, flushes the previous memory export. Hardware yields and
 * serializes at end exports, which is not modeled. Each eM# write is propagated as potentially
 * written before every successor in the control flow graph.
 *
 * @param ucode_disasm_buffer Scratch storage, written only when disassembling.
 * @param dump_path Directory the microcode is dumped to, or empty to skip the dump.
 * @param disassemble Formats the ucode disassembly; forced on when dump_path is set.
 */
void Shader::AnalyzeUcode(string::StringBuffer& ucode_disasm_buffer, const std::string& dump_path,
                          bool disassemble) {
  if (is_ucode_analyzed_) {
    return;
  }
  string::StringBuffer* disasm =
      (disassemble || !dump_path.empty()) ? &ucode_disasm_buffer : nullptr;

  cf_pair_index_bound_ = static_cast<u32>(ucode_dwords_.size() / 3);
  // Without loops, calls and backward jumps, an instruction runs only after those before it.
  r0_x_may_be_written_ = false;
  for (u32 i = 0; i < cf_pair_index_bound_; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_dwords_.data() + size_t{i} * 3, cf_ab);
    for (u32 j = 0; j < 2; ++j) {
      const ControlFlowInstruction& cf = cf_ab[j];
      if (IsControlFlowOpcodeExec(cf.GetOpcode())) {
        cf_pair_index_bound_ = std::min(cf_pair_index_bound_, cf.exec.GetAddress());
      }
      switch (cf.GetOpcode()) {
        case ControlFlowOpcode::kCondCall:
          label_addresses_.insert(cf.cond_call.GetAddress());
          // The return comes back to the instruction after the call.
          label_addresses_.insert(i * 2 + j + 1);
          uses_subroutines_ = true;
          r0_x_may_be_written_ = true;
          break;
        case ControlFlowOpcode::kReturn:
          // A return outside a call goes on here.
          label_addresses_.insert(i * 2 + j + 1);
          uses_subroutines_ = true;
          break;
        case ControlFlowOpcode::kCondJmp:
          label_addresses_.insert(cf.cond_jmp.GetAddress());
          if (cf.cond_jmp.GetAddress() <= i * 2 + j) {
            r0_x_may_be_written_ = true;
          }
          break;
        case ControlFlowOpcode::kLoopStart:
          label_addresses_.insert(cf.loop_start.GetAddress());
          r0_x_may_be_written_ = true;
          break;
        case ControlFlowOpcode::kLoopEnd:
          label_addresses_.insert(cf.loop_end.GetAddress());
          r0_x_may_be_written_ = true;
          break;
        default:
          break;
      }
    }
  }

  if (!AreExecsInUcode()) {
    is_ucode_valid_ = false;
    cf_pair_index_bound_ = 0;
    label_addresses_.clear();
    is_ucode_analyzed_ = true;
    return;
  }

  if (disasm) {
    disasm->Reset();
  }
  VertexFetchInstruction previous_vfetch_full{};
  vfetch_full_fetched_with_vertex_index_ = false;
  u32 unique_texture_bindings = 0;
  for (u32 i = 0; i < cf_pair_index_bound_; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_dwords_.data() + size_t{i} * 3, cf_ab);
    for (u32 j = 0; j < 2; ++j) {
      u32 cf_index = i * 2 + j;
      if (disasm) {
        if (label_addresses_.find(cf_index) != label_addresses_.end()) {
          disasm->AppendFormat("                label L{}\n", cf_index);
        }
        disasm->AppendFormat("/* {:4d}.{} */ ", i, j);
      }

      const ControlFlowInstruction& cf = cf_ab[j];
      u32 bool_constant_index = UINT32_MAX;
      switch (cf.GetOpcode()) {
        case ControlFlowOpcode::kNop:
          if (disasm) {
            disasm->Append("      cnop\n");
          }
          break;
        case ControlFlowOpcode::kExec:
        case ControlFlowOpcode::kExecEnd: {
          ParsedExecInstruction instr;
          ParseControlFlowExec(cf.exec, cf_index, instr);
          GatherExecInformation(instr, previous_vfetch_full, unique_texture_bindings, disasm);
        } break;
        case ControlFlowOpcode::kCondExec:
        case ControlFlowOpcode::kCondExecEnd:
        case ControlFlowOpcode::kCondExecPredClean:
        case ControlFlowOpcode::kCondExecPredCleanEnd: {
          bool_constant_index = cf.cond_exec.GetBoolAddress();
          ParsedExecInstruction instr;
          ParseControlFlowCondExec(cf.cond_exec, cf_index, instr);
          GatherExecInformation(instr, previous_vfetch_full, unique_texture_bindings, disasm);
        } break;
        case ControlFlowOpcode::kCondExecPred:
        case ControlFlowOpcode::kCondExecPredEnd: {
          ParsedExecInstruction instr;
          ParseControlFlowCondExecPred(cf.cond_exec_pred, cf_index, instr);
          GatherExecInformation(instr, previous_vfetch_full, unique_texture_bindings, disasm);
        } break;
        case ControlFlowOpcode::kLoopStart: {
          ParsedLoopStartInstruction instr;
          ParseControlFlowLoopStart(cf.loop_start, cf_index, instr);
          if (disasm) {
            instr.Disassemble(disasm);
          }
          constant_register_map_.loop_bitmap |= static_cast<u32>(1) << instr.loop_constant_index;
        } break;
        case ControlFlowOpcode::kLoopEnd: {
          ParsedLoopEndInstruction instr;
          ParseControlFlowLoopEnd(cf.loop_end, cf_index, instr);
          if (disasm) {
            instr.Disassemble(disasm);
          }
          constant_register_map_.loop_bitmap |= static_cast<u32>(1) << instr.loop_constant_index;
        } break;
        case ControlFlowOpcode::kCondCall: {
          ParsedCallInstruction instr;
          ParseControlFlowCondCall(cf.cond_call, cf_index, instr);
          if (disasm) {
            instr.Disassemble(disasm);
          }
          if (instr.type == ParsedCallInstruction::Type::kConditional) {
            bool_constant_index = instr.bool_constant_index;
          }
        } break;
        case ControlFlowOpcode::kReturn: {
          ParsedReturnInstruction instr;
          ParseControlFlowReturn(cf.ret, cf_index, instr);
          if (disasm) {
            instr.Disassemble(disasm);
          }
        } break;
        case ControlFlowOpcode::kCondJmp: {
          ParsedJumpInstruction instr;
          ParseControlFlowCondJmp(cf.cond_jmp, cf_index, instr);
          if (disasm) {
            instr.Disassemble(disasm);
          }
          if (instr.type == ParsedJumpInstruction::Type::kConditional) {
            bool_constant_index = instr.bool_constant_index;
          }
        } break;
        case ControlFlowOpcode::kAlloc: {
          ParsedAllocInstruction instr;
          ParseControlFlowAlloc(cf.alloc, cf_index, GetType() == xenos::ShaderType::kVertex, instr);
          if (disasm) {
            instr.Disassemble(disasm);
          }
        } break;
        case ControlFlowOpcode::kMarkVSFetchDone:
          break;
        default:
          REX_UNHANDLED_CASE(cf.opcode);
          break;
      }
      if (bool_constant_index != UINT32_MAX) {
        constant_register_map_.bool_bitmap[bool_constant_index / 32] |=
            static_cast<u32>(1) << (bool_constant_index % 32);
      }
    }
  }
  if (disasm) {
    ucode_disassembly_ = disasm->ToString();
  }

  if (constant_register_map_.float_dynamic_addressing) {
    memset(constant_register_map_.float_bitmap, UINT8_MAX,
           sizeof(constant_register_map_.float_bitmap));
  }
  constant_register_map_.float_count =
      ConstantRegisterMap::HasOutOfRangeFloatConstant(constant_register_map_.float_bitmap);
  for (int i = 0; i < 4; ++i) {
    // Each bit is 1 vec4 of 4 floats.
    constant_register_map_.float_count += rex::BitCount(constant_register_map_.float_bitmap[i]);
  }

  if (!cf_memexport_info_.empty()) {
    std::vector<u32> successor_stack;
    const u32 cf_index_count = cf_pair_index_bound_ * 2;
    for (u32 i = 0; i < cf_pair_index_bound_; ++i) {
      ControlFlowInstruction em_writing_cf_ab[2];
      UnpackControlFlowInstructions(ucode_dwords_.data() + size_t{i} * 3, em_writing_cf_ab);
      for (u32 j = 0; j < 2; ++j) {
        u32 em_writing_cf_index = i * 2 + j;
        u32 em_written_by_cf_instr =
            cf_memexport_info_[em_writing_cf_index].em_potentially_written_by_exec;
        if (em_writing_cf_ab[j].GetOpcode() == ControlFlowOpcode::kCondCall) {
          em_written_by_cf_instr = memexport_em_written_;
        }
        if (!em_written_by_cf_instr) {
          continue;
        }

        bool is_successor_graph_head = true;
        successor_stack.push_back(em_writing_cf_index);
        while (!successor_stack.empty()) {
          u32 successor_cf_index = successor_stack.back();
          successor_stack.pop_back();

          ControlFlowMemExportState& successor_memexport_info =
              cf_memexport_info_[successor_cf_index];
          if ((successor_memexport_info.em_potentially_written_before & em_written_by_cf_instr) ==
              em_written_by_cf_instr) {
            continue;
          }
          if (!is_successor_graph_head) {
            successor_memexport_info.em_potentially_written_before |= em_written_by_cf_instr;
          }
          is_successor_graph_head = false;

          ControlFlowInstruction successor_cf_ab[2];
          UnpackControlFlowInstructions(ucode_dwords_.data() + size_t{successor_cf_index >> 1} * 3,
                                        successor_cf_ab);
          const ControlFlowInstruction& successor_cf = successor_cf_ab[successor_cf_index & 1];

          // Control flow past the last instruction ends the shader.
          auto push_successor = [&](u32 cf_index) {
            if (cf_index < cf_index_count) {
              successor_stack.push_back(cf_index);
            } else {
              memexport_em_potentially_written_before_end_ |= em_written_by_cf_instr;
            }
          };
          bool next_instr_is_new_successor = true;
          switch (successor_cf.GetOpcode()) {
            case ControlFlowOpcode::kExecEnd:
              memexport_em_potentially_written_before_end_ |= em_written_by_cf_instr;
              next_instr_is_new_successor = false;
              break;
            case ControlFlowOpcode::kCondExecEnd:
            case ControlFlowOpcode::kCondExecPredEnd:
            case ControlFlowOpcode::kCondExecPredCleanEnd:
              memexport_em_potentially_written_before_end_ |= em_written_by_cf_instr;
              break;
            case ControlFlowOpcode::kLoopStart:
              push_successor(successor_cf.loop_start.GetAddress());
              break;
            case ControlFlowOpcode::kLoopEnd:
              push_successor(successor_cf.loop_end.GetAddress());
              break;
            case ControlFlowOpcode::kCondCall:
              push_successor(successor_cf.cond_call.GetAddress());
              break;
            case ControlFlowOpcode::kReturn:
              next_instr_is_new_successor = false;
              break;
            case ControlFlowOpcode::kCondJmp:
              push_successor(successor_cf.cond_jmp.GetAddress());
              if (successor_cf.cond_jmp.IsUnconditional()) {
                next_instr_is_new_successor = false;
              }
              break;
            case ControlFlowOpcode::kAlloc:
              next_instr_is_new_successor = false;
              break;
            default:
              break;
          }
          if (next_instr_is_new_successor) {
            push_successor(successor_cf_index + 1);
          }
        }
      }
    }
  }

  const alu::Precision alu_precision = GetAluPrecision();
  if (GetType() == xenos::ShaderType::kPixel ||
      (GetType() == xenos::ShaderType::kVertex &&
       (alu_precision.exact_scalar_estimates || alu_precision.round_toward_zero))) {
    GatherAluRoundingSensitivity();
  }
  if (GetType() == xenos::ShaderType::kPixel) {
    GatherTextureFetchCoordinateSources();
  }
  GatherMemExportAddressSteps();

  is_ucode_analyzed_ = true;

  if (!dump_path.empty() && !GetUcodeData().empty()) {
    DumpUcode(dump_path);
  }
}

namespace {

/**
 * Temporary register components, 4 bits per register, and the previous scalar result, whose values
 * may reach a rounding-sensitive use.
 */
struct RoundingSensitiveValues {
  u64 registers[xenos::kMaxShaderTempRegisters / 16] = {};
  bool previous_scalar = false;

  bool operator==(const RoundingSensitiveValues& other) const {
    return !std::memcmp(registers, other.registers, sizeof(registers)) &&
           previous_scalar == other.previous_scalar;
  }
  void Merge(const RoundingSensitiveValues& other) {
    for (size_t i = 0; i < std::size(registers); ++i) {
      registers[i] |= other.registers[i];
    }
    previous_scalar = previous_scalar || other.previous_scalar;
  }

  // aL-relative addressing may access any register.
  u32 GetComponents(u32 reg, bool is_relative, u32 components) const {
    if (!is_relative) {
      return static_cast<u32>(registers[reg >> 4] >> ((reg & 15) * 4)) & components;
    }
    u64 any_register = 0;
    for (u64 registers_16 : registers) {
      any_register |= registers_16;
    }
    any_register |= any_register >> 32;
    any_register |= any_register >> 16;
    any_register |= any_register >> 8;
    any_register |= any_register >> 4;
    return static_cast<u32>(any_register) & components;
  }
  void Add(u32 reg, bool is_relative, u32 components) {
    if (!is_relative) {
      registers[reg >> 4] |= static_cast<u64>(components) << ((reg & 15) * 4);
      return;
    }
    for (u64& registers_16 : registers) {
      registers_16 |= static_cast<u64>(components) * UINT64_C(0x1111111111111111);
    }
  }

  // Components of an ALU result that may reach a rounding-sensitive use, or only a vertex fetch
  // address.
  u32 GetResultComponents(const InstructionResult& result, bool vertex_fetch_addresses_only) const {
    const u32 components = result.GetUsedResultComponents();
    switch (result.storage_target) {
      case InstructionStorageTarget::kRegister:
        return GetComponents(
            result.storage_index,
            result.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute,
            components);
      case InstructionStorageTarget::kExportAddress:
      case InstructionStorageTarget::kExportData:
        return vertex_fetch_addresses_only ? 0 : components;
      case InstructionStorageTarget::kPosition:
        // Z and W are clipped exactly at the near and far planes, so geometry on a plane must not
        // round past it.
        return vertex_fetch_addresses_only ? 0 : components & 0b1100;
      default:
        return 0;
    }
  }
  void RemoveResult(const InstructionResult& result) {
    if (result.storage_target == InstructionStorageTarget::kRegister &&
        result.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute) {
      registers[result.storage_index >> 4] &=
          ~(static_cast<u64>(result.GetUsedWriteMask()) << ((result.storage_index & 15) * 4));
    }
  }
  void AddOperand(const InstructionOperand& operand, u32 operand_components) {
    if (operand.storage_source != InstructionStorageSource::kRegister) {
      return;
    }
    u32 components = 0;
    for (u32 i = 0; i < 4; ++i) {
      const SwizzleSource component = operand.GetComponent(i);
      if ((operand_components & (1 << i)) && component <= SwizzleSource::kW) {
        components |= 1 << static_cast<u32>(component);
      }
    }
    Add(operand.storage_index,
        operand.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute, components);
  }
};

/**
 * Goes back over an instruction from the values that may reach a rounding-sensitive use after it,
 * or only a vertex fetch address, and marks its ALU operations whose results may reach one.
 */
void GatherInstructionRoundingSensitivity(const u32* op_ptr, bool is_fetch,
                                          xenos::ShaderType shader_type,
                                          bool vertex_fetch_addresses_only,
                                          RoundingSensitiveValues& values, u8& alu_results) {
  if (is_fetch) {
    const auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
    if (op.GetOpcode() == FetchOpcode::kVertexFetch) {
      ParsedVertexFetchInstruction instr;
      ParseVertexFetchInstruction(op.GetVertexFetch(), op.GetVertexFetch(), instr);
      if (!instr.is_predicated) {
        values.RemoveResult(instr.result);
      }
      // A vfetch_mini reuses the address of the vfetch_full.
      if (!instr.is_mini_fetch) {
        values.AddOperand(instr.operands[0], 0b0001);
      }
    } else {
      ParsedTextureFetchInstruction instr;
      if (ParseTextureFetchInstruction(op.GetTextureFetch(), instr) && !instr.is_predicated) {
        values.RemoveResult(instr.result);
      }
    }
    return;
  }

  ParsedALUInstruction instr;
  ParseAluInstruction(*reinterpret_cast<const AluInstruction*>(op_ptr), shader_type, instr);

  const u32 vector_sensitive =
      values.GetResultComponents(instr.vector_and_constant_result, vertex_fetch_addresses_only);
  // Result components whose operands are needed, also for the operation's own rounding-sensitive
  // use of them.
  u32 vector_operands_used_for = vector_sensitive;
  bool vector_operands_used = vector_sensitive != 0;
  if (!vertex_fetch_addresses_only) {
    switch (instr.vector_opcode) {
      case AluVectorOpcode::kFrc:
      case AluVectorOpcode::kTrunc:
      case AluVectorOpcode::kFloor:
        vector_operands_used_for |= instr.vector_and_constant_result.GetUsedResultComponents();
        vector_operands_used = vector_operands_used_for != 0;
        break;
      case AluVectorOpcode::kMaxA:
        // a0 is set from W of the first operand.
        vector_operands_used = true;
        break;
      default:
        break;
    }
  }

  // Retaining also passes the previous scalar result on.
  const bool scalar_sensitive =
      values.GetResultComponents(instr.scalar_result, vertex_fetch_addresses_only) != 0 ||
      values.previous_scalar;
  bool scalar_operands_used = scalar_sensitive;
  if (!vertex_fetch_addresses_only) {
    switch (instr.scalar_opcode) {
      case AluScalarOpcode::kMaxAs:
      case AluScalarOpcode::kMaxAsf:
      case AluScalarOpcode::kFrcs:
      case AluScalarOpcode::kTruncs:
      case AluScalarOpcode::kFloors:
        scalar_operands_used = true;
        break;
      default:
        break;
    }
  }

  // Both operations read their operands before either writes its result.
  if (!instr.is_predicated) {
    values.RemoveResult(instr.vector_and_constant_result);
    values.RemoveResult(instr.scalar_result);
    if (instr.scalar_opcode != AluScalarOpcode::kRetainPrev) {
      values.previous_scalar = false;
    }
  }
  if (vector_operands_used) {
    for (u32 i = 0; i < instr.vector_operand_count; ++i) {
      values.AddOperand(instr.vector_operands[i],
                        GetAluVectorOpNeededSourceComponents(instr.vector_opcode, i + 1,
                                                             vector_operands_used_for));
    }
  }
  if (scalar_operands_used) {
    for (u32 i = 0; i < instr.scalar_operand_count; ++i) {
      const InstructionOperand& operand = instr.scalar_operands[i];
      values.AddOperand(operand, (UINT32_C(1) << operand.component_count) - 1);
    }
    switch (instr.scalar_opcode) {
      case AluScalarOpcode::kAddsPrev:
      case AluScalarOpcode::kMulsPrev:
      case AluScalarOpcode::kMulsPrev2:
      case AluScalarOpcode::kSubsPrev:
      case AluScalarOpcode::kRetainPrev:
        values.previous_scalar = true;
        break;
      default:
        break;
    }
  }

  if (vector_sensitive) {
    alu_results |= 0b01;
  }
  if (scalar_sensitive) {
    alu_results |= 0b10;
  }
}

/** The exec of each control flow instruction that is one, and where control may go after each. */
struct ControlFlowGraph {
  std::vector<ParsedExecInstruction> execs;
  std::vector<bool> is_exec;
  std::vector<std::vector<u32>> successors;
};

/** Gathers the control flow graph, with subroutines returning to after any call. */
void GatherControlFlowGraph(const u32* ucode_dwords, u32 cf_pair_index_bound,
                            ControlFlowGraph& graph) {
  const u32 cf_index_count = cf_pair_index_bound * 2;
  graph.execs.assign(cf_index_count, ParsedExecInstruction());
  graph.is_exec.assign(cf_index_count, false);
  graph.successors.assign(cf_index_count, std::vector<u32>());
  std::vector<u32> returns;
  std::vector<u32> return_targets;
  for (u32 i = 0; i < cf_pair_index_bound; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_dwords + size_t{i} * 3, cf_ab);
    for (u32 j = 0; j < 2; ++j) {
      const u32 cf_index = i * 2 + j;
      const ControlFlowInstruction& cf = cf_ab[j];
      std::vector<u32>& cf_successors = graph.successors[cf_index];
      auto add_successor = [&](u32 successor) {
        if (successor < cf_index_count) {
          cf_successors.push_back(successor);
        }
      };
      bool next_is_successor = true;
      switch (cf.GetOpcode()) {
        case ControlFlowOpcode::kExec:
        case ControlFlowOpcode::kExecEnd:
          ParseControlFlowExec(cf.exec, cf_index, graph.execs[cf_index]);
          graph.is_exec[cf_index] = true;
          next_is_successor = cf.GetOpcode() != ControlFlowOpcode::kExecEnd;
          break;
        case ControlFlowOpcode::kCondExec:
        case ControlFlowOpcode::kCondExecEnd:
        case ControlFlowOpcode::kCondExecPredClean:
        case ControlFlowOpcode::kCondExecPredCleanEnd:
          ParseControlFlowCondExec(cf.cond_exec, cf_index, graph.execs[cf_index]);
          graph.is_exec[cf_index] = true;
          break;
        case ControlFlowOpcode::kCondExecPred:
        case ControlFlowOpcode::kCondExecPredEnd:
          ParseControlFlowCondExecPred(cf.cond_exec_pred, cf_index, graph.execs[cf_index]);
          graph.is_exec[cf_index] = true;
          break;
        case ControlFlowOpcode::kLoopStart:
          add_successor(cf.loop_start.GetAddress());
          break;
        case ControlFlowOpcode::kLoopEnd:
          add_successor(cf.loop_end.GetAddress());
          break;
        case ControlFlowOpcode::kCondCall:
          add_successor(cf.cond_call.GetAddress());
          return_targets.push_back(cf_index + 1);
          break;
        case ControlFlowOpcode::kReturn:
          // A return outside a call is skipped.
          returns.push_back(cf_index);
          break;
        case ControlFlowOpcode::kCondJmp:
          add_successor(cf.cond_jmp.GetAddress());
          next_is_successor = !cf.cond_jmp.IsUnconditional();
          break;
        default:
          break;
      }
      if (next_is_successor) {
        add_successor(cf_index + 1);
      }
    }
  }
  for (u32 cf_index : returns) {
    for (u32 return_target : return_targets) {
      if (return_target < cf_index_count) {
        graph.successors[cf_index].push_back(return_target);
      }
    }
  }
}

/**
 * Backward data flow over the control flow graph from the rounding-sensitive uses, or only the
 * vertex fetch addresses. Marks the ALU results that may reach one and returns the values on entry
 * that may.
 */
RoundingSensitiveValues GatherEntryRoundingSensitivity(const u32* ucode_dwords,
                                                       xenos::ShaderType shader_type,
                                                       const ControlFlowGraph& graph,
                                                       bool vertex_fetch_addresses_only,
                                                       std::vector<u8>& alu_results) {
  const u32 cf_index_count = static_cast<u32>(graph.execs.size());
  std::vector<RoundingSensitiveValues> values_before(cf_index_count);
  bool values_changed;
  do {
    values_changed = false;
    for (u32 cf_index = cf_index_count; cf_index-- > 0;) {
      RoundingSensitiveValues values;
      for (u32 successor : graph.successors[cf_index]) {
        values.Merge(values_before[successor]);
      }
      if (graph.is_exec[cf_index]) {
        const ParsedExecInstruction& exec = graph.execs[cf_index];
        const RoundingSensitiveValues values_if_skipped = values;
        for (u32 i = exec.instruction_count; i-- > 0;) {
          const u32 address = exec.instruction_address + i;
          if (address >= alu_results.size()) {
            continue;
          }
          GatherInstructionRoundingSensitivity(
              ucode_dwords + size_t{address} * 3, ((exec.sequence >> (i * 2)) & 0b01) != 0,
              shader_type, vertex_fetch_addresses_only, values, alu_results[address]);
        }
        if (exec.type != ParsedExecInstruction::Type::kUnconditional) {
          values.Merge(values_if_skipped);
        }
      }
      if (!(values == values_before[cf_index])) {
        values_before[cf_index] = values;
        values_changed = true;
      }
    }
  } while (values_changed);
  return cf_index_count ? values_before[0] : RoundingSensitiveValues();
}

/** Fetch results may vary between pixels like any interpolant, see CoordinateSourceValues. */
constexpr u32 kFetchResultCoordinateSources = UINT32_C(0xFFFF0000);

/**
 * The values on entry that may reach each temporary register component and the previous scalar
 * result: bit r for the X or Y of temporary register r below 16, bit 16 + r for its Z or W, and
 * bits 16 to 31 for fetch results.
 */
struct CoordinateSourceValues {
  u32 registers[xenos::kMaxShaderTempRegisters][4] = {};
  u32 previous_scalar = 0;

  bool operator==(const CoordinateSourceValues& other) const {
    return !std::memcmp(registers, other.registers, sizeof(registers)) &&
           previous_scalar == other.previous_scalar;
  }
  void Merge(const CoordinateSourceValues& other) {
    for (u32 i = 0; i < xenos::kMaxShaderTempRegisters; ++i) {
      for (u32 j = 0; j < 4; ++j) {
        registers[i][j] |= other.registers[i][j];
      }
    }
    previous_scalar |= other.previous_scalar;
  }

  // aL-relative addressing may access any register.
  u32 GetOperandComponent(const InstructionOperand& operand, u32 component_index) const {
    if (operand.storage_source != InstructionStorageSource::kRegister) {
      return 0;
    }
    const SwizzleSource component = operand.GetComponent(component_index);
    if (component > SwizzleSource::kW) {
      return 0;
    }
    if (operand.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute) {
      return registers[operand.storage_index][static_cast<u32>(component)];
    }
    u32 any_register = 0;
    for (const u32(&register_components)[4] : registers) {
      any_register |= register_components[static_cast<u32>(component)];
    }
    return any_register;
  }
  /** Takes the sources of the result components before swizzling. */
  void SetResult(const InstructionResult& result, const u32 (&result_sources)[4],
                 bool is_predicated) {
    if (result.storage_target != InstructionStorageTarget::kRegister) {
      return;
    }
    const u32 used_write_mask = result.GetUsedWriteMask();
    for (u32 i = 0; i < 4; ++i) {
      if (!(used_write_mask & (1 << i))) {
        continue;
      }
      const SwizzleSource component = result.components[i];
      const u32 sources =
          component <= SwizzleSource::kW ? result_sources[static_cast<u32>(component)] : 0;
      if (result.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute) {
        // The register written is not known, so all may vary.
        for (u32(&register_components)[4] : registers) {
          register_components[i] |= sources | kFetchResultCoordinateSources;
        }
        continue;
      }
      u32& register_component = registers[result.storage_index][i];
      register_component = is_predicated ? register_component | sources : sources;
    }
  }
};

/**
 * Goes forward over an instruction from the values on entry that may reach the registers before
 * it, and gathers those reaching the coordinates if it is a 2D texture fetch.
 */
void GatherInstructionCoordinateSources(const u32* op_ptr, bool is_fetch,
                                        xenos::ShaderType shader_type,
                                        CoordinateSourceValues& values, u64& coordinate_sources) {
  static constexpr u32 kFetchResultSources[4] = {
      kFetchResultCoordinateSources, kFetchResultCoordinateSources, kFetchResultCoordinateSources,
      kFetchResultCoordinateSources};
  if (is_fetch) {
    const auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
    if (op.GetOpcode() == FetchOpcode::kVertexFetch) {
      ParsedVertexFetchInstruction instr;
      ParseVertexFetchInstruction(op.GetVertexFetch(), op.GetVertexFetch(), instr);
      values.SetResult(instr.result, kFetchResultSources, instr.is_predicated);
    } else {
      ParsedTextureFetchInstruction instr;
      ParseTextureFetchInstruction(op.GetTextureFetch(), instr);
      if (instr.opcode == FetchOpcode::kTextureFetch &&
          instr.dimension == xenos::FetchOpDimension::k2D) {
        coordinate_sources |= values.GetOperandComponent(instr.operands[0], 0) |
                              (u64{values.GetOperandComponent(instr.operands[0], 1)} << 32);
      }
      values.SetResult(instr.result, kFetchResultSources, instr.is_predicated);
    }
    return;
  }

  ParsedALUInstruction instr;
  ParseAluInstruction(*reinterpret_cast<const AluInstruction*>(op_ptr), shader_type, instr);

  u32 vector_sources[4] = {};
  const u32 vector_result_components = instr.vector_and_constant_result.GetUsedResultComponents();
  for (u32 i = 0; i < 4; ++i) {
    if (!(vector_result_components & (1 << i))) {
      continue;
    }
    for (u32 j = 0; j < instr.vector_operand_count; ++j) {
      const u32 operand_components =
          GetAluVectorOpNeededSourceComponents(instr.vector_opcode, j + 1, UINT32_C(1) << i);
      for (u32 k = 0; k < 4; ++k) {
        if (operand_components & (1 << k)) {
          vector_sources[i] |= values.GetOperandComponent(instr.vector_operands[j], k);
        }
      }
    }
  }

  u32 scalar_sources = 0;
  for (u32 i = 0; i < instr.scalar_operand_count; ++i) {
    const InstructionOperand& operand = instr.scalar_operands[i];
    for (u32 j = 0; j < operand.component_count; ++j) {
      scalar_sources |= values.GetOperandComponent(operand, j);
    }
  }
  switch (instr.scalar_opcode) {
    case AluScalarOpcode::kAddsPrev:
    case AluScalarOpcode::kMulsPrev:
    case AluScalarOpcode::kMulsPrev2:
    case AluScalarOpcode::kSubsPrev:
    case AluScalarOpcode::kRetainPrev:
      scalar_sources |= values.previous_scalar;
      break;
    default:
      break;
  }

  // Both operations read their operands before either writes its result.
  values.SetResult(instr.vector_and_constant_result, vector_sources, instr.is_predicated);
  const u32 scalar_result_sources[4] = {scalar_sources, scalar_sources, scalar_sources,
                                        scalar_sources};
  values.SetResult(instr.scalar_result, scalar_result_sources, instr.is_predicated);
  values.previous_scalar =
      instr.is_predicated ? values.previous_scalar | scalar_sources : scalar_sources;
}

}  // namespace

/**
 * Marks the vertex shader ALU results that may reach a rounding-sensitive use, and gathers the
 * pixel shader registers whose values on entry may, or may reach a vertex fetch address.
 */
void Shader::GatherAluRoundingSensitivity() {
  ControlFlowGraph graph;
  GatherControlFlowGraph(ucode_dwords_.data(), cf_pair_index_bound_, graph);
  std::vector<u8> alu_results(ucode_dwords_.size() / 3, 0);
  const RoundingSensitiveValues entry_values =
      GatherEntryRoundingSensitivity(ucode_dwords_.data(), GetType(), graph, false, alu_results);
  if (GetType() == xenos::ShaderType::kVertex) {
    alu_rounding_sensitive_results_ = std::move(alu_results);
  } else if (GetType() == xenos::ShaderType::kPixel) {
    std::memcpy(entry_rounding_sensitive_registers_, entry_values.registers,
                sizeof(entry_rounding_sensitive_registers_));
    const RoundingSensitiveValues entry_vertex_fetch_address_values =
        GatherEntryRoundingSensitivity(ucode_dwords_.data(), GetType(), graph, true, alu_results);
    std::memcpy(entry_vertex_fetch_address_registers_, entry_vertex_fetch_address_values.registers,
                sizeof(entry_vertex_fetch_address_registers_));
  }
}

/**
 * Gathers the values on entry that may reach the coordinates of each 2D texture fetch, by forward
 * data flow over the control flow graph.
 */
void Shader::GatherTextureFetchCoordinateSources() {
  ControlFlowGraph graph;
  GatherControlFlowGraph(ucode_dwords_.data(), cf_pair_index_bound_, graph);
  const u32 cf_index_count = static_cast<u32>(graph.execs.size());
  std::vector<std::vector<u32>> predecessors(cf_index_count);
  for (u32 cf_index = 0; cf_index < cf_index_count; ++cf_index) {
    for (u32 successor : graph.successors[cf_index]) {
      predecessors[successor].push_back(cf_index);
    }
  }

  CoordinateSourceValues values_on_entry;
  for (u32 i = 0; i < 16; ++i) {
    values_on_entry.registers[i][0] = UINT32_C(1) << i;
    values_on_entry.registers[i][1] = UINT32_C(1) << i;
    values_on_entry.registers[i][2] = UINT32_C(1) << (16 + i);
    values_on_entry.registers[i][3] = UINT32_C(1) << (16 + i);
  }

  std::vector<u64> coordinate_sources(ucode_dwords_.size() / 3, 0);
  std::vector<CoordinateSourceValues> values_after(cf_index_count);
  bool values_changed;
  do {
    values_changed = false;
    for (u32 cf_index = 0; cf_index < cf_index_count; ++cf_index) {
      CoordinateSourceValues values;
      if (!cf_index) {
        values = values_on_entry;
      }
      for (u32 predecessor : predecessors[cf_index]) {
        values.Merge(values_after[predecessor]);
      }
      if (graph.is_exec[cf_index]) {
        const ParsedExecInstruction& exec = graph.execs[cf_index];
        const CoordinateSourceValues values_if_skipped = values;
        for (u32 i = 0; i < exec.instruction_count; ++i) {
          const u32 address = exec.instruction_address + i;
          if (address >= coordinate_sources.size()) {
            continue;
          }
          GatherInstructionCoordinateSources(ucode_dwords_.data() + size_t{address} * 3,
                                             ((exec.sequence >> (i * 2)) & 0b01) != 0, GetType(),
                                             values, coordinate_sources[address]);
        }
        if (exec.type != ParsedExecInstruction::Type::kUnconditional) {
          values.Merge(values_if_skipped);
        }
      }
      if (!(values == values_after[cf_index])) {
        values_after[cf_index] = values;
        values_changed = true;
      }
    }
  } while (values_changed);

  texture_fetch_coordinate_sources_ = std::move(coordinate_sources);
}

/**
 * Gathers the instructions eA Y depends on, backward from the eA writes, when every instruction
 * outside loops runs once in the stored order: the control flow is only execs, allocs and loops
 * entered and left through their own start and end.
 */
void Shader::GatherMemExportAddressSteps() {
  memexport_address_steps_.clear();
  if (GetType() != xenos::ShaderType::kVertex || !memexport_em_written_) {
    return;
  }

  struct Instruction {
    bool is_alu = false;
    bool is_in_loop = false;
    /** The loop constant of aL, UINT32_MAX unless in exactly one loop that starts its own aL. */
    u32 loop_constant = UINT32_MAX;
    ParsedALUInstruction alu;
    InstructionResult fetch_result;
  };
  std::vector<Instruction> instructions;
  struct Loop {
    u32 start_index;
    u32 skip_address;
    u32 loop_constant;
    bool is_repeat;
  };
  std::vector<Loop> loops;
  const size_t instruction_bound = ucode_dwords_.size() / 3;
  VertexFetchInstruction previous_vfetch_full{};
  bool is_ended = false;
  for (u32 i = 0; i < cf_pair_index_bound_ * 2 && !is_ended; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_dwords_.data() + size_t{i >> 1} * 3, cf_ab);
    const ControlFlowInstruction& cf = cf_ab[i & 1];
    switch (cf.GetOpcode()) {
      case ControlFlowOpcode::kNop:
      case ControlFlowOpcode::kAlloc:
      case ControlFlowOpcode::kMarkVSFetchDone:
        continue;
      case ControlFlowOpcode::kExec:
      case ControlFlowOpcode::kExecEnd:
        break;
      case ControlFlowOpcode::kLoopStart:
        loops.push_back(
            {i, cf.loop_start.GetAddress(), cf.loop_start.GetLoopID(), cf.loop_start.IsRepeat()});
        continue;
      case ControlFlowOpcode::kLoopEnd:
        // Its own start and end, with the same loop constant.
        if (loops.empty() || cf.loop_end.GetAddress() != loops.back().start_index + 1 ||
            loops.back().skip_address != i + 1 ||
            cf.loop_end.GetLoopID() != loops.back().loop_constant) {
          return;
        }
        loops.pop_back();
        continue;
      default:
        return;
    }
    ParsedExecInstruction exec;
    ParseControlFlowExec(cf.exec, i, exec);
    is_ended = exec.is_end;
    if (size_t{exec.instruction_address} + exec.instruction_count > instruction_bound) {
      return;
    }
    u32 sequence = exec.sequence;
    for (u32 address = exec.instruction_address;
         address < exec.instruction_address + exec.instruction_count; ++address, sequence >>= 2) {
      const u32* op_ptr = ucode_dwords_.data() + size_t{address} * 3;
      Instruction& instruction = instructions.emplace_back();
      instruction.is_in_loop = !loops.empty();
      if (loops.size() == 1 && !loops.back().is_repeat) {
        instruction.loop_constant = loops.back().loop_constant;
      }
      if (sequence & 0b01) {
        const auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
        if (op.GetOpcode() == FetchOpcode::kVertexFetch) {
          ParsedVertexFetchInstruction fetch_instr;
          if (ParseVertexFetchInstruction(op.GetVertexFetch(), previous_vfetch_full, fetch_instr)) {
            previous_vfetch_full = op.GetVertexFetch();
          }
          instruction.fetch_result = fetch_instr.result;
        } else {
          ParsedTextureFetchInstruction fetch_instr;
          if (!ParseTextureFetchInstruction(op.GetTextureFetch(), fetch_instr)) {
            return;
          }
          instruction.fetch_result = fetch_instr.result;
        }
      } else {
        instruction.is_alu = true;
        ParseAluInstruction(*reinterpret_cast<const AluInstruction*>(op_ptr), GetType(),
                            instruction.alu);
      }
    }
  }
  if (!loops.empty()) {
    return;
  }

  // Backward from the eA writes, through the writers of what the gathered instructions read.
  constexpr u32 kEAComponents = 0b0010;
  std::vector<MemExportAddressStep> steps;
  u8 needed[xenos::kMaxShaderTempRegisters] = {};
  bool previous_scalar_needed = false;
  auto need_operand = [&needed](const InstructionOperand& operand, u32 component_index) {
    if (operand.storage_source != InstructionStorageSource::kRegister ||
        operand.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute) {
      return;
    }
    const SwizzleSource component = operand.GetComponent(component_index);
    if (component >= SwizzleSource::kX && component <= SwizzleSource::kW) {
      needed[operand.storage_index] |=
          1 << (std::to_underlying(component) - std::to_underlying(SwizzleSource::kX));
    }
  };
  auto is_written_register_absolute = [](const InstructionResult& result) {
    return result.storage_target != InstructionStorageTarget::kRegister ||
           !result.GetUsedWriteMask() ||
           result.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute;
  };
  // An aL relative write may reach any register, so the writers before it are still followed.
  auto add_relative_write = [&steps](const InstructionResult& result,
                                     const Instruction& instruction) {
    if (result.storage_addressing_mode != InstructionStorageAddressingMode::kLoopRelative ||
        instruction.loop_constant == UINT32_MAX) {
      return false;
    }
    MemExportAddressStep& step = steps.emplace_back();
    step.unknown_register = result.storage_index;
    step.unknown_components = result.GetUsedWriteMask();
    step.unknown_loop_constant = instruction.loop_constant;
    return true;
  };
  for (size_t i = instructions.size(); i-- > 0;) {
    const Instruction& instruction = instructions[i];
    if (!instruction.is_alu) {
      const InstructionResult& result = instruction.fetch_result;
      if (!is_written_register_absolute(result)) {
        if (!add_relative_write(result, instruction)) {
          return;
        }
        continue;
      }
      if (result.storage_target != InstructionStorageTarget::kRegister) {
        continue;
      }
      const u32 unknown_components = needed[result.storage_index] & result.GetUsedWriteMask();
      if (unknown_components) {
        needed[result.storage_index] &= ~unknown_components;
        MemExportAddressStep& step = steps.emplace_back();
        step.unknown_register = result.storage_index;
        step.unknown_components = unknown_components;
      }
      continue;
    }
    const ParsedALUInstruction& alu = instruction.alu;
    if (alu.IsNop()) {
      continue;
    }
    const InstructionResult& vector_result = alu.vector_and_constant_result;
    const InstructionResult& scalar_result = alu.scalar_result;
    const bool is_vector_relative = !is_written_register_absolute(vector_result);
    const bool is_scalar_relative = !is_written_register_absolute(scalar_result);
    if ((is_scalar_relative && !add_relative_write(scalar_result, instruction)) ||
        (is_vector_relative && !add_relative_write(vector_result, instruction))) {
      return;
    }
    u32 stream_constant = UINT32_MAX;
    u32 vector_needed = 0b0000;
    u32 scalar_needed = 0b0000;
    if (vector_result.storage_target == InstructionStorageTarget::kExportAddress) {
      if (!vector_result.GetUsedWriteMask() && !scalar_result.GetUsedWriteMask()) {
        continue;
      }
      stream_constant = alu.GetMemExportStreamConstant();
      if (stream_constant == UINT32_MAX || scalar_result.GetUsedWriteMask() ||
          (vector_result.GetUsedWriteMask() & kEAComponents) != kEAComponents) {
        return;
      }
      vector_needed = kEAComponents;
    } else {
      // The scalar result is stored after the vector one.
      if (!is_scalar_relative &&
          scalar_result.storage_target == InstructionStorageTarget::kRegister) {
        scalar_needed = needed[scalar_result.storage_index] & scalar_result.GetUsedWriteMask();
        needed[scalar_result.storage_index] &= ~scalar_needed;
      }
      if (!is_vector_relative &&
          vector_result.storage_target == InstructionStorageTarget::kRegister) {
        vector_needed = needed[vector_result.storage_index] & vector_result.GetUsedWriteMask();
        needed[vector_result.storage_index] &= ~vector_needed;
      }
    }
    const bool is_previous_scalar_written =
        alu.scalar_opcode != xenos::ucode::AluScalarOpcode::kRetainPrev;
    const bool is_scalar_needed =
        scalar_needed || (previous_scalar_needed && is_previous_scalar_written);
    if (!vector_needed && !is_scalar_needed) {
      continue;
    }
    // Runs once.
    if (alu.is_predicated || instruction.is_in_loop) {
      return;
    }
    for (u32 j = 0; j < 4; ++j) {
      if (!(vector_needed & (1 << j)) || vector_result.components[j] > SwizzleSource::kW) {
        continue;
      }
      for (u32 k = 0; k < alu.vector_operand_count; ++k) {
        need_operand(alu.vector_operands[k], j);
      }
    }
    if (is_scalar_needed) {
      if (is_previous_scalar_written) {
        previous_scalar_needed = false;
        for (u32 j = 0; j < alu.scalar_operand_count; ++j) {
          const InstructionOperand& operand = alu.scalar_operands[j];
          for (u32 k = 0; k < operand.component_count; ++k) {
            need_operand(operand, k);
          }
        }
      } else {
        previous_scalar_needed = true;
      }
    }
    MemExportAddressStep& step = steps.emplace_back();
    step.is_alu = true;
    step.alu = alu;
    step.alu_vector_components = vector_needed;
    step.alu_scalar = is_scalar_needed;
    step.stream_constant = stream_constant;
  }
  std::reverse(steps.begin(), steps.end());
  memexport_address_steps_ = std::move(steps);
}

void Shader::AnalyzeUcode(string::StringBuffer& ucode_disasm_buffer, const std::string& dump_path) {
  AnalyzeUcode(ucode_disasm_buffer, dump_path,
               !dump_path.empty() || log::gpu.IsEnabled(log::Level::kDev));
}

u32 Shader::GetInterpolatorInputMask(xenos::reg::SQ_PROGRAM_CNTL sq_program_cntl,
                                     xenos::reg::SQ_CONTEXT_MISC sq_context_misc,
                                     u32& param_gen_pos_out) const {
  REX_ASSERT(GetType() == xenos::ShaderType::kPixel);
  u32 interpolator_count =
      std::min(xenos::kMaxInterpolators,
               std::max(GetRegisterStaticAddressBound(),
                        GetDynamicAddressableRegisterCount(sq_program_cntl.ps_num_reg)));
  u32 interpolator_mask = (UINT32_C(1) << interpolator_count) - 1;
  if (sq_program_cntl.param_gen && sq_context_misc.param_gen_pos < interpolator_count) {
    interpolator_mask &= ~(UINT32_C(1) << sq_context_misc.param_gen_pos);
    param_gen_pos_out = sq_context_misc.param_gen_pos;
  } else {
    param_gen_pos_out = UINT32_MAX;
  }
  return interpolator_mask;
}

bool Shader::AreExecsInUcode() const {
  const u32 instruction_bound = static_cast<u32>(ucode_dwords_.size() / 3);
  for (u32 i = 0; i < cf_pair_index_bound_; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_dwords_.data() + size_t{i} * 3, cf_ab);
    for (const ControlFlowInstruction& cf : cf_ab) {
      // All execs have the address and the count in the same bits.
      if (IsControlFlowOpcodeExec(cf.GetOpcode()) &&
          cf.exec.GetAddress() + cf.exec.GetCount() > instruction_bound) {
        return false;
      }
    }
  }
  return true;
}

void Shader::GatherExecInformation(const ParsedExecInstruction& instr,
                                   xenos::ucode::VertexFetchInstruction& previous_vfetch_full,
                                   u32& unique_texture_bindings,
                                   string::StringBuffer* ucode_disasm) {
  if (ucode_disasm) {
    instr.Disassemble(ucode_disasm);
  }
  u32 sequence = instr.sequence;
  for (u32 instr_offset = instr.instruction_address;
       instr_offset < instr.instruction_address + instr.instruction_count;
       ++instr_offset, sequence >>= 2) {
    if (ucode_disasm) {
      ucode_disasm->AppendFormat("/* {:4d}   */ ", instr_offset);
      if (sequence & 0b10) {
        ucode_disasm->Append("         serialize\n             ");
      }
    }
    const u32* op_ptr = ucode_dwords_.data() + size_t{instr_offset} * 3;
    if (sequence & 0b01) {
      auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
      if (op.GetOpcode() == FetchOpcode::kVertexFetch) {
        GatherVertexFetchInformation(op.GetVertexFetch(), instr, previous_vfetch_full,
                                     ucode_disasm);
      } else {
        GatherTextureFetchInformation(op.GetTextureFetch(), unique_texture_bindings, ucode_disasm);
      }
    } else {
      auto& op = *reinterpret_cast<const AluInstruction*>(op_ptr);
      GatherALUInstructionInformation(op, instr.dword_index, ucode_disasm);
    }
  }
}

void Shader::GatherVertexFetchInformation(const VertexFetchInstruction& op,
                                          const ParsedExecInstruction& exec,
                                          VertexFetchInstruction& previous_vfetch_full,
                                          string::StringBuffer* ucode_disasm) {
  ParsedVertexFetchInstruction fetch_instr;
  if (ParseVertexFetchInstruction(op, previous_vfetch_full, fetch_instr)) {
    previous_vfetch_full = op;
  }
  if (ucode_disasm) {
    fetch_instr.Disassemble(ucode_disasm);
  }

  // Checked before this fetch's own result, which may be r0.x, is written.
  bool fetched_with_vertex_index = false;
  if (fetch_instr.is_mini_fetch) {
    // The address is from the last vfetch_full that ran: the one before this in the ucode if it
    // runs whenever this does, in the same exec or in an unconditional one with no label between.
    if (vfetch_full_fetched_with_vertex_index_) {
      if (exec.dword_index == vfetch_full_exec_cf_index_) {
        fetched_with_vertex_index = true;
      } else if (vfetch_full_exec_is_unconditional_) {
        auto label_after_full = label_addresses_.upper_bound(vfetch_full_exec_cf_index_);
        fetched_with_vertex_index =
            label_after_full == label_addresses_.end() || *label_after_full > exec.dword_index;
      }
    }
  } else {
    const InstructionOperand& index_operand = fetch_instr.operands[0];
    fetched_with_vertex_index =
        !r0_x_may_be_written_ &&
        index_operand.storage_source == InstructionStorageSource::kRegister &&
        index_operand.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute &&
        !index_operand.storage_index && index_operand.GetComponent(0) == SwizzleSource::kX &&
        !index_operand.is_negated && !index_operand.is_absolute_value;
    vfetch_full_fetched_with_vertex_index_ =
        fetched_with_vertex_index && !fetch_instr.is_predicated;
    vfetch_full_exec_cf_index_ = exec.dword_index;
    vfetch_full_exec_is_unconditional_ = exec.type == ParsedExecInstruction::Type::kUnconditional;
  }

  GatherFetchResultInformation(fetch_instr.result);

  // Mini fetches inherit the operands from full fetches.
  if (!fetch_instr.is_mini_fetch) {
    for (size_t i = 0; i < fetch_instr.operand_count; ++i) {
      GatherOperandInformation(fetch_instr.operands[i]);
    }
  }

  // A vfetch_full with no used results sets addressing for the next vfetch_mini, so gather first.
  if (!fetch_instr.result.GetUsedResultComponents()) {
    return;
  }

  // A vfetch_mini reads the buffer of the vfetch_full it takes the address from, not its own bits.
  const u32 fetch_constant_index = fetch_instr.operands[1].storage_index;
  using VertexBinding = Shader::VertexBinding;
  VertexBinding::Attribute* attrib = nullptr;
  for (auto& vertex_binding : vertex_bindings_) {
    if (vertex_binding.fetch_constant == fetch_constant_index) {
      REX_ASSERT(!fetch_instr.attributes.stride ||
                 vertex_binding.stride_words == fetch_instr.attributes.stride);
      vertex_binding.attributes.push_back({});
      attrib = &vertex_binding.attributes.back();
      break;
    }
  }
  if (!attrib) {
    REX_ASSERT(fetch_instr.attributes.stride != 0);
    VertexBinding vertex_binding;
    vertex_binding.binding_index = static_cast<int>(vertex_bindings_.size());
    vertex_binding.fetch_constant = fetch_constant_index;
    vertex_binding.stride_words = fetch_instr.attributes.stride;
    vertex_binding.attributes.push_back({});
    vertex_bindings_.emplace_back(std::move(vertex_binding));
    attrib = &vertex_bindings_.back().attributes.back();
  }

  attrib->fetch_instr = fetch_instr;
  attrib->fetched_with_vertex_index = fetched_with_vertex_index;
}

void Shader::GatherTextureFetchInformation(const TextureFetchInstruction& op,
                                           u32& unique_texture_bindings,
                                           string::StringBuffer* ucode_disasm) {
  TextureBinding binding;
  if (!ParseTextureFetchInstruction(op, binding.fetch_instr)) {
    if (ucode_disasm) {
      ucode_disasm->AppendFormat("         invalid fetch opcode {}\n",
                                 std::to_underlying(op.GetOpcode()));
    }
    return;
  }
  if (ucode_disasm) {
    binding.fetch_instr.Disassemble(ucode_disasm);
  }

  GatherFetchResultInformation(binding.fetch_instr.result);
  for (size_t i = 0; i < binding.fetch_instr.operand_count; ++i) {
    GatherOperandInformation(binding.fetch_instr.operands[i]);
  }

  if (binding.fetch_instr.result.GetUsedResultComponents()) {
    uses_texture_fetch_instruction_results_ = true;
  }

  switch (op.GetOpcode()) {
    case FetchOpcode::kSetTextureLOD:
    case FetchOpcode::kSetTextureGradientsHorz:
    case FetchOpcode::kSetTextureGradientsVert:
      return;
    default:
      break;
  }
  binding.binding_index = SIZE_MAX;
  binding.fetch_constant = binding.fetch_instr.operands[1].storage_index;

  for (auto& tex_binding : texture_bindings_) {
    if (tex_binding.fetch_constant == binding.fetch_constant) {
      binding.binding_index = tex_binding.binding_index;
      break;
    }
  }

  if (binding.binding_index == SIZE_MAX) {
    binding.binding_index = unique_texture_bindings++;
  }

  texture_bindings_.emplace_back(binding);
}

/**
 * The console writes all components of a memory export element. Those that neither operation has in
 * its write mask are of the vector result, unless an earlier instruction may have written them.
 */
static void CompleteMemExportDataResult(u32 em_potentially_written_before,
                                        ParsedALUInstruction& instr) {
  InstructionResult& result = instr.vector_and_constant_result;
  if (result.storage_target == InstructionStorageTarget::kExportData &&
      !((em_potentially_written_before >> result.storage_index) & 1)) {
    result.original_write_mask = 0b1111 & ~instr.scalar_result.original_write_mask;
  }
}

/**
 * Gathers the disassembly, operands, results and kill state of an ALU instruction.
 *
 * Used memexport stream constants are stored because the CPU code needs addresses and sizes. eA is
 * expected to be written by `mad eA, r#, const0100, c#`, and export goes to vector_dest for both
 * vector and scalar operations so there is one check.
 *
 * @param exec_cf_index Control flow index of the containing exec.
 * @param ucode_disasm Buffer receiving the disassembly, or null to skip the disassembly.
 */
void Shader::GatherALUInstructionInformation(const AluInstruction& op, u32 exec_cf_index,
                                             string::StringBuffer* ucode_disasm) {
  ParsedALUInstruction instr;
  ParseAluInstruction(op, GetType(), instr);
  CompleteMemExportDataResult(0, instr);
  if (ucode_disasm) {
    instr.Disassemble(ucode_disasm);
  }

  kills_pixels_ = kills_pixels_ ||
                  (xenos::ucode::GetAluVectorOpcodeTraits(op.GetVectorOpcode()).changed_state &
                   xenos::ucode::kAluOpChangedStatePixelKill) ||
                  (xenos::ucode::GetAluScalarOpcodeTraits(op.GetScalarOpcode()).changed_state &
                   xenos::ucode::kAluOpChangedStatePixelKill);

  GatherAluResultInformation(instr.vector_and_constant_result, exec_cf_index);
  GatherAluResultInformation(instr.scalar_result, exec_cf_index);
  for (size_t i = 0; i < instr.vector_operand_count; ++i) {
    GatherOperandInformation(instr.vector_operands[i]);
  }
  for (size_t i = 0; i < instr.scalar_operand_count; ++i) {
    GatherOperandInformation(instr.scalar_operands[i]);
  }

  if (instr.vector_and_constant_result.storage_target == InstructionStorageTarget::kExportAddress) {
    u32 memexport_stream_constant = instr.GetMemExportStreamConstant();
    if (memexport_stream_constant != UINT32_MAX) {
      memexport_stream_constants_.insert(memexport_stream_constant);
      // The multiplier is expected to be const0100; record which constant components reach the
      // eA markers so the CPU can check them.
      const InstructionOperand* multiplier = nullptr;
      for (u32 i : {1u, 0u}) {
        const InstructionOperand& operand = instr.vector_operands[i];
        if (operand.storage_source == InstructionStorageSource::kConstantFloat &&
            operand.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute) {
          multiplier = &operand;
          break;
        }
      }
      if (multiplier) {
        u32 marker_components = 0;
        for (u32 i : {0u, 2u, 3u}) {
          const SwizzleSource component = multiplier->GetComponent(i);
          if (component >= SwizzleSource::kX && component <= SwizzleSource::kW) {
            marker_components |=
                u32{1} << (std::to_underlying(component) - std::to_underlying(SwizzleSource::kX));
          } else {
            memexport_multiplier_unknown_ = true;
          }
        }
        memexport_multiplier_constants_[multiplier->storage_index] |= marker_components;
      } else {
        memexport_multiplier_unknown_ = true;
      }
    } else {
      memexport_stream_unknown_ = true;
      REXGPU_ERROR(
          "ShaderTranslator::GatherALUInstructionInformation: Couldn't extract "
          "memexport stream constant index");
    }
  }
}

void Shader::GatherOperandInformation(const InstructionOperand& operand) {
  switch (operand.storage_source) {
    case InstructionStorageSource::kRegister:
      if (operand.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute) {
        register_static_address_bound_ =
            std::max(register_static_address_bound_, operand.storage_index + static_cast<u32>(1));
      } else {
        uses_register_dynamic_addressing_ = true;
      }
      break;
    case InstructionStorageSource::kConstantFloat:
      if (operand.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute) {
        // Gathered before translation so it can pack indices unless dynamically indexed.
        constant_register_map_.float_bitmap[operand.storage_index >> 6] |=
            static_cast<u64>(1) << (operand.storage_index & 63);
      } else {
        constant_register_map_.float_dynamic_addressing = true;
      }
      break;
    case InstructionStorageSource::kVertexFetchConstant:
      constant_register_map_.vertex_fetch_bitmap[operand.storage_index >> 5] |=
          static_cast<u32>(1) << (operand.storage_index & 31);
      break;
    default:
      break;
  }
}

void Shader::GatherFetchResultInformation(const InstructionResult& result) {
  if (!result.GetUsedWriteMask()) {
    return;
  }
  REX_ASSERT(result.storage_target == InstructionStorageTarget::kRegister);
  GatherRegisterWriteInformation(result);
  if (result.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute) {
    register_static_address_bound_ =
        std::max(register_static_address_bound_, result.storage_index + static_cast<u32>(1));
  } else {
    uses_register_dynamic_addressing_ = true;
  }
}

void Shader::GatherRegisterWriteInformation(const InstructionResult& result) {
  if (result.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
      (!result.storage_index && (result.GetUsedWriteMask() & 0b0001))) {
    r0_x_may_be_written_ = true;
  }
}

void Shader::GatherAluResultInformation(const InstructionResult& result, u32 exec_cf_index) {
  u32 used_write_mask = result.GetUsedWriteMask();
  if (!used_write_mask) {
    return;
  }
  switch (result.storage_target) {
    case InstructionStorageTarget::kRegister:
      GatherRegisterWriteInformation(result);
      if (result.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute) {
        register_static_address_bound_ =
            std::max(register_static_address_bound_, result.storage_index + static_cast<u32>(1));
      } else {
        uses_register_dynamic_addressing_ = true;
      }
      break;
    case InstructionStorageTarget::kInterpolator:
      writes_interpolators_ |= static_cast<u32>(1) << result.storage_index;
      break;
    case InstructionStorageTarget::kPointSizeEdgeFlagKillVertex:
      writes_point_size_edge_flag_kill_vertex_ |= used_write_mask;
      break;
    case InstructionStorageTarget::kExportData:
      memexport_em_written_ |= static_cast<u8>(1) << result.storage_index;
      if (cf_memexport_info_.empty()) {
        cf_memexport_info_.resize(size_t{2} * cf_pair_index_bound_);
      }
      cf_memexport_info_[exec_cf_index].em_potentially_written_by_exec |= static_cast<u32>(1)
                                                                          << result.storage_index;
      break;
    case InstructionStorageTarget::kColor:
      writes_color_targets_ |= static_cast<u32>(1) << result.storage_index;
      break;
    case InstructionStorageTarget::kDepth:
      writes_depth_ = true;
      break;
    default:
      break;
  }
}

ShaderTranslator::ShaderTranslator() = default;

ShaderTranslator::~ShaderTranslator() = default;

void ShaderTranslator::Reset() {
  errors_.clear();
  instruction_address_ = 0;
  previous_vfetch_full_ = {};
}

bool ShaderTranslator::TranslateAnalyzedShader(Shader::Translation& translation) {
  const Shader& shader = translation.GetShader();
  REX_ASSERT(shader.IsUcodeAnalyzed());
  if (!shader.IsUcodeAnalyzed()) {
    REXGPU_FAIL(false, "AnalyzeUcode must be done on the shader before translation");
  }
  translation_ = &translation;

  Reset();

  if (!shader.IsUcodeValid()) {
    EmitTranslationError("The ucode has execs past its end");
    translation.errors_ = std::move(errors_);
    translation.translated_binary_.clear();
    translation.is_valid_ = false;
    return false;
  }

  register_count_ = shader.GetRegisterStaticAddressBound();
  if (shader.HasRegisterDynamicAddressing()) {
    // Registers at the end of r# space may be dynamic, so use the SQ_PROGRAM_CNTL count.
    register_count_ = std::max(register_count_, GetModificationRegisterCount());
  }

  StartTranslation();

  const u32* ucode_dwords = shader.GetUcodeData().data();

  u32 cf_pair_index_bound = shader.GetCFPairIndexBound();
  const std::set<u32>& label_addresses = shader.GetLabelAddresses();
  for (u32 i = 0; i < cf_pair_index_bound; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_dwords + size_t{i} * 3, cf_ab);
    for (u32 j = 0; j < 2; ++j) {
      u32 cf_index = i * 2 + j;
      cf_index_ = cf_index;
      if (label_addresses.find(cf_index) != label_addresses.end()) {
        ProcessLabel(cf_index);
      }
      ProcessControlFlowInstructionBegin(cf_index);
      TranslateControlFlowInstruction(cf_ab[j]);
      ProcessControlFlowInstructionEnd(cf_index);
    }
  }

  translation.errors_ = std::move(errors_);
  translation.translated_binary_ = CompleteTranslation();

  bool is_valid = true;
  for (const auto& error : translation.errors_) {
    if (error.is_fatal) {
      is_valid = false;
      break;
    }
  }
  translation.is_valid_ = is_valid;

  PostTranslation();

  // PostTranslation may change is_valid_, so reload it.
  return translation.is_valid_;
}

void ShaderTranslator::EmitTranslationError(const char* message, bool is_fatal) {
  Shader::Error error;
  error.is_fatal = is_fatal;
  error.message = message;
  errors_.push_back(std::move(error));
  REXGPU_ERROR("Shader translation {}error: {}", is_fatal ? "fatal " : "", message);
}

void ShaderTranslator::TranslateControlFlowInstruction(const ControlFlowInstruction& cf) {
  switch (cf.GetOpcode()) {
    case ControlFlowOpcode::kNop:
      ProcessControlFlowNopInstruction(cf_index_);
      break;
    case ControlFlowOpcode::kExec:
    case ControlFlowOpcode::kExecEnd: {
      ParsedExecInstruction instr;
      ParseControlFlowExec(cf.exec, cf_index_, instr);
      TranslateExecInstructions(instr);
    } break;
    case ControlFlowOpcode::kCondExec:
    case ControlFlowOpcode::kCondExecEnd:
    case ControlFlowOpcode::kCondExecPredClean:
    case ControlFlowOpcode::kCondExecPredCleanEnd: {
      ParsedExecInstruction instr;
      ParseControlFlowCondExec(cf.cond_exec, cf_index_, instr);
      TranslateExecInstructions(instr);
    } break;
    case ControlFlowOpcode::kCondExecPred:
    case ControlFlowOpcode::kCondExecPredEnd: {
      ParsedExecInstruction instr;
      ParseControlFlowCondExecPred(cf.cond_exec_pred, cf_index_, instr);
      TranslateExecInstructions(instr);
    } break;
    case ControlFlowOpcode::kLoopStart: {
      ParsedLoopStartInstruction instr;
      ParseControlFlowLoopStart(cf.loop_start, cf_index_, instr);
      ProcessLoopStartInstruction(instr);
    } break;
    case ControlFlowOpcode::kLoopEnd: {
      ParsedLoopEndInstruction instr;
      ParseControlFlowLoopEnd(cf.loop_end, cf_index_, instr);
      ProcessLoopEndInstruction(instr);
    } break;
    case ControlFlowOpcode::kCondCall: {
      ParsedCallInstruction instr;
      ParseControlFlowCondCall(cf.cond_call, cf_index_, instr);
      ProcessCallInstruction(instr);
    } break;
    case ControlFlowOpcode::kReturn: {
      ParsedReturnInstruction instr;
      ParseControlFlowReturn(cf.ret, cf_index_, instr);
      ProcessReturnInstruction(instr);
    } break;
    case ControlFlowOpcode::kCondJmp: {
      ParsedJumpInstruction instr;
      ParseControlFlowCondJmp(cf.cond_jmp, cf_index_, instr);
      ProcessJumpInstruction(instr);
    } break;
    case ControlFlowOpcode::kAlloc: {
      ParsedAllocInstruction instr;
      ParseControlFlowAlloc(cf.alloc, cf_index_, IsVertexShader(), instr);
      const std::vector<Shader::ControlFlowMemExportState>& cf_memexport_info =
          GetCurrentShader().GetControlFlowMemExportState();
      ProcessAllocInstruction(
          instr, instr.dword_index < cf_memexport_info.size()
                     ? cf_memexport_info[instr.dword_index].em_potentially_written_before
                     : 0);
    } break;
    case ControlFlowOpcode::kMarkVSFetchDone:
      break;
    default:
      REX_UNHANDLED_CASE(cf.opcode);
      break;
  }
}

void ParseControlFlowExec(const ControlFlowExecInstruction& cf, u32 cf_index,
                          ParsedExecInstruction& instr) {
  instr.dword_index = cf_index;
  instr.opcode = cf.GetOpcode();
  instr.opcode_name = cf.GetOpcode() == ControlFlowOpcode::kExecEnd ? "exece" : "exec";
  instr.instruction_address = cf.GetAddress();
  instr.instruction_count = cf.GetCount();
  instr.type = ParsedExecInstruction::Type::kUnconditional;
  instr.is_end = cf.GetOpcode() == ControlFlowOpcode::kExecEnd;
  instr.is_predicate_clean = cf.IsPredicateClean();
  instr.is_yield = cf.IsYield();
  instr.sequence = cf.GetSequence();
}

void ParseControlFlowCondExec(const ControlFlowCondExecInstruction& cf, u32 cf_index,
                              ParsedExecInstruction& instr) {
  instr.dword_index = cf_index;
  instr.opcode = cf.GetOpcode();
  instr.opcode_name = "cexec";
  switch (cf.GetOpcode()) {
    case ControlFlowOpcode::kCondExecEnd:
    case ControlFlowOpcode::kCondExecPredCleanEnd:
      instr.opcode_name = "cexece";
      instr.is_end = true;
      break;
    default:
      break;
  }
  instr.instruction_address = cf.GetAddress();
  instr.instruction_count = cf.GetCount();
  instr.type = ParsedExecInstruction::Type::kConditional;
  instr.bool_constant_index = cf.GetBoolAddress();
  instr.condition = cf.GetCondition();
  switch (cf.GetOpcode()) {
    case ControlFlowOpcode::kCondExec:
    case ControlFlowOpcode::kCondExecEnd:
      instr.is_predicate_clean = false;
      break;
    default:
      break;
  }
  instr.is_yield = cf.IsYield();
  instr.sequence = cf.GetSequence();
}

void ParseControlFlowCondExecPred(const ControlFlowCondExecPredInstruction& cf, u32 cf_index,
                                  ParsedExecInstruction& instr) {
  instr.dword_index = cf_index;
  instr.opcode = cf.GetOpcode();
  instr.opcode_name = cf.GetOpcode() == ControlFlowOpcode::kCondExecPredEnd ? "exece" : "exec";
  instr.instruction_address = cf.GetAddress();
  instr.instruction_count = cf.GetCount();
  instr.type = ParsedExecInstruction::Type::kPredicated;
  instr.condition = cf.GetCondition();
  instr.is_end = cf.GetOpcode() == ControlFlowOpcode::kCondExecPredEnd;
  instr.is_predicate_clean = cf.IsPredicateClean();
  instr.is_yield = cf.IsYield();
  instr.sequence = cf.GetSequence();
}

void ParseControlFlowLoopStart(const ControlFlowLoopStartInstruction& cf, u32 cf_index,
                               ParsedLoopStartInstruction& instr) {
  instr.dword_index = cf_index;
  instr.loop_constant_index = cf.GetLoopID();
  instr.is_repeat = cf.IsRepeat();
  instr.loop_skip_address = cf.GetAddress();
}

void ParseControlFlowLoopEnd(const ControlFlowLoopEndInstruction& cf, u32 cf_index,
                             ParsedLoopEndInstruction& instr) {
  instr.dword_index = cf_index;
  instr.is_predicated_break = cf.IsPredicatedBreak();
  instr.predicate_condition = cf.GetCondition();
  instr.loop_constant_index = cf.GetLoopID();
  instr.loop_body_address = cf.GetAddress();
}

void ParseControlFlowCondCall(const ControlFlowCondCallInstruction& cf, u32 cf_index,
                              ParsedCallInstruction& instr) {
  instr.dword_index = cf_index;
  instr.target_address = cf.GetAddress();
  if (cf.IsUnconditional()) {
    instr.type = ParsedCallInstruction::Type::kUnconditional;
  } else if (cf.IsPredicated()) {
    instr.type = ParsedCallInstruction::Type::kPredicated;
    instr.condition = cf.GetCondition();
  } else {
    instr.type = ParsedCallInstruction::Type::kConditional;
    instr.bool_constant_index = cf.GetBoolAddress();
    instr.condition = cf.GetCondition();
  }
}

void ParseControlFlowReturn([[maybe_unused]] const ControlFlowReturnInstruction& cf, u32 cf_index,
                            ParsedReturnInstruction& instr) {
  instr.dword_index = cf_index;
}

void ParseControlFlowCondJmp(const ControlFlowCondJmpInstruction& cf, u32 cf_index,
                             ParsedJumpInstruction& instr) {
  instr.dword_index = cf_index;
  instr.target_address = cf.GetAddress();
  if (cf.IsUnconditional()) {
    instr.type = ParsedJumpInstruction::Type::kUnconditional;
  } else if (cf.IsPredicated()) {
    instr.type = ParsedJumpInstruction::Type::kPredicated;
    instr.condition = cf.GetCondition();
  } else {
    instr.type = ParsedJumpInstruction::Type::kConditional;
    instr.bool_constant_index = cf.GetBoolAddress();
    instr.condition = cf.GetCondition();
  }
}

void ParseControlFlowAlloc(const ControlFlowAllocInstruction& cf, u32 cf_index,
                           bool is_vertex_shader, ParsedAllocInstruction& instr) {
  instr.dword_index = cf_index;
  instr.type = cf.GetAllocType();
  instr.count = static_cast<int>(cf.GetSize());
  instr.is_vertex_shader = is_vertex_shader;
}

void ShaderTranslator::TranslateExecInstructions(const ParsedExecInstruction& instr) {
  ProcessExecInstructionBegin(instr);

  const std::vector<Shader::ControlFlowMemExportState>& cf_memexport_info =
      GetCurrentShader().GetControlFlowMemExportState();
  u8 em_potentially_written_before =
      instr.dword_index < cf_memexport_info.size()
          ? cf_memexport_info[instr.dword_index].em_potentially_written_before
          : 0;

  const u32* ucode_dwords = GetCurrentShader().GetUcodeData().data();
  u32 sequence = instr.sequence;
  for (u32 instr_offset = instr.instruction_address;
       instr_offset < instr.instruction_address + instr.instruction_count;
       ++instr_offset, sequence >>= 2) {
    instruction_address_ = instr_offset;
    const u32* op_ptr = ucode_dwords + size_t{instr_offset} * 3;
    if (sequence & 0b01) {
      auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
      if (op.GetOpcode() == FetchOpcode::kVertexFetch) {
        const VertexFetchInstruction& vfetch_op = op.GetVertexFetch();
        ParsedVertexFetchInstruction vfetch_instr;
        if (ParseVertexFetchInstruction(vfetch_op, previous_vfetch_full_, vfetch_instr)) {
          previous_vfetch_full_ = vfetch_op;
        }
        ProcessVertexFetchInstruction(vfetch_instr);
      } else {
        ParsedTextureFetchInstruction tfetch_instr;
        if (ParseTextureFetchInstruction(op.GetTextureFetch(), tfetch_instr)) {
          ProcessTextureFetchInstruction(tfetch_instr);
        } else {
          EmitTranslationError("Undefined fetch opcode");
        }
      }
    } else {
      auto& op = *reinterpret_cast<const AluInstruction*>(op_ptr);
      ParsedALUInstruction alu_instr;
      ParseAluInstruction(op, GetCurrentShader().GetType(), alu_instr);
      CompleteMemExportDataResult(em_potentially_written_before, alu_instr);
      ProcessALUInstruction(alu_instr, em_potentially_written_before);
      if (alu_instr.vector_and_constant_result.storage_target ==
              InstructionStorageTarget::kExportData &&
          alu_instr.vector_and_constant_result.GetUsedWriteMask()) {
        em_potentially_written_before |= static_cast<u8>(1)
                                         << alu_instr.vector_and_constant_result.storage_index;
      }
      if (alu_instr.scalar_result.storage_target == InstructionStorageTarget::kExportData &&
          alu_instr.scalar_result.GetUsedWriteMask()) {
        em_potentially_written_before |= static_cast<u8>(1)
                                         << alu_instr.scalar_result.storage_index;
      }
    }
  }

  ProcessExecInstructionEnd(instr);
}

static void ParseFetchInstructionResult(u32 dest, u32 swizzle, bool is_relative,
                                        InstructionResult& result) {
  result.storage_target = InstructionStorageTarget::kRegister;
  result.storage_index = dest;
  result.is_clamped = false;
  result.storage_addressing_mode = is_relative ? InstructionStorageAddressingMode::kLoopRelative
                                               : InstructionStorageAddressingMode::kAbsolute;
  result.original_write_mask = 0b1111;
  for (int i = 0; i < 4; ++i) {
    SwizzleSource component_source = SwizzleSource::k0;
    xenos::ucode::FetchDestinationSwizzle component_swizzle =
        xenos::ucode::GetFetchDestinationComponentSwizzle(swizzle, i);
    switch (component_swizzle) {
      case xenos::ucode::FetchDestinationSwizzle::kX:
        component_source = SwizzleSource::kX;
        break;
      case xenos::ucode::FetchDestinationSwizzle::kY:
        component_source = SwizzleSource::kY;
        break;
      case xenos::ucode::FetchDestinationSwizzle::kZ:
        component_source = SwizzleSource::kZ;
        break;
      case xenos::ucode::FetchDestinationSwizzle::kW:
        component_source = SwizzleSource::kW;
        break;
      case xenos::ucode::FetchDestinationSwizzle::k1:
        component_source = SwizzleSource::k1;
        break;
      case xenos::ucode::FetchDestinationSwizzle::kKeep:
        result.original_write_mask &= ~(UINT32_C(1) << i);
        break;
      default:
        // k0 or the invalid swizzle 6.
        REX_ASSERT(component_swizzle == xenos::ucode::FetchDestinationSwizzle::k0);
        component_source = SwizzleSource::k0;
        break;
    }
    result.components[i] = component_source;
  }
}

bool ParseVertexFetchInstruction(const VertexFetchInstruction& op,
                                 const VertexFetchInstruction& previous_full_op,
                                 ParsedVertexFetchInstruction& instr) {
  instr.opcode = FetchOpcode::kVertexFetch;
  instr.opcode_name = op.IsMiniFetch() ? "vfetch_mini" : "vfetch_full";
  instr.is_mini_fetch = op.IsMiniFetch();
  instr.is_predicated = op.IsPredicated();
  instr.predicate_condition = op.GetPredicateCondition();

  ParseFetchInstructionResult(op.GetDest(), op.GetDestSwizzle(), op.IsDestRelative(), instr.result);

  instr.attributes.data_format = xenos::GetVertexFormatReadAs(op.GetDataFormat());
  // The packed formats with 3 components repeat X in W. Other components that a format lacks are
  // not written.
  if (instr.attributes.data_format == xenos::VertexFormat::k_10_11_11 ||
      instr.attributes.data_format == xenos::VertexFormat::k_11_11_10) {
    std::ranges::replace(instr.result.components, SwizzleSource::kW, SwizzleSource::kX);
  }
  const i32 format_component_count =
      xenos::GetVertexFormatComponentCount(instr.attributes.data_format);
  for (u32 i = 0; i < 4; ++i) {
    const SwizzleSource component = instr.result.components[i];
    if (component >= SwizzleSource::kX && component <= SwizzleSource::kW &&
        std::to_underlying(component) - std::to_underlying(SwizzleSource::kX) >=
            format_component_count) {
      instr.result.original_write_mask &= ~(UINT32_C(1) << i);
    }
  }

  const auto& full_op = op.IsMiniFetch() ? previous_full_op : op;
  auto& src_op = instr.operands[instr.operand_count++];
  src_op.storage_source = InstructionStorageSource::kRegister;
  src_op.storage_index = full_op.GetSrcReg();
  src_op.storage_addressing_mode = full_op.IsSrcRelative()
                                       ? InstructionStorageAddressingMode::kLoopRelative
                                       : InstructionStorageAddressingMode::kAbsolute;
  src_op.is_negated = false;
  src_op.is_absolute_value = false;
  src_op.component_count = 1;
  u32 swizzle = full_op.GetSrcSwizzle();
  for (u32 j = 0; j < src_op.component_count; ++j, swizzle >>= 2) {
    src_op.components[j] = GetSwizzleFromComponentIndex(swizzle & 0x3);
  }

  auto& const_op = instr.operands[instr.operand_count++];
  const_op.storage_source = InstructionStorageSource::kVertexFetchConstant;
  const_op.storage_index = full_op.GetFetchConstantIndex();

  instr.attributes.offset = op.GetOffset();
  instr.attributes.stride = full_op.GetStride();
  instr.attributes.exp_adjust = op.GetExpAdjust();
  instr.attributes.prefetch_count = op.GetPrefetchCount();
  instr.attributes.is_index_rounded = full_op.IsIndexRounded();
  instr.attributes.is_signed = op.IsSigned();
  instr.attributes.is_integer = !op.IsNormalized();
  instr.attributes.signed_rf_mode = op.GetSignedRFMode();

  return !op.IsMiniFetch();
}

bool ParseTextureFetchInstruction(const TextureFetchInstruction& op,
                                  ParsedTextureFetchInstruction& instr) {
  struct TextureFetchOpcodeInfo {
    const char* name;
    bool has_dest;
    bool has_const;
    bool has_attributes;
    u32 override_component_count;
  } opcode_info;
  switch (op.GetOpcode()) {
    case FetchOpcode::kTextureFetch: {
      static constexpr const char* kNames[] = {"tfetch1D", "tfetch2D", "tfetch3D", "tfetchCube"};
      opcode_info = {kNames[static_cast<int>(op.GetDimension())], true, true, true, 0};
    } break;
    case FetchOpcode::kGetTextureBorderColorFrac: {
      static constexpr const char* kNames[] = {"getBCF1D", "getBCF2D", "getBCF3D", "getBCFCube"};
      opcode_info = {kNames[static_cast<int>(op.GetDimension())], true, true, true, 0};
    } break;
    case FetchOpcode::kGetTextureComputedLOD: {
      static constexpr const char* kNames[] = {"getCompTexLOD1D", "getCompTexLOD2D",
                                               "getCompTexLOD3D", "getCompTexLODCube"};
      opcode_info = {kNames[static_cast<int>(op.GetDimension())], true, true, true, 0};
    } break;
    case FetchOpcode::kGetTextureGradients:
      opcode_info = {"getGradients", true, true, true, 2};
      break;
    case FetchOpcode::kGetTextureWeights: {
      static constexpr const char* kNames[] = {"getWeights1D", "getWeights2D", "getWeights3D",
                                               "getWeightsCube"};
      opcode_info = {kNames[static_cast<int>(op.GetDimension())], true, true, true, 0};
    } break;
    case FetchOpcode::kSetTextureLOD:
      opcode_info = {"setTexLOD", false, false, false, 1};
      break;
    case FetchOpcode::kSetTextureGradientsHorz:
      opcode_info = {"setGradientH", false, false, false, 3};
      break;
    case FetchOpcode::kSetTextureGradientsVert:
      opcode_info = {"setGradientV", false, false, false, 3};
      break;
    default:
      return false;
  }

  instr.opcode = op.GetOpcode();
  instr.opcode_name = opcode_info.name;
  instr.dimension = op.GetDimension();
  instr.is_predicated = op.IsPredicated();
  instr.predicate_condition = op.GetPredicateCondition();

  if (opcode_info.has_dest) {
    ParseFetchInstructionResult(op.GetDest(), op.GetDestSwizzle(), op.IsDestRelative(),
                                instr.result);
  } else {
    instr.result.storage_target = InstructionStorageTarget::kNone;
  }

  auto& src_op = instr.operands[instr.operand_count++];
  src_op.storage_source = InstructionStorageSource::kRegister;
  src_op.storage_index = op.GetSrcReg();
  src_op.storage_addressing_mode = op.IsSrcRelative()
                                       ? InstructionStorageAddressingMode::kLoopRelative
                                       : InstructionStorageAddressingMode::kAbsolute;
  src_op.is_negated = false;
  src_op.is_absolute_value = false;
  src_op.component_count = opcode_info.override_component_count
                               ? opcode_info.override_component_count
                               : xenos::GetFetchOpDimensionComponentCount(op.GetDimension());
  // All three, also past the dimension's, which a 2D fetch of a 3D texture may take as Z.
  u32 swizzle = op.GetSrcSwizzle();
  for (u32 j = 0; j < 3; ++j, swizzle >>= 2) {
    src_op.components[j] = GetSwizzleFromComponentIndex(swizzle & 0x3);
  }

  if (opcode_info.has_const) {
    auto& const_op = instr.operands[instr.operand_count++];
    const_op.storage_source = InstructionStorageSource::kTextureFetchConstant;
    const_op.storage_index = op.GetFetchConstantIndex();
  }

  if (opcode_info.has_attributes) {
    instr.attributes.fetch_valid_only = op.IsFetchValidOnly();
    instr.attributes.unnormalized_coordinates = op.HasUnnormalizedCoordinates();
    instr.attributes.mag_filter = op.GetMagFilter();
    instr.attributes.min_filter = op.GetMinFilter();
    instr.attributes.mip_filter = op.GetMipFilter();
    instr.attributes.aniso_filter = op.GetAnisoFilter();
    instr.attributes.vol_mag_filter = op.GetVolMagFilter();
    instr.attributes.vol_min_filter = op.GetVolMinFilter();
    instr.attributes.use_computed_lod = op.IsComputedLODUsed();
    instr.attributes.use_register_lod = op.IsRegisterLODUsed();
    instr.attributes.use_register_gradients = op.HasRegisterGradients();
    instr.attributes.lod_bias = op.GetLODBias();
    instr.attributes.offset_x = op.GetOffsetX();
    instr.attributes.offset_y = op.GetOffsetY();
    instr.attributes.offset_z = op.GetOffsetZ();
  }
  return true;
}

u32 ParsedTextureFetchInstruction::GetNonZeroResultComponents() const {
  u32 components = 0b0000;
  switch (opcode) {
    case FetchOpcode::kTextureFetch:
    case FetchOpcode::kGetTextureGradients:
    case FetchOpcode::kGetTextureBorderColorFrac:
      components = 0b1111;
      break;
    case FetchOpcode::kGetTextureComputedLOD:
      // XNA does not accept MipFilter for getCompTexLOD, so the MipFilter is not checked.
      components = 0b0001;
      break;
    case FetchOpcode::kGetTextureWeights:
      switch (dimension) {
        case xenos::FetchOpDimension::k1D:
          components = 0b1001;
          break;
        case xenos::FetchOpDimension::k2D:
        case xenos::FetchOpDimension::kCube:
          components = 0b1011;
          break;
        case xenos::FetchOpDimension::k3DOrStacked:
          components = 0b1111;
          break;
      }
      if (attributes.mip_filter == xenos::TextureFilter::kBaseMap ||
          attributes.mip_filter == xenos::TextureFilter::kPoint) {
        components &= ~static_cast<u32>(0b1000);
      }
      break;
    case FetchOpcode::kSetTextureLOD:
    case FetchOpcode::kSetTextureGradientsHorz:
    case FetchOpcode::kSetTextureGradientsVert:
      components = 0b0000;
      break;
    default:
      REX_UNHANDLED_CASE(opcode);
  }
  return result.GetUsedResultComponents() & components;
}

namespace {
std::atomic<bool> scalar_b_from_z_with_3src_vector{false};
}  // namespace

void SetScalarBFromZWith3SrcVector(bool enabled) {
  scalar_b_from_z_with_3src_vector.store(enabled, std::memory_order_relaxed);
}

bool IsScalarBFromZWith3SrcVector() {
  return scalar_b_from_z_with_3src_vector.load(std::memory_order_relaxed);
}

namespace {
std::atomic<u32> alu_precision_bits{0};
}  // namespace

void SetAluPrecision(const alu::Precision& precision) {
  alu_precision_bits.store(static_cast<u32>(precision.exact_scalar_estimates) |
                               (static_cast<u32>(precision.round_toward_zero) << 1) |
                               (static_cast<u32>(precision.all_vertex_results) << 2) |
                               (static_cast<u32>(precision.pixel_shaders) << 3),
                           std::memory_order_relaxed);
}

alu::Precision GetAluPrecision() {
  const u32 bits = alu_precision_bits.load(std::memory_order_relaxed);
  alu::Precision precision;
  precision.exact_scalar_estimates = (bits & 0b0001) != 0;
  precision.round_toward_zero = (bits & 0b0010) != 0;
  precision.all_vertex_results = (bits & 0b0100) != 0;
  precision.pixel_shaders = (bits & 0b1000) != 0;
  return precision;
}

namespace {
std::atomic<bool> float16_extended_range{false};
std::atomic<bool> float16_extended_range_render_targets{false};
}  // namespace

void SetFloat16ExtendedRange(bool enabled) {
  float16_extended_range.store(enabled, std::memory_order_relaxed);
}

bool IsFloat16ExtendedRange() {
  return float16_extended_range.load(std::memory_order_relaxed);
}

void SetFloat16ExtendedRangeRenderTargets(bool enabled) {
  float16_extended_range_render_targets.store(enabled, std::memory_order_relaxed);
}

bool IsFloat16ExtendedRangeRenderTargets() {
  return IsFloat16ExtendedRange() &&
         float16_extended_range_render_targets.load(std::memory_order_relaxed);
}

static void ParseAluInstructionOperand(const AluInstruction& op, u32 i, u32 swizzle_component_count,
                                       InstructionOperand& out_op, u32 scalar_b_slot = 0) {
  out_op.is_negated = op.IsSrcNegated(i);
  u32 reg = op.GetSrcReg(i);
  if (op.IsSrcTemp(i)) {
    out_op.storage_source = InstructionStorageSource::kRegister;
    out_op.storage_index = AluInstruction::GetSrcTempReg(reg);
    out_op.is_absolute_value = AluInstruction::IsSrcTempValueAbsolute(reg);
    out_op.storage_addressing_mode = AluInstruction::IsSrcTempRelative(reg)
                                         ? InstructionStorageAddressingMode::kLoopRelative
                                         : InstructionStorageAddressingMode::kAbsolute;
  } else {
    out_op.storage_source = InstructionStorageSource::kConstantFloat;
    out_op.storage_index = reg;
    if (op.IsSrcConstAddressed(i)) {
      if (op.IsConstAddressRegisterRelative()) {
        out_op.storage_addressing_mode = InstructionStorageAddressingMode::kAddressRegisterRelative;
      } else {
        out_op.storage_addressing_mode = InstructionStorageAddressingMode::kLoopRelative;
      }
    } else {
      out_op.storage_addressing_mode = InstructionStorageAddressingMode::kAbsolute;
    }
    out_op.is_absolute_value = op.HasAbsConstants();
  }
  out_op.component_count = swizzle_component_count;
  u32 swizzle = op.GetSrcSwizzle(i);
  if (swizzle_component_count == 1) {
    // Scalar `a` (W).
    out_op.components[0] = GetSwizzledALUSourceComponent(swizzle, 3);
  } else if (swizzle_component_count == 2) {
    // Scalar left `a` (W) and right `b` (X, or Z, see GetScalarOperandBSwizzleSlot).
    out_op.components[0] = GetSwizzledALUSourceComponent(swizzle, 3);
    out_op.components[1] = GetSwizzledALUSourceComponent(swizzle, scalar_b_slot);
  } else if (swizzle_component_count == 3) {
    REX_ASSERT_ALWAYS();
  } else if (swizzle_component_count == 4) {
    for (u32 j = 0; j < swizzle_component_count; ++j) {
      out_op.components[j] = GetSwizzledALUSourceComponent(swizzle, j);
    }
  }
}

/**
 * Reports whether the vector operation is the default nop.
 *
 * When the vector and scalar operations are both nop, an export is marked as such rather than as
 * `mov r0._, r0 + retain_prev r0._`. The round trip is exact only for the o0 or oC0 target, since
 * the XNA assembler forces o0 or oC0 when the total write mask is empty.
 */
bool ParsedALUInstruction::IsVectorOpDefaultNop() const {
  if (vector_opcode != xenos::ucode::AluVectorOpcode::kMax ||
      vector_and_constant_result.original_write_mask || vector_and_constant_result.is_clamped ||
      vector_operands[0].storage_source != InstructionStorageSource::kRegister ||
      vector_operands[0].storage_index != 0 ||
      vector_operands[0].storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
      vector_operands[0].is_negated || vector_operands[0].is_absolute_value ||
      !vector_operands[0].IsStandardSwizzle() ||
      vector_operands[1].storage_source != InstructionStorageSource::kRegister ||
      vector_operands[1].storage_index != 0 ||
      vector_operands[1].storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
      vector_operands[1].is_negated || vector_operands[1].is_absolute_value ||
      !vector_operands[1].IsStandardSwizzle()) {
    return false;
  }
  if (vector_and_constant_result.storage_target == InstructionStorageTarget::kRegister) {
    if (vector_and_constant_result.storage_index != 0 ||
        vector_and_constant_result.storage_addressing_mode !=
            InstructionStorageAddressingMode::kAbsolute) {
      return false;
    }
  } else {
    if (IsScalarOpDefaultNop()) {
      return false;
    }
  }
  return true;
}

void ParseAluInstruction(const AluInstruction& op, xenos::ShaderType shader_type,
                         ParsedALUInstruction& instr) {
  instr.is_predicated = op.IsPredicated();
  instr.predicate_condition = op.GetPredicateCondition();

  bool is_export = op.IsExport();

  InstructionStorageTarget storage_target = InstructionStorageTarget::kRegister;
  u32 storage_index_export = 0;
  if (is_export) {
    storage_target = InstructionStorageTarget::kNone;
    // Both vector and scalar operation export to vector_dest.
    ExportRegister export_register = static_cast<ExportRegister>(op.GetVectorDest());
    if (export_register == ExportRegister::kExportAddress) {
      storage_target = InstructionStorageTarget::kExportAddress;
    } else if (export_register >= ExportRegister::kExportData0 &&
               export_register <= ExportRegister::kExportData4) {
      storage_target = InstructionStorageTarget::kExportData;
      storage_index_export =
          static_cast<u32>(export_register) - std::to_underlying(ExportRegister::kExportData0);
    } else if (shader_type == xenos::ShaderType::kVertex) {
      if (export_register >= ExportRegister::kVSInterpolator0 &&
          export_register <= ExportRegister::kVSInterpolator15) {
        storage_target = InstructionStorageTarget::kInterpolator;
        storage_index_export = static_cast<u32>(export_register) -
                               std::to_underlying(ExportRegister::kVSInterpolator0);
      } else if (export_register == ExportRegister::kVSPosition) {
        storage_target = InstructionStorageTarget::kPosition;
      } else if (export_register == ExportRegister::kVSPointSizeEdgeFlagKillVertex) {
        storage_target = InstructionStorageTarget::kPointSizeEdgeFlagKillVertex;
      }
    } else if (shader_type == xenos::ShaderType::kPixel) {
      if (export_register >= ExportRegister::kPSColor0 &&
          export_register <= ExportRegister::kPSColor3) {
        storage_target = InstructionStorageTarget::kColor;
        storage_index_export =
            static_cast<u32>(export_register) - std::to_underlying(ExportRegister::kPSColor0);
      } else if (export_register == ExportRegister::kPSDepth) {
        storage_target = InstructionStorageTarget::kDepth;
      }
    }
    if (storage_target == InstructionStorageTarget::kNone) {
      REX_ASSERT_ALWAYS();
      REXGPU_ERROR(
          "ShaderTranslator::ParseAluInstruction: Unsupported write to export "
          "{}",
          static_cast<u32>(export_register));
    }
  }

  xenos::ucode::AluVectorOpcode vector_opcode = op.GetVectorOpcode();
  instr.vector_opcode = vector_opcode;
  const xenos::ucode::AluVectorOpcodeTraits& vector_opcode_info =
      xenos::ucode::GetAluVectorOpcodeTraits(vector_opcode);
  instr.vector_opcode_name = vector_opcode_info.name;

  instr.vector_and_constant_result.storage_target = storage_target;
  instr.vector_and_constant_result.storage_addressing_mode =
      InstructionStorageAddressingMode::kAbsolute;
  if (is_export) {
    instr.vector_and_constant_result.storage_index = storage_index_export;
  } else {
    instr.vector_and_constant_result.storage_index = op.GetVectorDest();
    if (op.IsVectorDestRelative()) {
      instr.vector_and_constant_result.storage_addressing_mode =
          InstructionStorageAddressingMode::kLoopRelative;
    }
  }
  instr.vector_and_constant_result.is_clamped = op.IsVectorClamped();
  u32 constant_0_mask = op.GetConstant0WriteMask();
  u32 constant_1_mask = op.GetConstant1WriteMask();
  instr.vector_and_constant_result.original_write_mask =
      op.GetVectorOpResultWriteMask() | constant_0_mask | constant_1_mask;
  for (u32 i = 0; i < 4; ++i) {
    SwizzleSource component = GetSwizzleFromComponentIndex(i);
    if (constant_0_mask & (1 << i)) {
      component = SwizzleSource::k0;
    } else if (constant_1_mask & (1 << i)) {
      component = SwizzleSource::k1;
    }
    instr.vector_and_constant_result.components[i] = component;
  }

  instr.vector_operand_count = vector_opcode_info.GetOperandCount();
  for (u32 i = 0; i < instr.vector_operand_count; ++i) {
    InstructionOperand& vector_operand = instr.vector_operands[i];
    ParseAluInstructionOperand(op, i + 1, 4, vector_operand);
  }

  xenos::ucode::AluScalarOpcode scalar_opcode = op.GetScalarOpcode();
  instr.scalar_opcode = scalar_opcode;
  const xenos::ucode::AluScalarOpcodeTraits& scalar_opcode_info =
      xenos::ucode::GetAluScalarOpcodeTraits(scalar_opcode);
  instr.scalar_opcode_name = scalar_opcode_info.name;

  instr.scalar_result.storage_target = storage_target;
  instr.scalar_result.storage_addressing_mode = InstructionStorageAddressingMode::kAbsolute;
  if (is_export) {
    instr.scalar_result.storage_index = storage_index_export;
  } else {
    instr.scalar_result.storage_index = op.GetScalarDest();
    if (op.IsScalarDestRelative()) {
      instr.scalar_result.storage_addressing_mode = InstructionStorageAddressingMode::kLoopRelative;
    }
  }
  instr.scalar_result.is_clamped = op.IsScalarClamped();
  instr.scalar_result.original_write_mask = op.GetScalarOpResultWriteMask();
  for (u32 i = 0; i < 4; ++i) {
    instr.scalar_result.components[i] = GetSwizzleFromComponentIndex(i);
  }

  instr.scalar_operand_count = scalar_opcode_info.operand_count;
  if (instr.scalar_operand_count) {
    if (instr.scalar_operand_count == 1) {
      ParseAluInstructionOperand(
          op, 3, scalar_opcode_info.single_operand_is_two_component ? 2 : 1,
          instr.scalar_operands[0],
          GetScalarOperandBSwizzleSlot(instr.vector_operand_count, IsScalarBFromZWith3SrcVector()));
    } else {
      bool src3_negate = op.IsSrcNegated(3);
      u32 src3_swizzle = op.GetSrcSwizzle(3);

      // Left constant operand (`a`, W swizzle).
      InstructionOperand& const_op = instr.scalar_operands[0];
      const_op.is_negated = src3_negate;
      const_op.is_absolute_value = op.HasAbsConstants();
      const_op.storage_source = InstructionStorageSource::kConstantFloat;
      const_op.storage_index = op.GetSrcReg(3);
      if (op.IsSrcConstAddressed(3)) {
        if (op.IsConstAddressRegisterRelative()) {
          const_op.storage_addressing_mode =
              InstructionStorageAddressingMode::kAddressRegisterRelative;
        } else {
          const_op.storage_addressing_mode = InstructionStorageAddressingMode::kLoopRelative;
        }
      } else {
        const_op.storage_addressing_mode = InstructionStorageAddressingMode::kAbsolute;
      }
      const_op.component_count = 1;
      const_op.components[0] = GetSwizzledALUSourceComponent(src3_swizzle, 3);

      // Right temporary register operand (`b`, X swizzle).
      InstructionOperand& temp_op = instr.scalar_operands[1];
      temp_op.is_negated = src3_negate;
      temp_op.is_absolute_value = op.HasAbsConstants();
      temp_op.storage_source = InstructionStorageSource::kRegister;
      temp_op.storage_index = op.GetScalarConstRegOpSrcTempReg();
      temp_op.storage_addressing_mode = InstructionStorageAddressingMode::kAbsolute;
      temp_op.component_count = 1;
      temp_op.components[0] = GetSwizzledALUSourceComponent(src3_swizzle, 0);

      // The console reads the register for both operands when they have the same component.
      if (const_op.components[0] == temp_op.components[0]) {
        const_op = temp_op;
      }
    }
  }
}

bool ParsedALUInstruction::IsScalarOpDefaultNop() const {
  if (scalar_opcode != xenos::ucode::AluScalarOpcode::kRetainPrev ||
      scalar_result.original_write_mask || scalar_result.is_clamped) {
    return false;
  }
  if (scalar_result.storage_target == InstructionStorageTarget::kRegister) {
    if (scalar_result.storage_index != 0 ||
        scalar_result.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute) {
      return false;
    }
  }
  // For exports with both nop, the vector operation is kept to mark the destination as an export.
  return true;
}

bool ParsedALUInstruction::IsNop() const {
  return scalar_opcode == xenos::ucode::AluScalarOpcode::kRetainPrev &&
         !scalar_result.GetUsedWriteMask() && !scalar_result.is_clamped &&
         !vector_and_constant_result.GetUsedWriteMask() &&
         !xenos::ucode::GetAluVectorOpcodeTraits(vector_opcode).changed_state;
}

bool ParsedALUInstruction::ScalarNeedsPreviousAddressRegister() const {
  return vector_opcode == xenos::ucode::AluVectorOpcode::kMaxA &&
         std::ranges::any_of(std::span(scalar_operands).first(scalar_operand_count),
                             [](const InstructionOperand& operand) {
                               return operand.storage_addressing_mode ==
                                      InstructionStorageAddressingMode::kAddressRegisterRelative;
                             });
}

u32 ParsedALUInstruction::GetMemExportStreamConstant() const {
  if (vector_and_constant_result.storage_target == InstructionStorageTarget::kExportAddress &&
      vector_opcode == xenos::ucode::AluVectorOpcode::kMad &&
      vector_and_constant_result.GetUsedResultComponents() == 0b1111 &&
      !vector_and_constant_result.is_clamped &&
      vector_operands[2].storage_source == InstructionStorageSource::kConstantFloat &&
      vector_operands[2].storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute &&
      vector_operands[2].IsStandardSwizzle() && !vector_operands[2].is_negated &&
      !vector_operands[2].is_absolute_value) {
    return vector_operands[2].storage_index;
  }
  return UINT32_MAX;
}

}  // namespace rex::gpu
