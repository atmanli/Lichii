// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The programs that compute a texture handle for each draw, in Direct NVN's shaders: the value they
// give is the shader's however many values wait on the evaluator's stack (see
// texture_handle_program_stack.cpp for the other recompiler).

#include <cstddef>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/vtx/frontend/ir/ir_emitter.h"
#include "shader_recompiler/vtx/ir_opt/passes.h"
#include "tests/video_core/vtx_hand_written.h"

namespace {
using namespace VtxHandWritten;
using VtxShader::HandleOp;

// LDC dest, c0[offset]
constexpr Instruction Ldc0(u32 dest, u32 offset) {
    return {{0x7b82U | dest << 16 | RZ << 24, offset << 6, 0x800, Sched}};
}
// LDG dest, [R4:R5 + offset]
constexpr Instruction Load(u32 dest, u32 offset) {
    return {{0x7381U | dest << 16 | 4U << 24, offset << 8, 0x001e8900, Sched}};
}

std::optional<u32> Evaluate(const std::vector<u32>& code, u32 element = 0) {
    return VtxShader::EvaluateHandleProgram(
        code, [](u32, u32) { return 0U; }, [](u32, u32) { return 0U; }, element);
}

// 1 + (1 + (1 + ...)), with every value on the stack before the first addition
std::vector<u32> Ones(std::size_t count) {
    std::vector<u32> code;
    for (std::size_t value = 0; value < count; ++value) {
        code.insert(code.end(), {static_cast<u32>(HandleOp::Immediate), 1U});
    }
    code.insert(code.end(), count - 1, static_cast<u32>(HandleOp::Add));
    return code;
}

} // Anonymous namespace

// 64 entries is what the stack had.
TEST_CASE("Direct NVN computes a texture handle summed onto its last operand",
          "[vtx][shader][handle_program]") {
    // h = t[0]; for (i = 1; i <= steps; ++i) { h = t[i] + h; } sample(h); t is a storage buffer.
    const auto check = [](u32 steps, bool over_64) {
        CAPTURE(steps);
        std::vector<Instruction> code{Ldc0(4, 0x110), Ldc0(5, 0x114), Load(20, 0)};
        for (u32 step = 1; step <= steps; ++step) {
            code.insert(code.end(), {Load(21, step * 4), AddReg(20, 21, 20)});
        }
        code.insert(code.end(), {Sample(16, 20), Keep(16), Exit});
        const Translated shader{code};
        const auto& info = shader.program.info;
        REQUIRE(info.texture_descriptors.size() == 1);
        const u32 index = info.texture_descriptors[0].handle_program;
        REQUIRE(index < info.handle_programs.size());
        const std::vector<u32>& program = info.handle_programs[index];
        CHECK((VtxShader::HandleProgramStackNeed(program) > 64) == over_64);
        // Word i of the table is 1000 + i.
        const auto handle = VtxShader::EvaluateHandleProgram(
            program, [](u32, u32) { return 0x10000U; },
            [](u32, u32 offset) { return 1000 + offset / 4; });
        CHECK(handle == 1000 * (steps + 1) + steps * (steps + 1) / 2);
    };
    check(4, false);
    check(50, false);
    check(70, true);
    check(250, true);
}

// The deepest build allowed, 256 levels, through the operand with two values waiting
TEST_CASE("Direct NVN evaluates the deepest chain of choices the build allows",
          "[vtx][shader][handle_program]") {
    HandWrittenEnvironment env{VtxShader::Stage::Compute};
    VtxShader::ObjectPool<IR::Inst> inst_pool{1024};
    IR::Block block{inst_pool};
    IR::Program program;
    program.stage = VtxShader::Stage::Compute;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    IR::IREmitter ir{block};
    IR::U32 handle{ir.Imm32(0x456)};
    for (u32 level = 0; level < 256; ++level) {
        block.AppendNewInst(IR::Opcode::SelectU32,
                            {IR::Value{false}, IR::Value{level}, IR::Value{handle}});
        handle = IR::U32{IR::Value{&block.back()}};
    }
    IR::TextureInstInfo flags{};
    flags.type.Assign(VtxShader::TextureType::Color2D);
    static_cast<void>(ir.ImageSampleExplicitLod(
        handle, ir.CompositeConstruct(ir.Imm32(0.0f), ir.Imm32(0.0f)), ir.Imm32(0.0f), {}, flags));
    VtxShader::Optimization::TexturePass(env, program, VtxShader::HostTranslateInfo{});
    REQUIRE(program.info.handle_programs.size() == 1);
    const std::vector<u32>& code{program.info.handle_programs[0]};
    CHECK(VtxShader::HandleProgramStackNeed(code) == 513);
    CHECK(Evaluate(code) == 0x456U);
}

TEST_CASE(
    "A Direct NVN handle program that fills the stack is evaluated, and one over it gives nothing",
    "[vtx][shader][handle_program]") {
    constexpr std::size_t Max = VtxShader::MAX_HANDLE_PROGRAM_STACK;
    for (const std::size_t count : {std::size_t{1}, std::size_t{64}, std::size_t{65}, Max}) {
        CHECK(VtxShader::HandleProgramStackNeed(Ones(count)) == count);
        CHECK(Evaluate(Ones(count)) == static_cast<u32>(count));
    }
    for (const std::size_t count : {Max + 1, Max + 2, 2 * Max}) {
        CHECK(VtxShader::HandleProgramStackNeed(Ones(count)) == count);
        CHECK_FALSE(Evaluate(Ones(count)).has_value());
    }
    // An operation short of operands takes zeros and leaves its result.
    for (const std::vector<u32>& code : {std::vector<u32>{static_cast<u32>(HandleOp::Neg)},
                                         std::vector<u32>{static_cast<u32>(HandleOp::Storage), 0},
                                         std::vector<u32>{static_cast<u32>(HandleOp::Add)},
                                         std::vector<u32>{static_cast<u32>(HandleOp::Select)}}) {
        CHECK(VtxShader::HandleProgramStackNeed(code) == 1);
        CHECK(Evaluate(code) == 0U);
    }
    // Each operation that adds a value
    for (const std::vector<u32>& last : {std::vector<u32>{static_cast<u32>(HandleOp::Cbuf), 0, 0},
                                         std::vector<u32>{static_cast<u32>(HandleOp::Load), 0},
                                         std::vector<u32>{static_cast<u32>(HandleOp::Index)}}) {
        for (const std::size_t count : {Max - 1, Max}) {
            std::vector<u32> code;
            for (std::size_t value = 0; value < count; ++value) {
                code.insert(code.end(), {static_cast<u32>(HandleOp::Immediate), 1U});
            }
            code.insert(code.end(), last.begin(), last.end());
            code.insert(code.end(), count, static_cast<u32>(HandleOp::Add));
            CHECK(VtxShader::HandleProgramStackNeed(code) == count + 1);
            CHECK(Evaluate(code).has_value() == (count < Max));
        }
    }
}

// Programs up to SHORT_HANDLE_PROGRAM_WORDS run on a stack that is not checked. Index puts a value
// on it for a single word, the most any operation does.
TEST_CASE("A Direct NVN handle program as long as the short stack can't overflow it",
          "[vtx][shader][handle_program]") {
    constexpr std::size_t Short = VtxShader::SHORT_HANDLE_PROGRAM_WORDS;
    constexpr u32 Element = 7;
    for (const std::size_t words : {Short - 1, Short, Short + 1}) {
        // Every word a value: as full as the stack gets, with too many left for a result
        const std::vector<u32> full(words, static_cast<u32>(HandleOp::Index));
        CHECK(VtxShader::HandleProgramStackNeed(full) == words);
        CHECK_FALSE(Evaluate(full, Element).has_value());
        // The most values a program of this length can add up
        const std::size_t values = (words + 1) / 2;
        std::vector<u32> sum(values, static_cast<u32>(HandleOp::Index));
        sum.insert(sum.end(), values - 1, static_cast<u32>(HandleOp::Add));
        const bool negated = sum.size() < words;
        if (negated) {
            sum.push_back(static_cast<u32>(HandleOp::Neg));
        }
        REQUIRE(sum.size() == words);
        const u32 total = static_cast<u32>(values) * Element;
        CHECK(VtxShader::HandleProgramStackNeed(sum) == values);
        CHECK(Evaluate(sum, Element) == (negated ? 0U - total : total));
        // Cut before the operand of its last operation, which is then zero
        for (const HandleOp last : {HandleOp::Immediate, HandleOp::Cbuf, HandleOp::Load}) {
            std::vector<u32> cut(words - 1, static_cast<u32>(HandleOp::Index));
            cut.push_back(static_cast<u32>(last));
            CHECK(VtxShader::HandleProgramStackNeed(cut) == words);
            CHECK_FALSE(Evaluate(cut, Element).has_value());
        }
    }
}
