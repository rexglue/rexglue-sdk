/**
 * @file        tests/unit/codegen/function_scanner_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "codegen/codegen_context.h"
#include "codegen/config.h"
#include "codegen/function_scanner.h"
#include "codegen/module_stub.h"
#include <rex/memory/endian.h>

#include "codegen/decoded_binary.h"

using namespace rex::codegen;
using rex::u32;
using rex::u8;

namespace {

constexpr u32 kBase = 0x82000000;
constexpr u32 kNop = 0x60000000;
constexpr u32 kBlr = 0x4E800020;

struct ScannerFixture {
  std::vector<u8> data;
  StubModule module;
  std::unique_ptr<CodegenContext> ctx;

  explicit ScannerFixture(const std::vector<u32>& words) {
    for (u32 word : words) {
      data.resize(data.size() + 4);
      rex::memory::store<be_u32>(data.data() + data.size() - 4, word);
    }
    module.Load(kBase, data.data(), data.size());
    RecompilerConfig config;
    config.project_name = "testproj";
    ctx = std::make_unique<CodegenContext>(
        CodegenContext::Create(BinaryView::FromModule(module), std::move(config)));
    ctx->InitDecoded();
  }

  BlockDiscoveryResult Discover(const std::unordered_set<u32>& known_functions) const {
    const CodeRegion* region = ctx->GetDecoded().FindRegionContaining(kBase);
    REQUIRE(region != nullptr);
    return DiscoverBlocks(ctx->GetDecoded(), ctx->GetLimits(), kBase, *region, known_functions);
  }
};

}  // namespace

REX_TEST_CASE("Block discovery does not run into the next function", "[codegen][scanner]") {
  ScannerFixture fixture({kNop, kNop, kNop, kNop, kBlr});
  const BlockDiscoveryResult result = fixture.Discover({kBase, kBase + 8});
  REQUIRE(result.blocks.size() == 1);
  CHECK(result.blocks[0].base == kBase);
  CHECK(result.blocks[0].size == 8);
  CHECK(result.instructions.size() == 2);
}

REX_TEST_CASE("Block discovery continues through addresses that are not function entries",
              "[codegen][scanner]") {
  ScannerFixture fixture({kNop, kNop, kNop, kNop, kBlr});
  const BlockDiscoveryResult result = fixture.Discover({kBase});
  REQUIRE(result.blocks.size() == 1);
  CHECK(result.blocks[0].size == 20);
  CHECK(result.instructions.size() == 5);
}

REX_TEST_CASE("A function that runs into the next function ends with a tail call to it",
              "[codegen][scanner]") {
  ScannerFixture fixture({kNop, kNop, kBlr});
  auto& graph = fixture.ctx->graph;
  FunctionNode* first = graph.AddFunction(kBase, 8, FunctionAuthority::kDiscovered, true);
  FunctionNode* second = graph.AddFunction(kBase + 8, 4, FunctionAuthority::kDiscovered, true);
  REQUIRE(first != nullptr);
  REQUIRE(second != nullptr);

  BlockDiscoveryResult result = fixture.Discover({kBase, kBase + 8});
  for (const auto& branch : result.unresolved_jumps) {
    graph.AddUnresolvedJumpToFunction(kBase, branch.site, branch.target, branch.is_call,
                                      branch.is_conditional);
  }
  first->Discover(std::move(result.blocks), std::move(result.instructions),
                  std::move(result.labels));
  first->SetFallThroughs(std::move(result.fall_throughs));
  first->Seal();

  const EmitContext emit{fixture.ctx->GetBinary(), fixture.ctx->GetConfig(), graph,
                         fixture.ctx->GetLimits(), 0};
  const std::string code = first->EmitCpp(emit);
  const size_t call = code.find("sub_82000008(ctx, base);");
  REQUIRE(call != std::string::npos);
  CHECK(code.find("return;", call) != std::string::npos);
}

REX_TEST_CASE("A conditional branch to another function keeps its condition",
              "[codegen][scanner]") {
  constexpr u32 kBranchEqualPlus12 = 0x419A000C;
  ScannerFixture fixture({kBranchEqualPlus12, kNop, kNop, kBranchEqualPlus12, kBlr, kNop, kBlr});
  auto& graph = fixture.ctx->graph;
  FunctionNode* first = graph.AddFunction(kBase, 20, FunctionAuthority::kDiscovered, true);
  FunctionNode* second = graph.AddFunction(kBase + 24, 4, FunctionAuthority::kDiscovered, true);
  REQUIRE(first != nullptr);
  REQUIRE(second != nullptr);

  BlockDiscoveryResult result = fixture.Discover({kBase, kBase + 24});
  for (const auto& branch : result.unresolved_jumps) {
    graph.AddUnresolvedJumpToFunction(kBase, branch.site, branch.target, branch.is_call,
                                      branch.is_conditional);
  }
  first->Discover(std::move(result.blocks), std::move(result.instructions),
                  std::move(result.labels));
  first->SetFallThroughs(std::move(result.fall_throughs));
  first->Seal();

  const EmitContext emit{fixture.ctx->GetBinary(), fixture.ctx->GetConfig(), graph,
                         fixture.ctx->GetLimits(), 0};
  const std::string code = first->EmitCpp(emit);
  size_t calls = 0;
  for (size_t at = code.find("sub_82000018(ctx, base);"); at != std::string::npos;
       at = code.find("sub_82000018(ctx, base);", at + 1)) {
    ++calls;
  }
  CHECK(calls == 1);
  CHECK(code.find("if (") != std::string::npos);
}

REX_TEST_CASE("A function with 2 fall throughs calls both next functions", "[codegen][scanner]") {
  constexpr u32 kBranchEqualPlus16 = 0x419A0010;
  ScannerFixture fixture({kBranchEqualPlus16, kNop, kNop, kBlr, kNop, kNop, kBlr});
  auto& graph = fixture.ctx->graph;
  FunctionNode* first = graph.AddFunction(kBase, 24, FunctionAuthority::kDiscovered, true);
  FunctionNode* inner = graph.AddFunction(kBase + 12, 4, FunctionAuthority::kDiscovered, true);
  FunctionNode* last = graph.AddFunction(kBase + 24, 4, FunctionAuthority::kDiscovered, true);
  REQUIRE(first != nullptr);
  REQUIRE(inner != nullptr);
  REQUIRE(last != nullptr);

  BlockDiscoveryResult result = fixture.Discover({kBase, kBase + 12, kBase + 24});
  CHECK(result.fall_throughs == std::set<u32>{kBase + 12, kBase + 24});
  for (const auto& branch : result.unresolved_jumps) {
    graph.AddUnresolvedJumpToFunction(kBase, branch.site, branch.target, branch.is_call,
                                      branch.is_conditional);
  }
  first->Discover(std::move(result.blocks), std::move(result.instructions),
                  std::move(result.labels));
  first->SetFallThroughs(std::move(result.fall_throughs));
  first->Seal();

  const EmitContext emit{fixture.ctx->GetBinary(), fixture.ctx->GetConfig(), graph,
                         fixture.ctx->GetLimits(), 0};
  const std::string code = first->EmitCpp(emit);
  for (const char* call : {"sub_8200000C(ctx, base);", "sub_82000018(ctx, base);"}) {
    INFO(call);
    const size_t at = code.find(call);
    REQUIRE(at != std::string::npos);
    CHECK(code.find("return;", at) != std::string::npos);
  }
}

REX_TEST_CASE("Reading the decoded binary swaps big endian values of every width",
              "[codegen][scanner]") {
  ScannerFixture fixture({0x01020304, 0x05060708});
  const DecodedBinary& decoded = fixture.ctx->GetDecoded();
  CHECK(decoded.Read<u8>(kBase) == 0x01);
  CHECK(decoded.Read<u16>(kBase) == 0x0102);
  CHECK(decoded.Read<u32>(kBase) == 0x01020304);
  CHECK(decoded.Read<u64>(kBase) == 0x0102030405060708ULL);
  CHECK_FALSE(decoded.Read<u32>(kBase + 8).has_value());
}

namespace {

constexpr u32 kLiR3One = 0x38600001;
constexpr u32 kLiR3Two = 0x38600002;
constexpr u32 kCmplwiCR6R3Zero = 0x2B030000;
constexpr u32 kBeqPlus12 = 0x419A000C;
constexpr u32 kBeqPlus16 = 0x419A0010;
constexpr u32 kBnePlus8 = 0x409A0008;
constexpr u32 kBeqlr = 0x4D820020;
constexpr u32 kBranchForward3 = 0x4800000C;
constexpr u32 kBranchBack5 = 0x4BFFFFEC;
constexpr u32 kSlwiR10R3Two = 0x5460103A;
constexpr u32 kLwzxR10R11R10 = 0x7D4B502E;
constexpr u32 kMtctrR10 = 0x7D4903A6;
constexpr u32 kBctr = 0x4E800420;

}  // namespace

REX_TEST_CASE("A return followed by the target of a conditional branch before it is not a cut",
              "[codegen][scanner]") {
  ScannerFixture fixture({kBeqPlus12, kLiR3One, kBlr, kLiR3Two, kBlr});
  const BlockDiscoveryResult result = fixture.Discover({kBase});
  CHECK_FALSE(FindReturnCut(result, kBase).has_value());
}

REX_TEST_CASE("A conditional branch before the return that goes past it is not a cut",
              "[codegen][scanner]") {
  ScannerFixture fixture({kBeqPlus16, kLiR3One, kBlr, kNop, kLiR3Two, kBlr});
  const BlockDiscoveryResult result = fixture.Discover({kBase});
  CHECK_FALSE(FindReturnCut(result, kBase).has_value());
}

REX_TEST_CASE("A return that only an unconditional branch goes past is a cut",
              "[codegen][scanner]") {
  ScannerFixture fixture(
      {kCmplwiCR6R3Zero, kBnePlus8, kBranchForward3, kLiR3One, kBlr, kLiR3Two, kBlr});
  const BlockDiscoveryResult result = fixture.Discover({kBase});
  const std::optional<u32> cut = FindReturnCut(result, kBase);
  REQUIRE(cut.has_value());
  CHECK(cut == kBase + 20);
}

REX_TEST_CASE("Case bodies that each end in a return after a jump table are not a cut",
              "[codegen][scanner]") {
  constexpr u32 kTable = kBase + 24;
  constexpr u32 kHigh = (kTable + 0x8000) >> 16;
  constexpr u32 kLow = kTable & 0xFFFF;
  ScannerFixture fixture({0x3D600000 | kHigh, 0x396B0000 | kLow, kSlwiR10R3Two, kLwzxR10R11R10,
                          kMtctrR10, kBctr, kBase + 32, kBase + 40, kLiR3One, kBlr, kLiR3Two,
                          kBlr});
  const BlockDiscoveryResult result = fixture.Discover({kBase});
  REQUIRE(result.jump_tables.size() == 1);
  CHECK(result.jump_tables[0].targets.size() == 2);
  CHECK_FALSE(FindReturnCut(result, kBase).has_value());
}

REX_TEST_CASE("A return is not a cut when the code after it branches back into the part before it",
              "[codegen][scanner]") {
  ScannerFixture fixture(
      {kCmplwiCR6R3Zero, kBnePlus8, kBranchForward3, kLiR3One, kBlr, kLiR3Two, kBranchBack5});
  const BlockDiscoveryResult result = fixture.Discover({kBase});
  CHECK_FALSE(FindReturnCut(result, kBase).has_value());
}

REX_TEST_CASE("A conditional return in the middle is not a return", "[codegen][scanner]") {
  ScannerFixture fixture({kCmplwiCR6R3Zero, kBeqlr, kLiR3One, kBlr});
  const BlockDiscoveryResult result = fixture.Discover({kBase});
  CHECK_FALSE(FindReturnCut(result, kBase).has_value());
}

REX_TEST_CASE("A return with nothing after it is not a cut", "[codegen][scanner]") {
  ScannerFixture fixture({kLiR3One, kBlr});
  const BlockDiscoveryResult result = fixture.Discover({kBase});
  CHECK_FALSE(FindReturnCut(result, kBase).has_value());
}

namespace {

constexpr u32 kSlwiR10R3By2 = 0x546A103A;
constexpr u32 kCmplwiCR6R3 = 0x2B030000;
constexpr u32 kCmpwiCR6R3 = 0x2F030000;
constexpr u32 kBgtCR6 = 0x41990000;
constexpr u32 kBleCR6 = 0x40990000;
constexpr u32 kBgeCR6 = 0x40980000;
constexpr u32 kBeqCR6 = 0x419A0000;
constexpr u32 kBranch = 0x48000000;
constexpr u32 kLwzR3R4 = 0x80640000;
constexpr u32 kClrlwiR3R3By30 = 0x546307BE;
constexpr u32 kLbzxR10R11R3 = 0x7D4B18AE;
constexpr u32 kSlwiR10R10By2 = 0x554A103A;
constexpr u32 kAddR9R10R12 = 0x7D2A6214;
constexpr u32 kMtctrR9 = 0x7D2903A6;

constexpr u32 At(u32 index) {
  return kBase + index * 4;
}

constexpr u32 LisR11(u32 address) {
  return 0x3D600000 | ((address + 0x8000) >> 16);
}

constexpr u32 AddiR11(u32 address) {
  return 0x396B0000 | (address & 0xFFFF);
}

constexpr u32 LisR12(u32 address) {
  return 0x3D800000 | ((address + 0x8000) >> 16);
}

constexpr u32 AddiR12(u32 address) {
  return 0x398C0000 | (address & 0xFFFF);
}

size_t CountTableTargets(const std::vector<u32>& words,
                         const std::unordered_set<u32>& known_functions = {kBase}) {
  ScannerFixture fixture(words);
  const BlockDiscoveryResult result = fixture.Discover(known_functions);
  REQUIRE(result.jump_tables.size() == 1);
  CHECK(result.jump_tables[0].index_register == 3);
  return result.jump_tables[0].targets.size();
}

}  // namespace

REX_TEST_CASE("A branch on greater than gives a jump table one entry more than the immediate",
              "[codegen]") {
  CHECK(CountTableTargets({kCmplwiCR6R3 | 1, kBgtCR6 | 48, LisR11(At(8)), AddiR11(At(8)),
                           kSlwiR10R3By2, kLwzxR10R11R10, kMtctrR10, kBctr, At(11), At(13), At(2),
                           kLiR3One, kBlr, kLiR3Two, kBlr}) == 2);
}

REX_TEST_CASE("A move to another special register before the bctr does not hide a jump table",
              "[codegen]") {
  constexpr u32 kMtxerR9 = 0x7D2103A6;
  CHECK(CountTableTargets({LisR11(At(7)), AddiR11(At(7)), kSlwiR10R3By2, kLwzxR10R11R10, kMtctrR10,
                           kMtxerR9, kBctr, At(9), At(11), kLiR3One, kBlr, kLiR3Two, kBlr}) == 2);
}

REX_TEST_CASE("A branch on less than gives a jump table as many entries as the immediate",
              "[codegen]") {
  CHECK(CountTableTargets({kCmplwiCR6R3 | 2, kBgeCR6 | 48, LisR11(At(8)), AddiR11(At(8)),
                           kSlwiR10R3By2, kLwzxR10R11R10, kMtctrR10, kBctr, At(11), At(13), At(2),
                           kLiR3One, kBlr, kLiR3Two, kBlr}) == 2);
}

REX_TEST_CASE("A branch over the branch to the default case bounds a jump table", "[codegen]") {
  CHECK(CountTableTargets({kCmplwiCR6R3 | 1, kBleCR6 | 8, kBranch | 48, LisR11(At(9)),
                           AddiR11(At(9)), kSlwiR10R3By2, kLwzxR10R11R10, kMtctrR10, kBctr, At(12),
                           At(14), At(3), kLiR3One, kBlr, kLiR3Two, kBlr}) == 2);
}

REX_TEST_CASE("A compare bound above the jump table entry limit is not cut to the limit",
              "[codegen]") {
  constexpr u32 kEntries = 600;
  std::vector<u32> words{kCmplwiCR6R3 | (kEntries - 1),
                         kBgtCR6 | (kEntries + 7) * 4,
                         LisR11(At(8)),
                         AddiR11(At(8)),
                         kSlwiR10R3By2,
                         kLwzxR10R11R10,
                         kMtctrR10,
                         kBctr};
  words.resize(8 + kEntries, At(8 + kEntries));
  words.push_back(kLiR3One);
  words.push_back(kBlr);
  CHECK(CountTableTargets(words) == kEntries);
}

REX_TEST_CASE("A repeat of the index register write after the bounds branch keeps the bound",
              "[codegen]") {
  constexpr u32 kAddiR3R4MinusOne = 0x3864FFFF;
  for (const u32 write : {kLwzR3R4, kAddiR3R4MinusOne}) {
    CHECK(CountTableTargets({write, kCmplwiCR6R3 | 1, kBgtCR6 | 52, write, LisR11(At(10)),
                             AddiR11(At(10)), kSlwiR10R3By2, kLwzxR10R11R10, kMtctrR10, kBctr,
                             At(13), At(15), At(4), kLiR3One, kBlr, kLiR3Two, kBlr}) == 2);
  }
}

REX_TEST_CASE("A rotate of the index register by 0 after the bounds branch keeps the bound",
              "[codegen]") {
  constexpr u32 kRotlwiR3R3By0 = 0x5463003E;
  CHECK(CountTableTargets({kCmplwiCR6R3 | 1, kBgtCR6 | 52, kRotlwiR3R3By0, LisR11(At(9)),
                           AddiR11(At(9)), kSlwiR10R3By2, kLwzxR10R11R10, kMtctrR10, kBctr, At(12),
                           At(14), At(2), kLiR3One, kBlr, kLiR3Two, kBlr}) == 2);
}

REX_TEST_CASE("An instruction between the repeated writes decides if the bound is kept",
              "[codegen]") {
  constexpr u32 kLiR5One = 0x38A00001;
  constexpr u32 kStwR5R4 = 0x90A40000;
  constexpr u32 kLiR4One = 0x38800001;
  const auto count_with = [](u32 between) {
    return CountTableTargets({kLwzR3R4, between, kCmplwiCR6R3 | 1, kBgtCR6 | 52, kLwzR3R4,
                              LisR11(At(11)), AddiR11(At(11)), kSlwiR10R3By2, kLwzxR10R11R10,
                              kMtctrR10, kBctr, At(14), At(16), At(5), kLiR3One, kBlr, kLiR3Two,
                              kBlr});
  };
  CHECK(count_with(kLiR5One) == 2);
  CHECK(count_with(kStwR5R4) == 3);
  CHECK(count_with(kLiR4One) == 3);
}

REX_TEST_CASE("A repeated write that reads the index register does not keep the bound",
              "[codegen]") {
  constexpr u32 kAddiR3R3MinusOne = 0x3863FFFF;
  CHECK(
      CountTableTargets({kAddiR3R3MinusOne, kCmplwiCR6R3 | 1, kBgtCR6 | 52, kAddiR3R3MinusOne,
                         LisR11(At(10)), AddiR11(At(10)), kSlwiR10R3By2, kLwzxR10R11R10, kMtctrR10,
                         kBctr, At(13), At(15), At(4), kLiR3One, kBlr, kLiR3Two, kBlr}) == 3);
}

REX_TEST_CASE("A mask of the index register bounds a jump table", "[codegen]") {
  CHECK(CountTableTargets({kClrlwiR3R3By30, LisR11(At(7)), AddiR11(At(7)), kSlwiR10R3By2,
                           kLwzxR10R11R10, kMtctrR10, kBctr, At(12), At(14), At(12), At(14), At(1),
                           kLiR3One, kBlr, kLiR3Two, kBlr}) == 4);
}

REX_TEST_CASE("The index register of a jump table is not traced past a write to it", "[codegen]") {
  constexpr u32 kSlwiR3R4By2 = 0x5483103A;
  constexpr u32 kOriR3R5One = 0x60A30001;
  CHECK(CountTableTargets({kSlwiR3R4By2, kOriR3R5One, LisR11(At(8)), AddiR11(At(8)), kSlwiR10R3By2,
                           kLwzxR10R11R10, kMtctrR10, kBctr, At(10), At(12), kLiR3One, kBlr,
                           kLiR3Two, kBlr}) == 2);
}

REX_TEST_CASE("A compare used by an equality branch does not bound a jump table", "[codegen]") {
  CHECK(CountTableTargets({kCmplwiCR6R3, kBeqCR6 | 56, LisR11(At(8)), AddiR11(At(8)), kSlwiR10R3By2,
                           kLwzxR10R11R10, kMtctrR10, kBctr, At(11), At(13), At(15), kLiR3One, kBlr,
                           kLiR3Two, kBlr, kLiR3One, kBlr}) == 3);
}

REX_TEST_CASE("A compare on a register reloaded before the dispatch does not bound a jump table",
              "[codegen]") {
  CHECK(CountTableTargets({kCmplwiCR6R3, kBgtCR6 | 60, kLwzR3R4, LisR11(At(9)), AddiR11(At(9)),
                           kSlwiR10R3By2, kLwzxR10R11R10, kMtctrR10, kBctr, At(12), At(14), At(16),
                           kLiR3One, kBlr, kLiR3Two, kBlr, kLiR3One, kBlr}) == 3);
}

REX_TEST_CASE("A signed compare does not bound a jump table", "[codegen]") {
  CHECK(CountTableTargets({kCmpwiCR6R3 | 1, kBgeCR6 | 56, LisR11(At(8)), AddiR11(At(8)),
                           kSlwiR10R3By2, kLwzxR10R11R10, kMtctrR10, kBctr, At(11), At(13), At(15),
                           kLiR3One, kBlr, kLiR3Two, kBlr, kLiR3One, kBlr}) == 3);
}

REX_TEST_CASE("A computed jump table with no bounds check ends at its lowest target", "[codegen]") {
  std::vector<u32> words{LisR11(At(9)),  AddiR11(At(9)),
                         kLbzxR10R11R3,  kSlwiR10R10By2,
                         LisR12(At(10)), AddiR12(At(10)),
                         kAddR9R10R12,   kMtctrR9,
                         kBctr,          0x00020400,
                         kLiR3One,       kBlr,
                         kLiR3Two,       kBlr,
                         kLiR3One,       kBlr};
  words.resize(80, kNop);
  CHECK(CountTableTargets(words) == 4);
}

REX_TEST_CASE("A jump table with no bounds check ends at the next function", "[codegen]") {
  CHECK(CountTableTargets(
            {kBranch | 20, kLiR3One, kBlr, kLiR3Two, kBlr, LisR11(At(11)), AddiR11(At(11)),
             kSlwiR10R3By2, kLwzxR10R11R10, kMtctrR10, kBctr, At(1), At(3), At(1), kBlr},
            {kBase, At(13)}) == 2);
}

REX_TEST_CASE("A shifted halfword jump table is read two bytes per entry", "[codegen]") {
  constexpr u32 kSlwiR0R3By1 = 0x5460083C;
  constexpr u32 kLhzxR10R11R0 = 0x7D4B022E;
  ScannerFixture fixture({kSlwiR0R3By1, LisR11(At(10)), AddiR11(At(10)), kLhzxR10R11R0,
                          kSlwiR10R10By2, LisR12(At(11)), AddiR12(At(11)), kAddR9R10R12, kMtctrR9,
                          kBctr, 0x00000002, kLiR3One, kBlr, kLiR3Two, kBlr});
  const BlockDiscoveryResult result = fixture.Discover({kBase});
  REQUIRE(result.jump_tables.size() == 1);
  CHECK(result.jump_tables[0].targets == std::vector<u32>{At(11), At(13)});
}
