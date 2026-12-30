// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Drivers that need the discards of a fragment program joined into one at its end: Direct NVN's
// recompiler moves only those that hold nothing else (see demote_reorder.cpp for the other one).

#include <algorithm>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "tests/video_core/vtx_hand_written.h"

namespace {
using namespace VtxHandWritten;
using Type = IR::AbstractSyntaxNode::Type;

// The order of the program's selections, loops, discards and samples
std::vector<int> Order(const IR::Program& program) {
    std::vector<int> order;
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        if (node.type != Type::Block) {
            order.push_back(static_cast<int>(node.type));
            continue;
        }
        for (const IR::Inst& inst : *node.data.block) {
            const IR::Opcode op = inst.GetOpcode();
            if (op == IR::Opcode::DemoteToHelperInvocation) {
                order.push_back(100);
            } else if (op == IR::Opcode::ImageSampleExplicitLod) {
                order.push_back(101);
            }
        }
    }
    return order;
}
} // Anonymous namespace

// R4 is c2[0], and P0 whether it isn't 3.

TEST_CASE("Direct NVN joins a discard alone in its selection at the end",
          "[vtx][shader][demote_reorder]") {
    const std::vector<Instruction> code{
        Ldc(4, RZ, 0), Compare(0, NotEqual, 4, 3), Kil(0), Ldc(9, RZ, 0x100), Sample(0, 9), Exit};
    const std::vector<int> order =
        Order(Translated{code, VtxShader::Stage::Fragment, true}.program);
    const auto demote = std::ranges::find(order, 100);
    REQUIRE(demote != order.end());
    CHECK(std::ranges::find(order, 101) < demote);
}

TEST_CASE("Direct NVN leaves a discard with code beside it", "[vtx][shader][demote_reorder]") {
    const std::vector<Instruction> code = GENERATE(
        // if (p) { discard; h = c2[r * 8 + 0x100]; } sample(h);
        std::vector<Instruction>{Ldc(4, RZ, 0), Compare(0, NotEqual, 4, 3), Mov(9, 0), Mul(8, 4, 8),
                                 Bra(4, 7, 0 + Not), Kil(), Ldc(9, 8, 0x100), Sample(0, 9), Exit},
        // if (p) { h = c2[r * 8 + 0x100]; discard; } sample(h);
        std::vector<Instruction>{Ldc(4, RZ, 0), Compare(0, NotEqual, 4, 3), Mov(9, 0), Mul(8, 4, 8),
                                 Bra(4, 7, 0 + Not), Ldc(9, 8, 0x100), Kil(), Sample(0, 9), Exit},
        // for (i = 0; i < 3; ++i) { if (i == r) { discard; } } sample(h);
        std::vector<Instruction>{Ldc(4, RZ, 0), Mov(12, 0), Compare(0, Equal, 12, 3), Kil(0),
                                 Add(12, 12, 1), Compare(1, LessThan, 12, 5), Bra(6, 2, 1),
                                 Ldc(9, RZ, 0x100), Sample(0, 9), Exit});
    const std::vector<int> order = Order(Translated{code, VtxShader::Stage::Fragment}.program);
    CHECK(std::ranges::count(order, 100) == 1);
    CHECK(Order(Translated{code, VtxShader::Stage::Fragment, true}.program) == order);
}

TEST_CASE("Direct NVN leaves a discard with a return that isn't reached",
          "[vtx][shader][demote_reorder]") {
    // f never returns: it jumps through a table to itself.
    constexpr Instruction clamp{{0x7817U | 10U << 16 | 4U << 24, 1, 0x03800000, Sched}};
    constexpr Instruction jump{{0x7949U | 10U << 24, 0xffffffc0, 0x0383ffff, Sched}};
    // if (p) { discard; } f(); return;
    const auto last = Call(3, 6, 9);
    // if (p) { discard; } if (x != 5) { f(); return; } return;
    const auto inside = Call(5, 9, 9);
    const std::vector<Instruction> code =
        GENERATE_COPY(std::vector<Instruction>{Ldc(4, RZ, 0), Compare(0, NotEqual, 4, 3), Kil(0),
                                               last[0], last[1], Exit, clamp, Mul(10, 10, 4),
                                               Ldc(10, 10, 0x40), jump, Bra(10, 10)},
                      std::vector<Instruction>{
                          Ldc(4, RZ, 0), Compare(0, NotEqual, 4, 3), Kil(0),
                          Compare(1, NotEqual, 4, 5), Bra(4, 8, 1 + Not), inside[0], inside[1],
                          Exit, Exit, clamp, Mul(10, 10, 4), Ldc(10, 10, 0x40), jump, Bra(13, 13)});
    const std::vector<int> order = Order(Translated{code, VtxShader::Stage::Fragment}.program);
    CHECK(std::ranges::count(order, 100) == 1);
    CHECK(Order(Translated{code, VtxShader::Stage::Fragment, true}.program) == order);
}
