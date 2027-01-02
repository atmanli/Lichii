// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A bindless handle read from a table on some of the paths to the texture instruction, in Direct
// NVN's recompiler (see texture_index_paths.cpp for the other one). Each program is translated,
// checked, and run on a small interpreter that records the element every sample or store takes.

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "shader_recompiler/vtx/backend/spirv/emit_spirv.h"
#include "tests/video_core/vtx_hand_written.h"

namespace {
using namespace VtxHandWritten;

// SUST.P 2D of zeros at (R4, R5) of the image a register names
constexpr Instruction Store(u32 handle) {
    return {{0x799cU | 4U << 24, RZ | 3U << 29, handle | 0xfU << 8 | 1U << 20, Sched}};
}

// EDEN_TEXTURE_INDEX_TEST_OUTPUT=<dir>: write the modules for spirv-val.
void Emit(IR::Program& program, std::string_view name) {
    VtxShader::Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.unified_descriptor_binding = true;
    VtxShader::Backend::Bindings bindings{};
    std::vector<u32> code;
    const auto error =
        VtxShader::Backend::SPIRV::TryEmitSPIRV(profile, {}, program, bindings, code);
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error);
    CHECK_FALSE(code.empty());
    const char* const directory{std::getenv("EDEN_TEXTURE_INDEX_TEST_OUTPUT")};
    if (!directory) {
        return;
    }
    std::filesystem::create_directories(directory);
    std::ofstream file{std::filesystem::path{directory} / ("vtx_" + std::string{name} + ".spv"),
                       std::ios::binary};
    file.write(reinterpret_cast<const char*>(code.data()),
               static_cast<std::streamsize>(code.size() * sizeof(u32)));
    REQUIRE(file.good());
}

// The same program with its handles, from R20 on, read by 64-bit loads
std::vector<Instruction> Wide(std::vector<Instruction> code) {
    for (Instruction& instruction : code) {
        if ((instruction.words[0] & 0xfff) == 0xb82 && (instruction.words[0] >> 16 & 0xff) >= 20) {
            instruction.words[2] ^= 0x800 ^ 0xa00;
        }
    }
    return code;
}

// Whether a path from the entry reaches to without going through avoided.
bool Reaches(const IR::Program& program, const IR::Block* to, const IR::Block* avoided) {
    std::vector<const IR::Block*> pending{program.blocks.front()};
    std::unordered_set<const IR::Block*> seen{avoided};
    while (!pending.empty()) {
        const IR::Block* const block = pending.back();
        pending.pop_back();
        if (!seen.insert(block).second) {
            continue;
        }
        if (block == to) {
            return true;
        }
        for (const IR::Block* const next : block->ImmSuccessors()) {
            pending.push_back(next);
        }
    }
    return false;
}

// The operands whose definition some path to the instruction (for a Phi, to the end of the block
// the operand comes from) doesn't run.
int UndominatedOperands(const IR::Program& program) {
    std::unordered_map<const IR::Inst*, const IR::Block*> blocks;
    for (const IR::Block* const block : program.blocks) {
        for (const IR::Inst& inst : *block) {
            blocks.emplace(&inst, block);
        }
    }
    int count = 0;
    for (const IR::Block* const block : program.blocks) {
        std::unordered_set<const IR::Inst*> here;
        for (const IR::Inst& inst : *block) {
            const bool phi = inst.GetOpcode() == IR::Opcode::Phi;
            for (std::size_t arg = 0; arg < inst.NumArgs(); ++arg) {
                if (inst.Arg(arg).IsEmpty() || inst.Arg(arg).IsImmediate()) {
                    continue;
                }
                const IR::Inst* const def = inst.Arg(arg).InstRecursive();
                const IR::Block* const use = phi ? inst.PhiBlock(arg) : block;
                const IR::Block* const from = blocks.at(def);
                count += from == use ? !phi && !here.contains(def) : Reaches(program, use, from);
            }
            here.insert(&inst);
        }
    }
    return count;
}

// Runs a program for one local invocation and returns the elements its samples take.
std::vector<u32> Run(const IR::Program& program, u32 local_x) {
    constexpr u32 Garbage = 0xDEAD0000;
    std::unordered_map<const IR::Inst*, u32> values;
    std::vector<u32> elements;
    const IR::Block* previous = nullptr;
    const IR::Block* block = program.blocks.front();
    for (int steps = 0; block != nullptr; ++steps) {
        REQUIRE(steps < 1000);
        std::optional<bool> condition;
        // The Phis of a block read their operands together.
        std::vector<std::pair<const IR::Inst*, u32>> phis;
        for (const IR::Inst& inst : *block) {
            const auto read = [&values](const IR::Value& value) -> u32 {
                const IR::Value resolved = value.Resolve();
                if (resolved.IsEmpty()) {
                    return 0;
                }
                if (resolved.IsImmediate()) {
                    return resolved.Type() == IR::Type::U1    ? u32{resolved.U1()}
                           : resolved.Type() == IR::Type::U32 ? resolved.U32()
                                                              : 0;
                }
                const auto it = values.find(resolved.InstRecursive());
                REQUIRE(it != values.end());
                return it->second;
            };
            const auto arg = [&](std::size_t index) { return read(inst.Arg(index)); };
            if (inst.GetOpcode() == IR::Opcode::Phi) {
                for (std::size_t index = 0; index < inst.NumArgs(); ++index) {
                    if (inst.PhiBlock(index) == previous) {
                        phis.emplace_back(&inst, arg(index));
                    }
                }
                continue;
            }
            for (const auto& [phi, value] : phis) {
                values[phi] = value;
            }
            phis.clear();
            u32& result = values[&inst];
            switch (inst.GetOpcode()) {
            case IR::Opcode::ConditionRef:
                condition = arg(0) != 0;
                [[fallthrough]];
            case IR::Opcode::Identity:
            case IR::Opcode::BitCastU32F32:
            case IR::Opcode::BitCastF32U32:
                result = arg(0);
                break;
            case IR::Opcode::UndefU1:
            case IR::Opcode::UndefU32:
                result = Garbage;
                break;
            case IR::Opcode::LogicalNot:
                result = arg(0) == 0;
                break;
            case IR::Opcode::LogicalAnd:
                result = arg(0) & arg(1);
                break;
            case IR::Opcode::LogicalOr:
                result = arg(0) | arg(1);
                break;
            case IR::Opcode::IAdd32:
                result = arg(0) + arg(1);
                break;
            case IR::Opcode::ShiftLeftLogical32:
                result = arg(0) << arg(1);
                break;
            case IR::Opcode::ShiftRightLogical32:
                result = arg(0) >> arg(1);
                break;
            case IR::Opcode::SelectU32:
                result = arg(0) != 0 ? arg(1) : arg(2);
                break;
            case IR::Opcode::UMin32:
                result = std::min(arg(0), arg(1));
                break;
            case IR::Opcode::ULessThan:
                result = arg(0) < arg(1);
                break;
            case IR::Opcode::INotEqual:
                result = arg(0) != arg(1);
                break;
            case IR::Opcode::IMul32:
                result = arg(0) * arg(1);
                break;
            case IR::Opcode::IEqual:
                result = arg(0) == arg(1);
                break;
            case IR::Opcode::LocalInvocationId:
            case IR::Opcode::CompositeExtractU32x3:
                result = local_x;
                break;
            case IR::Opcode::GetCbufU32:
                // c2[0] is X too, for the fragment programs; the handles' words aren't used.
                result = local_x;
                break;
            case IR::Opcode::ImageSampleExplicitLod:
            case IR::Opcode::ImageWrite:
                elements.push_back(arg(0));
                break;
            default:
                // Coordinates and the like: nothing here depends on them.
                result = Garbage;
                break;
            }
        }
        for (const auto& [phi, value] : phis) {
            values[phi] = value;
        }
        const auto next = block->ImmSuccessors();
        previous = block;
        if (next.empty()) {
            block = nullptr;
        } else if (next.size() == 1) {
            block = next[0];
        } else {
            REQUIRE(condition.has_value());
            block = next[*condition ? 0 : 1];
        }
    }
    return elements;
}

} // Anonymous namespace

// The programs run with 32-bit loads of the handles and with 64-bit ones.

TEST_CASE("Direct NVN indexes a table on every path to a sample", "[vtx][shader][texture_index]") {
    struct Case {
        const char* name;
        std::vector<Instruction> code;
        std::vector<u32> at_three; ///< The elements of the invocation at X = 3
        std::vector<u32> at_five;  ///< and at X = 5
    };
    // P0 is X != 3 and R4 is X.
    const Case test = GENERATE(values<Case>({
        {"straight",
         {LocalX(4), Mul(8, 4, 8), Ldc(20, 8, 0x100), Sample(16, 20), Keep(16), Exit},
         {3},
         {5}},
        // if (p) { h = c2[x * 8 + 0x100]; } ... if (p) { sample(h); }
        {"if_if",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Bra(2, 5, 0 + Not), Mul(8, 4, 8),
          Ldc(20, 8, 0x100), Mov(12, 1), Bra(6, 9, 0 + Not), Sample(16, 20), Keep(16), Exit},
         {},
         {5}},
        // h = 0; if (p) { h = c2[x * 8 + 0x100]; } sample(h);
        {"default_if",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Mov(20, 0), Bra(3, 6, 0 + Not), Mul(8, 4, 8),
          Ldc(20, 8, 0x100), Sample(16, 20), Keep(16), Exit},
         {0},
         {5}},
        // if (p) { h = c2[x * 8 + 0x100]; } else { h = c2[(x + 2) * 8 + 0x100]; } sample(h);
        {"if_else",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Bra(2, 6, 0 + Not), Mul(8, 4, 8),
          Ldc(20, 8, 0x100), Bra(5, 9), Add(8, 4, 2), Mul(8, 8, 8), Ldc(20, 8, 0x100),
          Sample(16, 20), Keep(16), Exit},
         {5},
         {5}},
        // The same with another if around it: the handle comes through two Phis.
        // h = 0; if (x != 5) { if (p) { ... } else { ... } } sample(h);
        {"two_phis",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Compare(1, NotEqual, 4, 5), Mov(20, 0),
          Bra(4, 12, 1 + Not), Bra(5, 9, 0 + Not), Mul(8, 4, 8), Ldc(20, 8, 0x100), Bra(8, 12),
          Add(8, 4, 2), Mul(8, 8, 8), Ldc(20, 8, 0x100), Sample(16, 20), Keep(16), Exit},
         {5},
         {0}},
        // The same with two tables: only the else's is tracked, and the other side takes its first
        // element.
        {"two_tables",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Bra(2, 6, 0 + Not), Mul(8, 4, 8),
          Ldc(20, 8, 0x200), Bra(5, 9), Add(8, 4, 2), Mul(8, 8, 8), Ldc(20, 8, 0x100),
          Sample(16, 20), Keep(16), Exit},
         {5},
         {0}},
        // The same with elements of another size on that side
        {"two_strides",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Bra(2, 6, 0 + Not), Mul(8, 4, 16),
          Ldc(20, 8, 0x100), Bra(5, 9), Add(8, 4, 2), Mul(8, 8, 8), Ldc(20, 8, 0x100),
          Sample(16, 20), Keep(16), Exit},
         {5},
         {0}},
        // The same with both indices computed before the if
        {"if_else_before",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Mul(8, 4, 8), Add(10, 4, 4), Mul(10, 10, 8),
          Bra(5, 8, 0 + Not), Ldc(20, 8, 0x100), Bra(7, 9), Ldc(20, 10, 0x100), Sample(16, 20),
          Keep(16), Exit},
         {7},
         {5}},
        // h = 0;
        // for (i = 0; i < 3; ++i) { if (i != 1) { h = c2[(x + i) * 8 + 0x100]; } sample(h); }
        {"loop",
         {LocalX(13), Mov(12, 0), Mov(20, 0), Compare(0, NotEqual, 12, 1), Bra(4, 7, 0 + Not),
          Mul(8, 13, 8), Ldc(20, 8, 0x100), Sample(16, 20), Keep(16), Add(12, 12, 1),
          Add(13, 13, 1), Compare(1, LessThan, 12, 3), Bra(12, 3, 1), Exit},
         {3, 3, 5},
         {5, 5, 7}},
        // The same with the index computed in every iteration: the second one keeps the first one's
        // handle, and its element with it.
        {"loop_older",
         {LocalX(13), Mov(12, 0), Mov(20, 0), Compare(0, NotEqual, 12, 1), Mul(8, 13, 8),
          Bra(5, 7, 0 + Not), Ldc(20, 8, 0x100), Sample(16, 20), Keep(16), Add(12, 12, 1),
          Add(13, 13, 1), Compare(1, LessThan, 12, 3), Bra(12, 3, 1), Exit},
         {3, 3, 5},
         {5, 5, 7}},
        // h = c2[(x + 2) * 8 + 0x100]; if (p) { h = c2[x * 8 + 0x100]; } if (p) { sample(h); }
        // with predicated moves, which become a select of the two handles
        {"select",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Mul(8, 4, 8), Ldc(22, 8, 0x100), Add(8, 4, 2),
          Mul(8, 8, 8), Ldc(20, 8, 0x100), If(0, MovReg(20, 22)), Bra(8, 11, 0 + Not),
          Sample(16, 20), Keep(16), Exit},
         {},
         {5}},
        // The same with the sample outside the if
        {"select_all",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Mul(8, 4, 8), Ldc(22, 8, 0x100), Add(8, 4, 2),
          Mul(8, 8, 8), Ldc(20, 8, 0x100), If(0, MovReg(20, 22)), Sample(16, 20), Keep(16), Exit},
         {5},
         {5}},
        // for (i = 0; i < 3; ++i) { t = c2[(x + i) * 8 + 0x100]; if (i != 1) { h = t; } sample(h);
        // }
        {"select_loop",
         {LocalX(13), Mov(12, 0), Mov(20, 0), Compare(0, NotEqual, 12, 1), Mul(8, 13, 8),
          Ldc(22, 8, 0x100), If(0, MovReg(20, 22)), Sample(16, 20), Keep(16), Add(12, 12, 1),
          Add(13, 13, 1), Compare(1, LessThan, 12, 3), Bra(12, 3, 1), Exit},
         {3, 3, 5},
         {5, 5, 7}},
        // The same, sampled only if (i != 1)
        {"select_loop_if",
         {LocalX(13), Mov(12, 0), Mov(20, 0), Compare(0, NotEqual, 12, 1), Mul(8, 13, 8),
          Ldc(22, 8, 0x100), If(0, MovReg(20, 22)), If(0, Sample(16, 20)), If(0, Keep(16)),
          Add(12, 12, 1), Add(13, 13, 1), Compare(1, LessThan, 12, 3), Bra(12, 3, 1), Exit},
         {3, 5},
         {5, 7}},
        // sample(c2[x * 8 + 0x100] + (c2[(x + 2) * 8 + 0x100] >> 20));
        // One handle made of two reads takes the element of the one nearest to it.
        {"merged",
         {LocalX(4), Mul(8, 4, 8), Add(10, 4, 2), Mul(10, 10, 8), Ldc(20, 8, 0x100),
          Ldc(22, 10, 0x100), ShiftRight(22, 22, 20), AddReg(20, 20, 22), Sample(16, 20), Keep(16),
          Exit},
         {3},
         {5}},
        // sample(c2[x * 8 + 0x100] + c2[(x + 2) * 8 + 0x100]); both as near: the last one's element
        {"merged_even",
         {LocalX(4), Mul(8, 4, 8), Add(10, 4, 2), Mul(10, 10, 8), Ldc(20, 8, 0x100),
          Ldc(22, 10, 0x100), AddReg(20, 20, 22), Sample(16, 20), Keep(16), Exit},
         {5},
         {7}},
        // With i, j, k = x, x + 2, x + 4 and t[n] = c2[n * 8 + 0x100]:
        // h = p ? t[i] : t[j]; h += t[k] >> 20; if (p) { sample(h); }
        // The pass tracks the read of the path to the sample, not the one added.
        {"merged_if",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Mul(8, 4, 8), Ldc(22, 8, 0x100), Add(8, 4, 2),
          Mul(8, 8, 8), Ldc(20, 8, 0x100), Add(8, 4, 4), Mul(8, 8, 8), Ldc(24, 8, 0x100),
          If(0, MovReg(20, 22)), ShiftRight(24, 24, 20), AddReg(20, 20, 24), If(0, Sample(16, 20)),
          If(0, Keep(16)), Exit},
         {},
         {5}},
        // h = p ? t[i] : t[j]; sample((t[k] & 0xfff00000) | (h & 0xfffff));
        {"merged_masks",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Mul(8, 4, 8), Ldc(22, 8, 0x100), Add(8, 4, 2),
          Mul(8, 8, 8), Ldc(20, 8, 0x100), Add(8, 4, 4), Mul(8, 8, 8), Ldc(24, 8, 0x100),
          If(0, MovReg(20, 22)), And(24, 24, 0xfff00000), And(20, 20, 0xfffff), Or(20, 24, 20),
          Sample(16, 20), Keep(16), Exit},
         {5},
         {5}},
        // sample((p ? t[i] : t[j]) + (p ? t[k] : t[i]));
        // The tracked read, t[i], is as near through both: the element of the last select.
        {"merged_selects",
         {LocalX(4), Compare(0, NotEqual, 4, 3), Mul(8, 4, 8), Ldc(20, 8, 0x100), Add(8, 4, 2),
          Mul(8, 8, 8), Ldc(26, 8, 0x100), Add(8, 4, 4), Mul(8, 8, 8), Ldc(24, 8, 0x100),
          MovReg(28, 20), If(0, MovReg(26, 20)), If(0, MovReg(28, 24)), AddReg(20, 26, 28),
          Sample(16, 20), Keep(16), Exit},
         {3},
         {9}},
        // h = c2[x * 8 + 0x100]; for (i = 1; i < 4; ++i) { sample(h); h = c2[i * 8 + 0x100]; }
        // From the second iteration on, the index is one the loop computes after the sample.
        {"late",
         {LocalX(4), Mov(12, 0), Mul(8, 4, 8), Ldc(20, 8, 0x100), Sample(16, 20), Keep(16),
          Add(12, 12, 1), Mul(8, 12, 8), Ldc(20, 8, 0x100), Compare(1, LessThan, 12, 3),
          Bra(10, 4, 1), Exit},
         {3, 1, 2},
         {5, 1, 2}},
    }));
    const bool wide = GENERATE(false, true);
    CAPTURE(test.name, wide);
    Translated shader{wide ? Wide(test.code) : test.code};
    const auto& textures = shader.program.info.texture_descriptors;
    REQUIRE(textures.size() == 1);
    CHECK(textures[0].cbuf_index == 2);
    CHECK(textures[0].cbuf_offset == 0x100);
    CHECK(textures[0].count > 8);
    CHECK(UndominatedOperands(shader.program) == 0);
    CHECK(Run(shader.program, 3) == test.at_three);
    CHECK(Run(shader.program, 5) == test.at_five);
    Emit(shader.program, std::string{test.name} + (wide ? "_64" : ""));
}

TEST_CASE("Direct NVN indexes a table on every path to a store", "[vtx][shader][texture_index]") {
    // if (p) { h = c2[x * 8 + 0x100]; } else { h = c2[(x + 2) * 8 + 0x100]; } store(h);
    const std::vector<Instruction> code{LocalX(4),
                                        Compare(0, NotEqual, 4, 3),
                                        Bra(2, 6, 0 + Not),
                                        Mul(8, 4, 8),
                                        Ldc(20, 8, 0x100),
                                        Bra(5, 9),
                                        Add(8, 4, 2),
                                        Mul(8, 8, 8),
                                        Ldc(20, 8, 0x100),
                                        Store(20),
                                        Exit};
    const bool wide = GENERATE(false, true);
    CAPTURE(wide);
    Translated shader{wide ? Wide(code) : code};
    REQUIRE(shader.program.info.image_descriptors.size() == 1);
    CHECK(shader.program.info.image_descriptors[0].count > 8);
    CHECK(UndominatedOperands(shader.program) == 0);
    CHECK(Run(shader.program, 3) == std::vector<u32>{5});
    CHECK(Run(shader.program, 5) == std::vector<u32>{5});
}

TEST_CASE("Direct NVN indexes a table beside a discard", "[vtx][shader][texture_index]") {
    // if (p) { discard; h = c2[x * 8 + 0x100]; } sample(h); with the discards joined or not
    const bool joined = GENERATE(false, true);
    const bool early_index = GENERATE(false, true);
    const bool wide = GENERATE(false, true);
    CAPTURE(joined, early_index, wide);
    const std::vector<Instruction> code = early_index
                                              ? std::vector<Instruction>{Ldc(4, RZ, 0),
                                                                         Compare(0, NotEqual, 4, 3),
                                                                         Mov(20, 0),
                                                                         Mul(8, 4, 8),
                                                                         Bra(4, 7, 0 + Not),
                                                                         Kil(),
                                                                         Ldc(20, 8, 0x100),
                                                                         Sample(0, 20),
                                                                         Exit}
                                              : std::vector<Instruction>{Ldc(4, RZ, 0),
                                                                         Compare(0, NotEqual, 4, 3),
                                                                         Mov(20, 0),
                                                                         Bra(3, 7, 0 + Not),
                                                                         Kil(),
                                                                         Mul(8, 4, 8),
                                                                         Ldc(20, 8, 0x100),
                                                                         Sample(0, 20),
                                                                         Exit};
    Translated shader{wide ? Wide(code) : code, VtxShader::Stage::Fragment, joined};
    CHECK(UndominatedOperands(shader.program) == 0);
    // The other path's handle isn't the table's: the read's index stays where it's known there.
    CHECK(Run(shader.program, 3) == std::vector<u32>{early_index ? 3U : 0U});
    CHECK(Run(shader.program, 5) == std::vector<u32>{5});
    Emit(shader.program, std::string{"discard"} + (joined ? "_joined" : "") +
                             (early_index ? "_early" : "") + (wide ? "_64" : ""));
}
