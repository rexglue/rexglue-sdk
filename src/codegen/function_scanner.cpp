#include "decoded_binary.h"
#include "ppc/disasm.h"
#include "ppc/instruction.h"
#include "ppc/opcode.h"

#include <algorithm>
#include <array>
#include <limits>
#include <queue>
#include <set>
#include <stack>
#include <string_view>
#include <unordered_set>

#include <format>

#include "binary_view.h"
#include "codegen_context.h"
#include "function_scanner.h"
#include <rex/logging/log_category.h>
#include "codegen_categories.h"

#include <rex/memory/endian.h>
#include <rex/types.h>

namespace rex::codegen {

using rex::codegen::detail::Instruction;
using rex::codegen::detail::Opcode;

namespace {

enum class JumpTableType : u8 {
  kAbsolute,
  kComputed,
  kByteOffset,
  kShortOffset,
};

struct JumpTableMatch {
  JumpTableType type = JumpTableType::kAbsolute;
  u8 ctr_source_reg = 0;
  u8 table_reg = 0;
  u8 base_reg = 0;
  u8 index_reg = 0;
  u8 offset_reg = 0;
  u8 shift_amount = 0;
  GuestAddrT table_high = 0;
  GuestAddrT table_low = 0;
  GuestAddrT base_high = 0;
  GuestAddrT base_low = 0;

  bool found_mtctr = false;
  bool found_add = false;
  bool found_load = false;
  bool found_shift = false;
  bool found_table_lis = false;
  bool found_table_addi = false;
  bool found_base_lis = false;
  bool found_base_addi = false;

  GuestAddrT GetTableAddress() const { return table_high + static_cast<i16>(table_low); }
  GuestAddrT GetBaseAddress() const { return base_high + static_cast<i16>(base_low); }
};

struct Bounds {
  u32 max_entries = 0;
  u8 index_reg = 0;
  u32 default_target = 0;
  bool found = false;
  bool from_compare = false;
};

}  // namespace

namespace {

/**
 * Reports whether a block ends at an instruction. Null or all ones padding and returns end a
 * block. An unknown opcode such as a 64 bit rotate does not, and is emitted as a comment. A bcctrl
 * is a call. An unconditional bcctr ends a block and a conditional one falls through when its
 * condition fails.
 */
bool IsBlockTerminator(const DecodedInsn& insn, const CodeRegion& region,
                       const std::unordered_set<u32>& known_functions) {
  using namespace rex::codegen::detail;

  u32 raw = static_cast<u32>(insn.code);
  if (raw == 0x00000000 || raw == 0xFFFFFFFF) {
    return true;
  }

  if (IsReturn(insn))
    return true;

  if (insn.opcode == Opcode::bcctr || insn.opcode == Opcode::bcctrl) {
    return insn.opcode == Opcode::bcctr && !IsConditional(insn);
  }

  if (IsBranch(insn) && !IsConditional(insn) && !IsCall(insn)) {
    auto target = GetBranchTarget(insn);
    if (target) {
      if (!region.Contains(*target))
        return true;
      if (known_functions.contains(*target))
        return true;
    }
    return true;
  }

  return false;
}

constexpr u8 kEveryCRField = 0xFF;

/**
 * Returns the condition register fields an instruction writes, as a mask with bit n set for crn.
 * A call and an undecodable word give every field.
 */
u8 GetCRFieldsWritten(const DecodedInsn& insn) {
  using namespace rex::codegen::detail;

  if (IsCall(insn))
    return kEveryCRField;

  ppc_insn decoded{};
  Disassemble(&insn.code, 4, insn.address, decoded);
  if (decoded.opcode == nullptr)
    return kEveryCRField;

  const std::string_view name = decoded.opcode->name;
  const u32 word = static_cast<u32>(insn.code);
  const u32 primary = word >> 26;
  if (name.starts_with("mtcr") || name.starts_with("mtocrf"))
    return kEveryCRField;
  if (name.starts_with("cmp") || name.starts_with("fcmp") || name.starts_with("mcr") ||
      name.starts_with("cr")) {
    return static_cast<u8>(1u << ((word >> 23) & 7));
  }
  if (name.ends_with('.')) {
    if (primary == 4 || primary == 5 || primary == 6)
      return 1u << 6;
    if (primary == 59 || primary == 63)
      return 1u << 1;
    return 1u << 0;
  }
  return 0;
}

/** Returns the mnemonic of an instruction, empty for an undecodable word. */
std::string_view GetMnemonic(const DecodedInsn& insn) {
  ppc_insn decoded{};
  rex::codegen::detail::Disassemble(&insn.code, 4, insn.address, decoded);
  return decoded.opcode ? std::string_view(decoded.opcode->name) : std::string_view();
}

/** Reports whether an instruction can write memory. An undecodable word counts as a write. */
bool WritesMemory(const DecodedInsn& insn) {
  const std::string_view name = GetMnemonic(insn);
  return name.empty() || name.starts_with("st") || name.starts_with("dcbz");
}

/**
 * Reports whether an instruction changes the low 32 bits of a register. A rotate by 0 with a full
 * mask (rlwinm rN,rN,0,0,31) and a move of the register to itself (or rN,rN,rN) do not.
 */
bool WritesRegister(const DecodedInsn& insn, u8 reg) {
  using namespace rex::codegen::detail;

  if (!(GetRegisterEffects(insn).gpr_def & (1u << reg)))
    return false;
  if (insn.opcode == Opcode::rlwinm) {
    return !(insn.M.RS == reg && insn.M.RA == reg && insn.M.SH == 0 && insn.M.MB == 0 &&
             insn.M.ME == 31);
  }
  if (insn.opcode == Opcode::mr || insn.opcode == Opcode::or_)
    return !(insn.X.RT == reg && insn.X.RA == reg && insn.X.RB == reg);
  return true;
}

/**
 * Reports whether the value an instruction computes depends only on general purpose registers
 * other than its own destination, and on memory. A move from a special register and an add or
 * subtract with carry in do not qualify.
 */
bool IsRepeatable(const DecodedInsn& insn) {
  const rex::codegen::detail::RegisterEffects effects = GetRegisterEffects(insn);
  if (effects.gpr_def & effects.gpr_use)
    return false;
  const std::string_view name = GetMnemonic(insn);
  constexpr std::array<std::string_view, 7> kPrefixes = {"mf",    "adde",   "addme", "addze",
                                                         "subfe", "subfme", "subfze"};
  return !name.empty() && std::ranges::none_of(kPrefixes, [&](std::string_view prefix) {
    return name.starts_with(prefix);
  });
}

/**
 * Scans back from a bctr for the bound of its index register. The scan starts no lower than the
 * function start and ends at the nearest conditional branch. Before that branch, a clrlwi of the
 * index register (rlwinm with SH 0, ME 31 and MB above 0) gives 2^(32-MB) entries, and an
 * unconditional terminator, the function start and the scan limit give no bound. Any other write
 * to the register gives no bound, except a repeat of the write before the compare (see below).
 * An instruction that leaves the register unchanged (see WritesRegister) is not a write.
 *
 * The branch bounds the table when all of these hold.
 * - It is a bc or bclr that tests the LT or GT bit of one CR field and does not decrement CTR.
 * - The nearest earlier write to that field is a cmpli of the index register with an immediate,
 *   and nothing from the cmpli to the bctr writes the register, except the repeat below.
 * - One side of the branch reaches the bctr. That is the fall through of a conditional return or
 *   of a branch whose target is outside the span from the branch to the bctr, or the taken side
 *   of a branch over an unconditional b that leaves the span.
 *
 * GT clear on the side of the bctr gives the immediate plus one entries. LT set gives the
 * immediate entries, and no bound for an immediate of 0. A signed compare (cmpi) and a test of
 * the EQ or SO bit give no bound. The jump table entry limit applies to a clrlwi bound and not to
 * a cmpli bound.
 *
 * A compiler can repeat the load or the arithmetic that produced the index after the branch. One
 * write to the register after the branch keeps the bound when all of these hold.
 * - The fall through of the branch reaches the bctr.
 * - The nearest write to the register before the cmpli has the same instruction word.
 * - The instruction reads no register that it writes, no special register and no carry.
 * - Every instruction between the two writes, other than the cmpli and conditional branches,
 *   writes no register the repeated instruction reads, no CR field of the compare and no memory,
 *   and is not a call.
 *
 * @param region The code region that holds the bctr.
 * @param expected_reg The index register of the bctr.
 * @param func_start The function start, the lowest address the scan reaches.
 * @return The bound found.
 */
Bounds ScanForBounds(DecodedBinary& decoded, const Limits& limits, u32 bctr_addr,
                     const CodeRegion& region, u8 expected_reg, u32 func_start) {
  using namespace rex::codegen::detail;

  constexpr u32 kBranchOptionMask = 0x1C;
  constexpr u32 kBranchIfTrue = 0x0C;
  constexpr u32 kBranchIfFalse = 0x04;
  constexpr u32 kBitLT = 0;
  constexpr u32 kBitGT = 1;

  Bounds result;
  const int backward_scan_limit = static_cast<int>(limits.backward_scan_limit);
  const u32 scan_lower_bound = std::max(region.start, func_start);

  REXCG_TRACE(
      "scanForBounds: bctr=0x{:08X} region=[0x{:08X}-0x{:08X}] funcStart=0x{:08X} expectedReg=r{}",
      bctr_addr, region.start, region.end, func_start, expected_reg);

  auto no_bound = [&](std::string_view reason, u32 at) {
    REXCG_TRACE("scanForBounds: bctr=0x{:08X} no bound, {} at 0x{:08X}", bctr_addr, reason, at);
    return result;
  };
  const DecodedInsn* repeated_write = nullptr;
  u32 repeated_sources = 0;
  auto keeps_repeated_value = [&](const DecodedInsn& insn) {
    return !IsCall(insn) && !WritesMemory(insn) && !WritesRegister(insn, expected_reg) &&
           !(GetRegisterEffects(insn).gpr_def & repeated_sources);
  };
  auto leaves_span = [&](const DecodedInsn& branch) {
    const auto target = GetBranchTarget(branch);
    return target && (*target <= branch.address || *target > bctr_addr);
  };

  const DecodedInsn* bounding_branch = nullptr;
  u8 fields_after_branch = 0;
  bool table_on_taken_side = false;

  u32 scan_addr = bctr_addr;
  int scanned = 0;
  for (; scanned < backward_scan_limit && scan_addr >= scan_lower_bound + 4; scanned++) {
    scan_addr -= 4;
    auto* insn = decoded.FindInsn(scan_addr);
    if (!insn)
      return no_bound("no instruction", scan_addr);

    if (IsTerminator(*insn) && IsConditional(*insn)) {
      bounding_branch = insn;
      break;
    }

    if (IsTerminator(*insn)) {
      auto* before = scan_addr >= scan_lower_bound + 4 ? decoded.FindInsn(scan_addr - 4) : nullptr;
      const bool is_inverted_form = insn->opcode == Opcode::b && leaves_span(*insn) && before &&
                                    before->opcode == Opcode::bc && IsConditional(*before) &&
                                    GetBranchTarget(*before) == scan_addr + 4;
      if (!is_inverted_form || repeated_write)
        return no_bound("unconditional terminator", scan_addr);
      bounding_branch = before;
      table_on_taken_side = true;
      scan_addr -= 4;
      scanned++;
      break;
    }

    if (repeated_write) {
      if (!keeps_repeated_value(*insn))
        return no_bound("index register written", repeated_write->address);
      fields_after_branch |= GetCRFieldsWritten(*insn);
      continue;
    }

    if (!WritesRegister(*insn, expected_reg))
      continue;

    if (insn->opcode == Opcode::rlwinm && insn->M.RA == expected_reg && insn->M.SH == 0 &&
        insn->M.ME == 31 && insn->M.MB > 0) {
      result.max_entries = std::min(1u << (32 - insn->M.MB), limits.max_jump_table_entries);
      result.index_reg = expected_reg;
      result.found = true;
      REXCG_TRACE("scanForBounds: bctr=0x{:08X} bound {} from clrlwi at 0x{:08X} MB={}", bctr_addr,
                  result.max_entries, scan_addr, static_cast<unsigned>(insn->M.MB));
      return result;
    }

    if (!IsRepeatable(*insn))
      return no_bound("index register written", scan_addr);
    repeated_write = insn;
    repeated_sources = GetRegisterEffects(*insn).gpr_use;
  }

  if (!bounding_branch)
    return no_bound("no conditional branch down to", scan_addr);

  const u32 branch_addr = bounding_branch->address;
  const bool is_return = bounding_branch->opcode == Opcode::bclr;
  if (bounding_branch->opcode != Opcode::bc && !is_return)
    return no_bound("branch is not bc or bclr", branch_addr);

  const u32 branch_options = is_return ? bounding_branch->XL.BO : bounding_branch->B.BO;
  const u32 condition_bit = is_return ? bounding_branch->XL.BI : bounding_branch->B.BI;
  const u32 options = branch_options & kBranchOptionMask;
  if (options != kBranchIfTrue && options != kBranchIfFalse)
    return no_bound("branch does not test one CR bit", branch_addr);
  if (!table_on_taken_side && !is_return && !leaves_span(*bounding_branch))
    return no_bound("both sides of the branch reach the bctr", branch_addr);

  const u32 field = condition_bit >> 2;
  const u32 bit = condition_bit & 3;
  const bool branches_when_set = options == kBranchIfTrue;
  const bool set_on_table_side = branches_when_set == table_on_taken_side;
  const bool is_inclusive = bit == kBitGT && !set_on_table_side;
  const bool is_exclusive = bit == kBitLT && set_on_table_side;
  if (!is_inclusive && !is_exclusive)
    return no_bound("branch condition is not an upper limit", branch_addr);

  if (repeated_write && (fields_after_branch & (1u << field)))
    return no_bound("index register written", repeated_write->address);

  const DecodedInsn* compare = nullptr;
  bool found_first_write = repeated_write == nullptr;
  for (scanned++; scanned < backward_scan_limit && scan_addr >= scan_lower_bound + 4; scanned++) {
    scan_addr -= 4;
    auto* insn = decoded.FindInsn(scan_addr);
    if (!insn)
      return no_bound("no instruction", scan_addr);
    if (IsTerminator(*insn) && !IsConditional(*insn))
      return no_bound("unconditional terminator before the branch", scan_addr);

    const bool is_conditional_branch = IsTerminator(*insn) && !IsCall(*insn);
    const bool writes_field = (GetCRFieldsWritten(*insn) & (1u << field)) != 0;
    if (compare) {
      if (static_cast<u32>(insn->code) == static_cast<u32>(repeated_write->code)) {
        found_first_write = true;
        break;
      }
      if (is_conditional_branch || (keeps_repeated_value(*insn) && !writes_field))
        continue;
      break;
    }

    if (WritesRegister(*insn, expected_reg))
      return no_bound("index register written before the branch", scan_addr);
    if (!writes_field) {
      if (repeated_write && !is_conditional_branch && !keeps_repeated_value(*insn))
        break;
      continue;
    }

    if (insn->opcode != Opcode::cmpli || ((static_cast<u32>(insn->code) >> 23) & 7) != field ||
        insn->D.RA != expected_reg) {
      return no_bound("CR field not written by a cmpli of the index register", scan_addr);
    }
    if (is_exclusive && insn->D.UIMM() == 0)
      return no_bound("limit of 0", scan_addr);

    compare = insn;
    if (!repeated_write)
      break;
  }

  if (!found_first_write)
    return no_bound("index register written", repeated_write->address);
  if (!compare)
    return no_bound("no compare down to", scan_addr);

  result.max_entries = is_inclusive ? compare->D.UIMM() + 1 : compare->D.UIMM();
  result.index_reg = expected_reg;
  result.found = true;
  result.from_compare = true;
  REXCG_TRACE("scanForBounds: bctr=0x{:08X} bound {} from cmpli at 0x{:08X} branch at 0x{:08X}",
              bctr_addr, result.max_entries, compare->address, branch_addr);
  return result;
}

}  // anonymous namespace

/**
 * The scan runs back from the bctr through mtctr, the load, the optional add of a base, and the
 * lis and addi or ori pairs of the table and base addresses. It does not stop at conditional
 * branches, which are often bounds checks. The index register is traced back through slwi only
 * (rlwinm with SH above 0, MB 0 and ME 31-SH) until another instruction writes it. An addi low
 * half is sign extended and an ori low half is OR ed. Targets must be 4 byte aligned, inside the
 * code region and not below the function start. A target pointing at null padding is stored as
 * the sentinel 0, which codegen emits as a trap.
 *
 * A cmpli bound (see ScanForBounds) gives the entry count. Any other table is read up to the
 * clrlwi bound or the jump table entry limit. The read ends earlier at an entry that fails a
 * target test, at an entry whose address reaches the lowest target above the table address, and
 * at an entry whose address is a known function entry.
 */
std::optional<JumpTable> DetectJumpTable(DecodedBinary& decoded, const Limits& limits,
                                         u32 bctr_addr, const CodeRegion& containing_region,
                                         u32 func_start, u32 func_end,
                                         const std::unordered_set<u32>& known_functions) {
  using namespace rex::codegen::detail;

  const int k_max_backward_scan = static_cast<int>(limits.backward_scan_limit);
  const u32 k_max_table_entries = limits.max_jump_table_entries;

  u8 ctr_source_reg = 0xFF;
  u32 table_addr = 0;
  u32 base_addr = 0;
  u32 pending_table_lo = 0, pending_table_hi = 0;
  u32 pending_base_lo = 0, pending_base_hi = 0;
  bool has_pending_table_lo = false, has_pending_table_hi = false;
  bool has_pending_base_lo = false, has_pending_base_hi = false;
  bool pending_table_lo_is_addi = false, pending_base_lo_is_addi = false;

  auto combine_hi_lo = [](u32 hi, u32 lo, bool is_addi) -> u32 {
    if (is_addi) {
      return hi + static_cast<u32>(static_cast<i32>(static_cast<i16>(lo)));
    } else {
      return hi | lo;
    }
  };
  JumpTableType table_type = JumpTableType::kAbsolute;
  u8 index_reg = 0xFF;
  u8 final_index_reg = 0xFF;
  int shift_amount = 0;
  u32 entry_size = 4;

  u32 scan_addr = bctr_addr;
  bool found_mtctr = false;
  bool found_load = false;

  for (int i = 0; i < k_max_backward_scan && scan_addr >= containing_region.start + 4; i++) {
    scan_addr -= 4;
    auto* insn = decoded.FindInsn(scan_addr);
    if (!insn)
      break;

    if (IsTerminator(*insn) && !IsConditional(*insn))
      break;

    if (!found_mtctr) {
      if (insn->opcode == Opcode::mtctr) {
        ctr_source_reg = insn->XFX.RT;
        found_mtctr = true;
        continue;
      }
    }

    if (found_mtctr && !found_load) {
      if (insn->opcode == Opcode::lwzx && insn->X.RT == ctr_source_reg) {
        table_type = JumpTableType::kAbsolute;
        index_reg = insn->X.RB;
        final_index_reg = index_reg;
        entry_size = 4;
        found_load = true;
        REXCG_TRACE("detectJumpTable: bctr=0x{:08X} found lwzx at 0x{:08X}", bctr_addr, scan_addr);
        continue;
      }

      if (insn->opcode == Opcode::lbzx && insn->X.RT == ctr_source_reg) {
        if (table_type != JumpTableType::kComputed) {
          table_type = JumpTableType::kByteOffset;
        }
        index_reg = insn->X.RB;
        final_index_reg = index_reg;
        entry_size = 1;
        found_load = true;
        REXCG_TRACE("detectJumpTable: bctr=0x{:08X} found lbzx at 0x{:08X}", bctr_addr, scan_addr);
        continue;
      }

      if (insn->opcode == Opcode::lhzx && insn->X.RT == ctr_source_reg) {
        if (table_type != JumpTableType::kComputed) {
          table_type = JumpTableType::kShortOffset;
        }
        index_reg = insn->X.RB;
        final_index_reg = index_reg;
        entry_size = 2;
        found_load = true;
        REXCG_TRACE("detectJumpTable: bctr=0x{:08X} found lhzx at 0x{:08X}", bctr_addr, scan_addr);
        continue;
      }

      if (insn->opcode == Opcode::add && insn->XO.RT == ctr_source_reg) {
        if (insn->XO.RA == ctr_source_reg) {
          ctr_source_reg = insn->XO.RB;
        } else {
          ctr_source_reg = insn->XO.RA;
        }
        REXCG_TRACE("detectJumpTable: bctr=0x{:08X} found add at 0x{:08X}, now tracking r{}",
                    bctr_addr, scan_addr, ctr_source_reg);
        continue;
      }

      if (insn->opcode == Opcode::rlwinm && insn->M.RA == ctr_source_reg) {
        shift_amount = insn->M.SH;
        if (shift_amount > 0) {
          table_type = JumpTableType::kComputed;
        }
        ctr_source_reg = insn->M.RS;
        REXCG_TRACE("detectJumpTable: bctr=0x{:08X} found rlwinm at 0x{:08X}", bctr_addr,
                    scan_addr);
        continue;
      }

      REXCG_TRACE(
          "detectJumpTable: bctr=0x{:08X} unhandled insn at 0x{:08X} opcode={} while looking for "
          "load into r{}",
          bctr_addr, scan_addr, static_cast<int>(insn->opcode), ctr_source_reg);
    }

    if (found_load && index_reg != 0xFF) {
      u8 dest_reg = 0xFF;

      if (insn->opcode == Opcode::rlwinm) {
        dest_reg = insn->M.RA;
      } else if (insn->opcode == Opcode::srawi || insn->opcode == Opcode::sraw ||
                 insn->opcode == Opcode::srw || insn->opcode == Opcode::slw ||
                 insn->opcode == Opcode::or_ || insn->opcode == Opcode::and_ ||
                 insn->opcode == Opcode::xor_ || insn->opcode == Opcode::mr) {
        dest_reg = insn->X.RA;
      } else if (insn->opcode == Opcode::lbz || insn->opcode == Opcode::lhz ||
                 insn->opcode == Opcode::lwz || insn->opcode == Opcode::li ||
                 insn->opcode == Opcode::lis || insn->opcode == Opcode::addi) {
        dest_reg = insn->D.RT;
      } else if (insn->opcode == Opcode::lbzx || insn->opcode == Opcode::lhzx ||
                 insn->opcode == Opcode::lwzx) {
        dest_reg = insn->X.RT;
      } else if (insn->opcode == Opcode::add || insn->opcode == Opcode::subf) {
        dest_reg = insn->XO.RT;
      }

      if (dest_reg == index_reg) {
        if (insn->opcode == Opcode::rlwinm) {
          u8 sh = insn->M.SH;
          u8 mb = insn->M.MB;
          u8 me = insn->M.ME;
          if (sh > 0 && mb == 0 && me == (31 - sh)) {
            index_reg = insn->M.RS;
            final_index_reg = index_reg;
            REXCG_TRACE("detectJumpTable: bctr=0x{:08X} found slwi at 0x{:08X} indexReg now r{}",
                        bctr_addr, scan_addr, index_reg);
          } else {
            REXCG_TRACE(
                "detectJumpTable: bctr=0x{:08X} indexReg r{} overwritten by non-slwi rlwinm at "
                "0x{:08X}, stop tracing",
                bctr_addr, index_reg, scan_addr);
            index_reg = 0xFF;
          }
        } else {
          REXCG_TRACE(
              "detectJumpTable: bctr=0x{:08X} indexReg r{} overwritten at 0x{:08X}, stop tracing",
              bctr_addr, index_reg, scan_addr);
          index_reg = 0xFF;
        }
      }
    }

    if (found_mtctr) {
      if (insn->opcode == Opcode::lis) {
        u32 hi = static_cast<u32>(static_cast<u16>(insn->D.d)) << 16;
        REXCG_TRACE("detectJumpTable: bctr=0x{:08X} found lis at 0x{:08X} hi=0x{:08X} foundLoad={}",
                    bctr_addr, scan_addr, hi, found_load);
        if (found_load) {
          if (table_addr == 0) {
            table_addr = has_pending_table_lo
                             ? combine_hi_lo(hi, pending_table_lo, pending_table_lo_is_addi)
                             : hi;
            has_pending_table_lo = false;
            REXCG_TRACE("detectJumpTable: bctr=0x{:08X} set tableAddr=0x{:08X}", bctr_addr,
                        table_addr);
          }
        } else {
          if (base_addr == 0) {
            base_addr = has_pending_base_lo
                            ? combine_hi_lo(hi, pending_base_lo, pending_base_lo_is_addi)
                            : hi;
            has_pending_base_lo = false;
            REXCG_TRACE("detectJumpTable: bctr=0x{:08X} set baseAddr=0x{:08X}", bctr_addr,
                        base_addr);
          }
        }
      }

      if (insn->opcode == Opcode::addi || insn->opcode == Opcode::ori) {
        u32 lo = static_cast<u16>(insn->D.d);
        bool is_addi = (insn->opcode == Opcode::addi);
        REXCG_TRACE("detectJumpTable: bctr=0x{:08X} found {} at 0x{:08X} lo=0x{:04X} foundLoad={}",
                    bctr_addr, is_addi ? "addi" : "ori", scan_addr, lo, found_load);
        if (found_load) {
          if (table_addr == 0) {
            if (has_pending_table_hi) {
              table_addr = combine_hi_lo(pending_table_hi, lo, is_addi);
              has_pending_table_hi = false;
              REXCG_TRACE("detectJumpTable: bctr=0x{:08X} set tableAddr=0x{:08X} from pending",
                          bctr_addr, table_addr);
            } else if (!has_pending_table_lo) {
              pending_table_lo = lo;
              pending_table_lo_is_addi = is_addi;
              has_pending_table_lo = true;
              REXCG_TRACE("detectJumpTable: bctr=0x{:08X} pending tableLo=0x{:04X}", bctr_addr, lo);
            }
          } else if ((table_addr & 0xFFFF) == 0) {
            table_addr = combine_hi_lo(table_addr, lo, is_addi);
            REXCG_TRACE("detectJumpTable: bctr=0x{:08X} combined tableAddr=0x{:08X}", bctr_addr,
                        table_addr);
          }
        } else {
          if (base_addr == 0) {
            if (has_pending_base_hi) {
              base_addr = combine_hi_lo(pending_base_hi, lo, is_addi);
              has_pending_base_hi = false;
              REXCG_TRACE("detectJumpTable: bctr=0x{:08X} set baseAddr=0x{:08X} from pending",
                          bctr_addr, base_addr);
            } else if (!has_pending_base_lo) {
              pending_base_lo = lo;
              pending_base_lo_is_addi = is_addi;
              has_pending_base_lo = true;
              REXCG_TRACE("detectJumpTable: bctr=0x{:08X} pending baseLo=0x{:04X}", bctr_addr, lo);
            }
          } else if ((base_addr & 0xFFFF) == 0) {
            base_addr = combine_hi_lo(base_addr, lo, is_addi);
            REXCG_TRACE("detectJumpTable: bctr=0x{:08X} combined baseAddr=0x{:08X}", bctr_addr,
                        base_addr);
          }
        }
      }
    }
  }

  REXCG_TRACE(
      "detectJumpTable: bctr=0x{:08X} scan complete: foundMtctr={} foundLoad={} tableAddr=0x{:08X} "
      "baseAddr=0x{:08X}",
      bctr_addr, found_mtctr, found_load, table_addr, base_addr);

  if (!found_mtctr || !found_load || table_addr == 0) {
    REXCG_TRACE(
        "detectJumpTable: bctr=0x{:08X} FAILED foundMtctr={} foundLoad={} tableAddr=0x{:08X}",
        bctr_addr, found_mtctr, found_load, table_addr);
    return std::nullopt;
  }

  if (table_type != JumpTableType::kAbsolute && base_addr == 0) {
    base_addr = containing_region.start;
  }

  auto bounds =
      ScanForBounds(decoded, limits, bctr_addr, containing_region, final_index_reg, func_start);
  u32 entry_count = bounds.found ? bounds.max_entries : k_max_table_entries;

  JumpTable jt;
  jt.bctr_address = bctr_addr;
  jt.table_address = table_addr;
  jt.index_register = final_index_reg;

  REXCG_TRACE(
      "detectJumpTable: bctr=0x{:08X} reading {} entries from table=0x{:08X} base=0x{:08X} type={}",
      bctr_addr, entry_count, table_addr, base_addr, static_cast<int>(table_type));

  u32 lowest_target = std::numeric_limits<u32>::max();
  std::string_view stop_reason = bounds.found ? "bound" : "entry limit";

  for (u32 i = 0; i < entry_count; i++) {
    const u32 entry_addr = table_addr + i * entry_size;
    if (!bounds.from_compare && entry_addr >= lowest_target) {
      stop_reason = "lowest target";
      break;
    }
    if (!bounds.from_compare && i > 0 && known_functions.contains(entry_addr)) {
      stop_reason = "function entry";
      break;
    }

    u32 target = 0;
    bool read_failed = false;

    switch (table_type) {
      case JumpTableType::kAbsolute: {
        auto val = decoded.Read<u32>(entry_addr);
        if (!val) {
          read_failed = true;
          break;
        }
        target = *val;
        break;
      }
      case JumpTableType::kByteOffset: {
        auto val = decoded.Read<u8>(entry_addr);
        if (!val) {
          read_failed = true;
          break;
        }
        target = base_addr + *val;
        REXCG_TRACE("detectJumpTable: bctr=0x{:08X} entry[{}] offset=0x{:02X} target=0x{:08X}",
                    bctr_addr, i, *val, target);
        break;
      }
      case JumpTableType::kComputed: {
        const std::optional<u32> val = entry_size == 2
                                           ? std::optional<u32>(decoded.Read<u16>(entry_addr))
                                           : std::optional<u32>(decoded.Read<u8>(entry_addr));
        if (!val) {
          read_failed = true;
          break;
        }
        target = base_addr + (*val << shift_amount);
        break;
      }
      case JumpTableType::kShortOffset: {
        auto val = decoded.Read<u16>(entry_addr);
        if (!val) {
          read_failed = true;
          break;
        }
        target = base_addr + *val;
        break;
      }
    }

    if (read_failed) {
      REXCG_TRACE("detectJumpTable: bctr=0x{:08X} entry[{}] read failed at 0x{:08X}", bctr_addr, i,
                  entry_addr);
      if (jt.targets.empty())
        return std::nullopt;
      stop_reason = "read failure";
      break;
    }

    if (target & 3) {
      REXCG_TRACE("detectJumpTable: bctr=0x{:08X} entry[{}] target=0x{:08X} not 4 byte aligned",
                  bctr_addr, i, target);
      if (jt.targets.empty())
        return std::nullopt;
      stop_reason = "invalid target";
      break;
    }

    if (target == 0 || !containing_region.Contains(target)) {
      if (target != 0) {
        auto outside_insn = decoded.Read<u32>(target);
        if (outside_insn && (*outside_insn == 0x00000000 || *outside_insn == 0xFFFFFFFF)) {
          REXCG_TRACE("detectJumpTable: bctr=0x{:08X} entry[{}] target=0x{:08X} null jump sentinel",
                      bctr_addr, i, target);
          jt.targets.push_back(0);
          continue;
        }
      }
      REXCG_TRACE(
          "detectJumpTable: bctr=0x{:08X} entry[{}] target=0x{:08X} invalid (region "
          "0x{:08X}-0x{:08X})",
          bctr_addr, i, target, containing_region.start, containing_region.end);
      if (jt.targets.empty())
        return std::nullopt;
      stop_reason = "invalid target";
      break;
    }

    if (target < func_start) {
      REXCG_TRACE("detectJumpTable: bctr=0x{:08X} entry[{}] target=0x{:08X} < funcStart=0x{:08X}",
                  bctr_addr, i, target, func_start);
      if (jt.targets.empty())
        return std::nullopt;
      stop_reason = "invalid target";
      break;
    }

    auto target_insn = decoded.Read<u32>(target);
    if (target_insn && (*target_insn == 0x00000000 || *target_insn == 0xFFFFFFFF)) {
      REXCG_TRACE(
          "detectJumpTable: bctr=0x{:08X} entry[{}] target=0x{:08X} points to null/padding "
          "(0x{:08X})",
          bctr_addr, i, target, *target_insn);
      jt.targets.push_back(0);
      continue;
    }

    jt.targets.push_back(target);
    if (target > table_addr)
      lowest_target = std::min(lowest_target, target);
  }

  if (jt.targets.empty()) {
    REXCG_TRACE(
        "detectJumpTable: bctr=0x{:08X} table=0x{:08X} NO VALID TARGETS (funcStart=0x{:08X} "
        "funcEnd=0x{:08X})",
        bctr_addr, table_addr, func_start, func_end);
    return std::nullopt;
  }

  REXCG_TRACE(
      "detectJumpTable: bctr=0x{:08X} table=0x{:08X} entries={} stop={} type={} funcEnd=0x{:08X}",
      bctr_addr, table_addr, jt.targets.size(), stop_reason, static_cast<int>(table_type),
      func_end);
  return jt;
}

/**
 * A bl is registered as an unresolved branch, and as an external call when its target is outside
 * the function. A conditional bcctr falls through when its condition fails, so the scan follows the
 * fall through and the CTR target gets no label. An unconditional bctr uses a configured switch
 * table first, for a table the compiler emits without an adjacent bounds check, then automatic
 * detection. A table target that is another known function is skipped, with a warning for a
 * configured table. An internal table target past the function end extends it to cover out of line
 * case blocks inside the code region. A linear scan stops at the entry of another known function
 * and adds a tail call to it.
 */
BlockDiscoveryResult DiscoverBlocks(
    DecodedBinary& decoded, const Limits& limits, u32 entry_point,
    const CodeRegion& containing_region, const std::unordered_set<u32>& known_functions,
    u32 pdata_size, const std::unordered_map<u32, JumpTable>* manual_switch_tables) {
  BlockDiscoveryResult result;
  std::unordered_set<u32> visited;
  std::unordered_set<u32> block_starts;
  std::queue<u32> worklist;

  u32 func_end = (pdata_size > 0) ? (entry_point + pdata_size) : containing_region.end;
  const u32 declared_end = func_end;

  REXCG_TRACE(
      "discoverBlocks: entry=0x{:08X} pdataSize={} funcEnd=0x{:08X} region=[0x{:08X}-0x{:08X}]",
      entry_point, pdata_size, func_end, containing_region.start, containing_region.end);

  auto is_within_function = [&](u32 addr) -> bool {
    return addr >= entry_point && addr < func_end;
  };

  worklist.push(entry_point);
  block_starts.insert(entry_point);

  while (!worklist.empty()) {
    u32 block_start = worklist.front();
    worklist.pop();

    if (visited.contains(block_start))
      continue;
    if (!is_within_function(block_start))
      continue;

    u32 addr = block_start;
    Block block;
    block.base = block_start;
    block.size = 0;

    const bool past_declared_end = block_start >= declared_end;

    while (is_within_function(addr) ||
           (past_declared_end && addr == func_end && addr < containing_region.end)) {
      func_end = std::max(func_end, addr + 4);
      auto* insn = decoded.FindInsn(addr);
      if (!insn) {
        REXCG_TRACE("discoverBlocks: 0x{:08X} no instruction at addr, breaking", entry_point);
        break;
      }

      visited.insert(addr);

      result.instructions.push_back(insn);

      if (IsBranch(*insn)) {
        auto target = GetBranchTarget(*insn);

        auto is_internal_target = [&](u32 t) -> bool {
          if (t < entry_point || t >= func_end) {
            return false;
          }
          if (t != entry_point && known_functions.contains(t)) {
            return false;
          }
          return true;
        };

        if (IsCall(*insn)) {
          if (target) {
            result.unresolved_jumps.push_back({addr, *target, true, false});

            if (!is_internal_target(*target)) {
              result.external_calls.push_back(*target);
            }
          }
        } else if (IsReturn(*insn)) {
          block.size = addr - block_start + 4;
          break;
        } else if (insn->opcode == rex::codegen::detail::Opcode::bcctr && IsConditional(*insn)) {
          u32 fallthrough = addr + 4;
          if (is_internal_target(fallthrough)) {
            result.labels.insert(fallthrough);
            if (!visited.contains(fallthrough) && !block_starts.contains(fallthrough)) {
              block_starts.insert(fallthrough);
              worklist.push(fallthrough);
            }
          }
        } else if (insn->opcode == rex::codegen::detail::Opcode::bcctr) {
          REXCG_TRACE("discoverBlocks: bctr at 0x{:08X} in func 0x{:08X}, funcEnd=0x{:08X}", addr,
                      entry_point, func_end);
          std::optional<JumpTable> jt;
          bool jt_is_manual = false;
          if (manual_switch_tables) {
            auto manual_it = manual_switch_tables->find(addr);
            if (manual_it != manual_switch_tables->end()) {
              jt = manual_it->second;
              jt_is_manual = true;
              REXCG_TRACE(
                  "discoverBlocks: using manual jump table at bctr 0x{:08X} with {} targets", addr,
                  jt->targets.size());
            }
          }
          if (!jt) {
            jt = DetectJumpTable(decoded, limits, addr, containing_region, entry_point, func_end,
                                 known_functions);
          }
          if (jt) {
            REXCG_TRACE("discoverBlocks: detected jump table at bctr 0x{:08X} with {} targets",
                        addr, jt->targets.size());
            result.jump_tables.push_back(*jt);
            for (u32 t : jt->targets) {
              if (t == 0)
                continue;

              if (t != entry_point && known_functions.contains(t)) {
                if (jt_is_manual) {
                  REXCG_WARN(
                      "discoverBlocks: manual jump table at bctr 0x{:08X} has target 0x{:08X} "
                      "that is registered as a known function entry; dropping it",
                      addr, t);
                } else {
                  REXCG_TRACE(
                      "discoverBlocks: detected jump table at bctr 0x{:08X} has target "
                      "0x{:08X} that is a known function entry; dropping it",
                      addr, t);
                }
                continue;
              }

              if (t >= func_end && t < containing_region.end) {
                func_end = t + 4;
              }
              result.labels.insert(t);
              if (!visited.contains(t) && !block_starts.contains(t)) {
                block_starts.insert(t);
                worklist.push(t);
              }
            }
          }
          block.size = addr - block_start + 4;
          break;
        } else if (IsConditional(*insn)) {
          if (target && is_internal_target(*target)) {
            result.labels.insert(*target);
            if (!visited.contains(*target) && !block_starts.contains(*target)) {
              block_starts.insert(*target);
              worklist.push(*target);
            }
          } else if (target) {
            result.unresolved_jumps.push_back({addr, *target, false, true});
          }
          // The fall through needs a label too.
          u32 fallthrough = addr + 4;
          if (is_internal_target(fallthrough)) {
            result.labels.insert(fallthrough);
            if (!visited.contains(fallthrough) && !block_starts.contains(fallthrough)) {
              block_starts.insert(fallthrough);
              worklist.push(fallthrough);
            }
          }
        } else {
          if (target) {
            if (is_internal_target(*target)) {
              result.labels.insert(*target);
              if (!visited.contains(*target) && !block_starts.contains(*target)) {
                block_starts.insert(*target);
                worklist.push(*target);
              }
            } else {
              result.tail_calls.push_back(*target);
              result.unresolved_jumps.push_back({addr, *target, false, false});
            }
          }
          block.size = addr - block_start + 4;
          break;
        }
      }

      if (IsBlockTerminator(*insn, containing_region, known_functions)) {
        REXCG_TRACE("discoverBlocks: 0x{:08X} block terminator at 0x{:08X}", entry_point, addr);
        block.size = addr - block_start + 4;
        break;
      }

      addr += 4;
      if (addr != entry_point && known_functions.contains(addr)) {
        block.size = addr - block_start;
        result.fall_throughs.insert(addr);
        result.tail_calls.push_back(addr);
        result.unresolved_jumps.push_back({addr, addr, false, false});
        break;
      }
    }

    if (block.size == 0 && !is_within_function(addr)) {
      REXCG_TRACE("discoverBlocks: 0x{:08X} addr 0x{:08X} outside function (funcEnd=0x{:08X})",
                  entry_point, addr, func_end);
    }

    if (block.size == 0) {
      block.size = addr - block_start;
    }

    if (block.size > 0) {
      result.blocks.push_back(block);
    }
  }

  std::sort(result.blocks.begin(), result.blocks.end(),
            [](const Block& a, const Block& b) { return a.base < b.base; });

  std::sort(result.instructions.begin(), result.instructions.end(),
            [](auto* a, auto* b) { return a->address < b->address; });
  result.instructions.erase(std::unique(result.instructions.begin(), result.instructions.end()),
                            result.instructions.end());

  REXCG_TRACE("discoverBlocks: entry=0x{:08X} blocks={} instructions={} labels={}", entry_point,
              result.blocks.size(), result.instructions.size(), result.labels.size());

  return result;
}

std::optional<u32> FindReturnCut(const BlockDiscoveryResult& result, u32 entry_point) {
  struct Edge {
    u32 site;
    u32 target;
  };
  std::vector<Edge> guards;
  std::vector<Edge> branches;
  for (const Instruction* insn : result.instructions) {
    if (!insn->branch_target || insn->IsCall())
      continue;
    branches.push_back({insn->address, *insn->branch_target});
    if (insn->IsConditional() && result.labels.contains(*insn->branch_target))
      guards.push_back({insn->address, *insn->branch_target});
  }
  for (const JumpTable& table : result.jump_tables) {
    for (u32 target : table.targets) {
      if (target == 0)
        continue;
      branches.push_back({table.bctr_address, target});
      if (result.labels.contains(target))
        guards.push_back({table.bctr_address, target});
    }
  }

  for (const Instruction* insn : result.instructions) {
    const u32 at = insn->address;
    if (!insn->IsReturn() || at == result.instructions.back()->address)
      continue;
    const bool guarded = std::ranges::any_of(
        guards, [&](const Edge& edge) { return edge.site <= at && edge.target > at; });
    const bool closed = std::ranges::none_of(branches, [&](const Edge& edge) {
      return edge.site > at && edge.target > entry_point && edge.target <= at;
    });
    if (!guarded && closed)
      return at + 4;
  }
  return std::nullopt;
}

}  // namespace rex::codegen
