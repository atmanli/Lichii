// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Programs for Direct NVN's recompiler written by hand from the instruction encodings.

#pragma once

#include <array>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/vtx/environment.h"
#include "shader_recompiler/vtx/frontend/ampere/control_flow.h"
#include "shader_recompiler/vtx/frontend/ampere/translate_program.h"
#include "shader_recompiler/vtx/frontend/ir/basic_block.h"
#include "shader_recompiler/vtx/host_translate_info.h"

namespace VtxHandWritten {
namespace IR = VtxShader::IR;
using Instruction = VtxShader::Ampere::Instruction;

inline constexpr u32 Sched = 0x000fe200;
inline constexpr u32 PT = 7;
inline constexpr u32 Not = 8; // P0 + Not is !P0
inline constexpr u32 RZ = 255;

inline constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, Sched}};

// S2R: the local invocation's X
inline constexpr Instruction LocalX(u32 dest) {
    return {{0x7919U | dest << 16, 0, 33U << 8, Sched}};
}
inline constexpr Instruction Mov(u32 dest, u32 value) {
    return {{0x7802U | dest << 16, value, 0x00000f00, Sched}};
}
// The same instruction under a predicate
inline constexpr Instruction If(u32 pred, Instruction instruction) {
    instruction.words[0] = (instruction.words[0] & ~0xf000U) | pred << 12;
    return instruction;
}
inline constexpr Instruction MovReg(u32 dest, u32 src) {
    return {{0x7202U | dest << 16, src, 0x00000f00, Sched}};
}
inline constexpr Instruction Add(u32 dest, u32 src, u32 value) {
    return {{0x7810U | dest << 16 | src << 24, value, 0x07ffe0ff, Sched}};
}
inline constexpr Instruction AddReg(u32 dest, u32 lhs, u32 rhs) {
    return {{0x7210U | dest << 16 | lhs << 24, rhs, 0x07ffe0ff, Sched}};
}
inline constexpr Instruction ShiftRight(u32 dest, u32 src, u32 bits) {
    return {{0x7819U | dest << 16 | RZ << 24, bits, 0x00011600 | src, Sched}};
}
inline constexpr Instruction And(u32 dest, u32 src, u32 value) {
    return {{0x7812U | dest << 16 | src << 24, value, 0x078ec0ff, Sched}};
}
inline constexpr Instruction Or(u32 dest, u32 lhs, u32 rhs) {
    return {{0x7212U | dest << 16 | lhs << 24, rhs, 0x078efcff, Sched}};
}
inline constexpr Instruction Mul(u32 dest, u32 src, u32 value) {
    return {{0x7824U | dest << 16 | src << 24, value, 0x078e00ff, Sched}};
}
// ISETP, unsigned
inline constexpr Instruction Compare(u32 pred, u32 compare, u32 src, u32 value) {
    return {{0x780cU | src << 24, value, compare << 12 | pred << 17 | PT << 20 | PT << 23, Sched}};
}
inline constexpr u32 LessThan = 1;
inline constexpr u32 Equal = 2;
inline constexpr u32 NotEqual = 5;
// LDC dest, c2[src + offset]
inline constexpr Instruction Ldc(u32 dest, u32 src, u32 offset) {
    return {{0x7b82U | dest << 16 | src << 24, offset << 6 | 2U << 22, 0x800, Sched}};
}
// TEX.LZ 2D at (0, 0) of the texture a register names, its X in dest
inline constexpr Instruction Sample(u32 dest, u32 handle) {
    return {{0x7361U | dest << 16 | RZ << 24, handle | 1U << 27 | 1U << 29,
             RZ | 1U << 8 | PT << 17 | 1U << 23, Sched}};
}
// Keeps a sample: a store to shared memory
inline constexpr Instruction Keep(u32 src) {
    return {{0x7388U | RZ << 24, src, 0x800, Sched}};
}
// BRA in the instruction at from to the one at to
inline constexpr Instruction Bra(int from, int to, u32 pred = PT) {
    const u64 offset = static_cast<u64>(s64{to - from - 1} * 16);
    return {{0x0947U | pred << 12, static_cast<u32>(offset),
             0x03800000U | (static_cast<u32>(offset >> 32) & 0x3ffff), Sched}};
}

// CAL of the instruction at to, whose return address dest holds
inline constexpr std::array<Instruction, 2> Call(int from, int to, u32 dest) {
    const u64 offset = static_cast<u64>(s64{to - from - 2} * 16);
    return {Mov(dest, static_cast<u32>((from + 2) * 16)),
            Instruction{{0x7944U, static_cast<u32>(offset),
                         0x03c00000U | (static_cast<u32>(offset >> 32) & 0x3ffff), Sched}}};
}

// KIL: discards the invocation
inline constexpr Instruction Kil(u32 pred = PT) {
    return {{0x095bU | pred << 12, 0, 0x03800000, Sched}};
}

class HandWrittenEnvironment final : public VtxShader::Environment {
public:
    explicit HandWrittenEnvironment(VtxShader::Stage stage_) {
        stage = stage_;
        if (stage == VtxShader::Stage::Compute) {
            start_address = sizeof(VtxShader::ProgramHeader);
        } else {
            sph.ps.omap.target = 1; // The red component of the first target, from R0
        }
    }

    bool IsNativeProgram() const override {
        return true;
    }
    bool IsNvnHleProgram() const override {
        return true;
    }
    u64 ReadInstruction(u32) override {
        FAIL("Native translation must not fetch Maxwell instructions");
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    VtxShader::TextureType ReadTextureType(u32) override {
        return VtxShader::TextureType::Color2D;
    }
    VtxShader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return VtxShader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    u32 TextureBoundBuffer() const override {
        return 2;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 256;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<VtxShader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

struct Translated {
    explicit Translated(const std::vector<Instruction>& code,
                        VtxShader::Stage stage = VtxShader::Stage::Compute,
                        bool join_demotes = false)
        : env{stage} {
        const auto analysis = VtxShader::Ampere::AnalyzeProgram(code, {});
        INFO(analysis.error);
        REQUIRE(static_cast<bool>(analysis));
        VtxShader::HostTranslateInfo host{};
        host.min_ssbo_alignment = 16;
        host.needs_demote_reorder = join_demotes;
        host.max_per_stage_descriptor_sampled_images = 4096;
        host.max_descriptor_set_sampled_images = 4096;
        host.max_per_stage_resources = 4096;
        program = VtxShader::Ampere::TranslateProgram(inst_pool, block_pool, flow_pool, env, code,
                                                      {}, analysis.uses_async_copy,
                                                      &analysis.branch_targets, host);
    }

    HandWrittenEnvironment env;
    VtxShader::ObjectPool<IR::Inst> inst_pool;
    VtxShader::ObjectPool<IR::Block> block_pool;
    VtxShader::ObjectPool<VtxShader::Maxwell::Flow::Block> flow_pool;
    IR::Program program;
};

} // namespace VtxHandWritten
