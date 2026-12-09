/**
 * @file        tests/unit/gpu/dxbc_pwl_gamma_test.cpp
 * @brief       The DXBC gamma byte decode, run on the CPU against the CPU reference.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <bit>
#include <cmath>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"

namespace {

using rex::f32;
using rex::u32;
namespace dxbc = rex::gpu::dxbc;
using Opcode = dxbc::Opcode;

/** Runs the temp register ALU and if/else code the gamma helpers emit, one thread. */
class TempMachine {
 public:
  std::array<std::array<u32, 4>, 8> r{};

  void Run(const std::vector<u32>& code) {
    std::vector<size_t> offsets;
    for (size_t offset = 0; offset < code.size(); offset += (code[offset] >> 24) & 0x7F) {
      REQUIRE(((code[offset] >> 24) & 0x7F) != 0);
      offsets.push_back(offset);
    }
    for (size_t i = 0; i < offsets.size(); ++i) {
      size_t pos = offsets[i];
      u32 token = code[pos++];
      auto opcode = static_cast<Opcode>(token & 0x7FF);
      bool saturate = (token >> 13) & 1;
      REQUIRE(!(token >> 31));
      switch (opcode) {
        case Opcode::kIf: {
          bool nonzero = (token >> 18) & 1;
          if ((ReadSrc(code, pos, 0) != 0) != nonzero) {
            i = SkipBlock(code, offsets, i, true);
          }
        } break;
        case Opcode::kElse:
          i = SkipBlock(code, offsets, i, false);
          break;
        case Opcode::kEndIf:
          break;
        default: {
          u32 dest_token = code[pos++];
          REQUIRE(((dest_token >> 12) & 0xFF) == 0);
          REQUIRE(((dest_token >> 2) & 3) == 0);
          u32 mask = (dest_token >> 4) & 0xF;
          u32 dest = code[pos++];
          REQUIRE(dest < r.size());
          size_t sources = pos;
          for (u32 c = 0; c < 4; ++c) {
            if (!(mask & (1 << c))) {
              continue;
            }
            pos = sources;
            u32 result = Execute(opcode, code, pos, c);
            if (saturate) {
              f32 value = std::bit_cast<f32>(result);
              value = value > 0.0f ? (value < 1.0f ? value : 1.0f) : 0.0f;
              result = std::bit_cast<u32>(value);
            }
            pending_[c] = result;
          }
          for (u32 c = 0; c < 4; ++c) {
            if (mask & (1 << c)) {
              r[dest][c] = pending_[c];
            }
          }
        } break;
      }
    }
  }

 private:
  std::array<u32, 4> pending_{};

  u32 ReadSrc(const std::vector<u32>& code, size_t& pos, u32 component) const {
    u32 token = code[pos++];
    REQUIRE(!(token >> 31));
    u32 type = (token >> 12) & 0xFF;
    u32 count = token & 3;
    if (type == 4) {
      u32 value = code[pos + (count == 2 ? component : 0)];
      pos += count == 2 ? 4 : 1;
      return value;
    }
    REQUIRE(type == 0);
    u32 index = code[pos++];
    REQUIRE(index < r.size());
    u32 selection = (token >> 2) & 3;
    u32 select = selection == 2 ? (token >> 4) & 3 : (token >> (4 + component * 2)) & 3;
    return r[index][select];
  }

  f32 ReadF(const std::vector<u32>& code, size_t& pos, u32 component) const {
    return std::bit_cast<f32>(ReadSrc(code, pos, component));
  }

  u32 Execute(Opcode opcode, const std::vector<u32>& code, size_t& pos, u32 c) const {
    switch (opcode) {
      case Opcode::kUGE: {
        u32 a = ReadSrc(code, pos, c);
        return a >= ReadSrc(code, pos, c) ? UINT32_MAX : 0;
      }
      case Opcode::kMovC: {
        u32 test = ReadSrc(code, pos, c);
        u32 nonzero = ReadSrc(code, pos, c);
        u32 zero = ReadSrc(code, pos, c);
        return test ? nonzero : zero;
      }
      case Opcode::kUToF:
        return std::bit_cast<u32>(static_cast<f32>(ReadSrc(code, pos, c)));
      case Opcode::kMAd: {
        f32 a = ReadF(code, pos, c);
        f32 b = ReadF(code, pos, c);
        f32 product = a * b;
        return std::bit_cast<u32>(product + ReadF(code, pos, c));
      }
      case Opcode::kMul: {
        f32 a = ReadF(code, pos, c);
        return std::bit_cast<u32>(a * ReadF(code, pos, c));
      }
      case Opcode::kAdd: {
        f32 a = ReadF(code, pos, c);
        return std::bit_cast<u32>(a + ReadF(code, pos, c));
      }
      case Opcode::kRoundZ:
        return std::bit_cast<u32>(std::trunc(ReadF(code, pos, c)));
      default:
        FAIL("unexpected opcode " << static_cast<u32>(opcode));
        return 0;
    }
  }

  /** From an if or else, the index of the instruction before where execution continues. */
  static size_t SkipBlock(const std::vector<u32>& code, const std::vector<size_t>& offsets,
                          size_t i, bool stop_at_else) {
    u32 depth = 0;
    for (++i; i < offsets.size(); ++i) {
      auto opcode = static_cast<Opcode>(code[offsets[i]] & 0x7FF);
      if (opcode == Opcode::kIf) {
        ++depth;
      } else if (opcode == Opcode::kEndIf) {
        if (!depth) {
          return i;
        }
        --depth;
      } else if (opcode == Opcode::kElse && !depth && stop_at_else) {
        return i;
      }
    }
    FAIL("unterminated if");
    return i;
  }
};

}  // namespace

TEST_CASE("DXBC gamma byte decode matches the CPU round trip value for every byte",
          "[gpu][gamma][dxbc]") {
  for (u32 byte = 0; byte <= 0xFF; ++byte) {
    INFO("byte " << byte);
    std::vector<u32> code;
    dxbc::Statistics stat{};
    dxbc::Assembler a(code, stat);
    // In place, the way the transfer shaders call it.
    rex::gpu::DXBCShaderTranslator::PWLGammaByteToRoundTripLinear(a, 1, 2, 1, 2, 0, 0, 0, 1);
    TempMachine machine;
    machine.r[1][2] = byte;
    machine.Run(code);
    CHECK(std::bit_cast<f32>(machine.r[1][2]) == rex::xenos::PWLGammaByteToRoundTripLinear(byte));
  }
}

TEST_CASE("DXBC gamma byte decode keeps the source when the target differs", "[gpu][gamma][dxbc]") {
  std::vector<u32> code;
  dxbc::Statistics stat{};
  dxbc::Assembler a(code, stat);
  rex::gpu::DXBCShaderTranslator::PWLGammaByteToRoundTripLinear(a, 2, 3, 1, 0, 3, 1, 4, 2);
  TempMachine machine;
  machine.r[1][0] = 0xC0;
  machine.r[2][0] = 0x12345678;
  machine.Run(code);
  CHECK(machine.r[1][0] == 0xC0);
  CHECK(machine.r[2][0] == 0x12345678);
  CHECK(std::bit_cast<f32>(machine.r[2][3]) == rex::xenos::PWLGammaByteToRoundTripLinear(0xC0));
}
