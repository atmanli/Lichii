// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Direct NVN's side of constant_buffer_binding_bound.cpp and legacy_varyings.cpp: a constant buffer
// past the last one refuses the shader, and a legacy varying is left out when no generic is free.

#include <array>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "shader_recompiler/vtx/environment.h"
#include "shader_recompiler/vtx/exception.h"
#include "shader_recompiler/vtx/frontend/ampere/control_flow.h"
#include "shader_recompiler/vtx/frontend/ampere/translate_program.h"
#include "shader_recompiler/vtx/frontend/ir/ir_emitter.h"
#include "shader_recompiler/vtx/frontend/maxwell/translate_program.h"
#include "shader_recompiler/vtx/host_translate_info.h"
#include "shader_recompiler/vtx/ir_opt/passes.h"
#include "shader_recompiler/vtx/runtime_info.h"

namespace {

namespace IR = VtxShader::IR;
using Instruction = VtxShader::Ampere::Instruction;
using IR::Attribute;

constexpr u32 LastConstantBuffer = VtxShader::Info::MAX_CBUFS - 1;
constexpr u32 Sched = 0x000fe200;
constexpr u32 PT = 7;
constexpr u32 RZ = 255;

constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, Sched}};

constexpr Instruction Mov(u32 dest, u32 value) {
    return {{0x7802U | dest << 16, value, 0x00000f00, Sched}};
}
// SHF.L.U32 dest, src, bits
constexpr Instruction ShiftLeft(u32 dest, u32 src, u32 bits) {
    return {{0x7819U | dest << 16 | src << 24, bits, RZ | 3U << 9, Sched}};
}
// LOP3 dest = ~src
constexpr Instruction Not(u32 dest, u32 src) {
    return {{0x7812U | dest << 16 | src << 24, 0, RZ | 0x0fU << 8 | PT << 17 | 15U << 23, Sched}};
}
// LDC dest, bank[offset]
constexpr Instruction Ldc(u32 dest, u32 bank, u32 offset) {
    return {{0x7b82U | dest << 16 | RZ << 24, offset << 6 | bank << 22, 0x800, Sched}};
}
// LDC.IS dest, c0[src]: the upper half of src is the buffer's number
constexpr Instruction LdcSegmented(u32 dest, u32 src) {
    return {{0x7b82U | dest << 16 | src << 24, 0, 0x8800, Sched}};
}
// TEX.LZ 2D at (0, 0) of the texture a register names, its X in dest
constexpr Instruction Sample(u32 dest, u32 handle) {
    return {{0x7361U | dest << 16 | RZ << 24, handle | 1U << 27 | 1U << 29,
             RZ | 1U << 8 | PT << 17 | 1U << 23, Sched}};
}
// Keeps a value: a store to shared memory
constexpr Instruction Keep(u32 src) {
    return {{0x7388U | RZ << 24, src, 0x800, Sched}};
}

class HandWrittenEnvironment final : public VtxShader::Environment {
public:
    explicit HandWrittenEnvironment(VtxShader::Stage stage_) {
        stage = stage_;
        start_address = sizeof(VtxShader::ProgramHeader);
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
    u32 ReadCbufValue(u32 bank, u32) override {
        CHECK(bank <= LastConstantBuffer);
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
    // So that constant propagation asks for a replacement of each read
    bool HasHLEMacroState() const override {
        return true;
    }
    std::optional<VtxShader::ReplaceConstant> GetReplaceConstBuffer(u32 bank, u32) override {
        CHECK(bank <= LastConstantBuffer);
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

/// The info of a program, or nothing if it is refused
std::optional<VtxShader::Info> Translate(const std::vector<Instruction>& code,
                                         VtxShader::Stage stage = VtxShader::Stage::Compute) {
    const auto analysis = VtxShader::Ampere::AnalyzeProgram(code, {});
    INFO(analysis.error);
    REQUIRE(static_cast<bool>(analysis));
    VtxShader::HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    HandWrittenEnvironment env{stage};
    VtxShader::ObjectPool<IR::Inst> inst_pool;
    VtxShader::ObjectPool<IR::Block> block_pool;
    VtxShader::ObjectPool<VtxShader::Maxwell::Flow::Block> flow_pool;
    try {
        return VtxShader::Ampere::TranslateProgram(inst_pool, block_pool, flow_pool, env, code, {},
                                                   analysis.uses_async_copy,
                                                   &analysis.branch_targets, host)
            .info;
    } catch (const VtxShader::NotImplementedException&) {
        return std::nullopt;
    }
}

std::vector<Attribute> LegacyVaryings() {
    std::vector<Attribute> varyings;
    for (std::size_t i = 0; i < 4; ++i) {
        varyings.push_back(Attribute::ColorFrontDiffuseR + i * 4);
    }
    varyings.push_back(Attribute::FogCoordinate);
    for (std::size_t i = 0; i < IR::NUM_FIXEDFNCTEXTURE; ++i) {
        varyings.push_back(Attribute::FixedFncTexture0S + i * 4);
    }
    return varyings;
}

/// A program of one block, as the passes leave it for ConvertLegacyToGeneric
struct OneBlock {
    explicit OneBlock(VtxShader::Stage stage) {
        program.stage = stage;
        program.blocks = {&block};
        program.post_order_blocks = {&block};
    }

    std::size_t LegacyAccesses() const {
        std::size_t count = 0;
        for (const IR::Inst& inst : block.Instructions()) {
            const auto opcode = inst.GetOpcode();
            count += (opcode == IR::Opcode::SetAttribute || opcode == IR::Opcode::GetAttribute) &&
                     IR::IsLegacyAttribute(inst.Arg(0).Attribute());
        }
        return count;
    }

    VtxShader::ObjectPool<IR::Inst> inst_pool{1024};
    IR::Block block{inst_pool};
    IR::IREmitter ir{block};
    IR::Program program;
};

} // Anonymous namespace

TEST_CASE("Direct NVN refuses a shader that computes a constant buffer past the last one",
          "[vtx][shader][input_bounds]") {
    using Code = std::vector<Instruction>;
    // R0 = number << 16. Constant propagation folds the first one, and only value numbering the
    // others.
    const auto bank = [](u32 how, u32 number) -> Code {
        switch (how) {
        case 0:
            return {Mov(0, number << 16)};
        case 1:
            return {Mov(1, number), ShiftLeft(0, 1, 16)};
        default:
            return {Mov(1, ~(number << 16)), Not(0, 1)};
        }
    };
    const auto program = [&](u32 how, u32 number, const Code& rest) {
        Code code{bank(how, number)};
        code.insert(code.end(), rest.begin(), rest.end());
        return code;
    };
    const Code read{LdcSegmented(2, 0), Keep(2), Exit};
    // The same, for the word that holds a texture's handle
    const Code texture{LdcSegmented(2, 0), Sample(4, 2), Keep(4), Exit};

    const u32 how{GENERATE(0U, 1U, 2U)};
    CAPTURE(how);
    const auto last = Translate(program(how, LastConstantBuffer, read));
    REQUIRE(last.has_value());
    CHECK(last->constant_buffer_mask >> LastConstantBuffer == 1);
    CHECK(last->constant_buffer_used_sizes[LastConstantBuffer] == 16);
    const auto last_texture = Translate(program(how, LastConstantBuffer, texture));
    REQUIRE(last_texture.has_value());
    REQUIRE(last_texture->texture_descriptors.size() == 1);
    CHECK(last_texture->texture_descriptors[0].cbuf_index == LastConstantBuffer);
    for (const u32 number : {LastConstantBuffer + 1, 31U, 32U, 0xffffU}) {
        CAPTURE(number);
        CHECK_FALSE(Translate(program(how, number, read)).has_value());
        CHECK_FALSE(Translate(program(how, number, texture)).has_value());
    }
}

TEST_CASE("Direct NVN refuses a constant buffer past the last one that a blit's constants give",
          "[vtx][shader][input_bounds]") {
    // The blit constants replace the first read in a vertex or a fragment shader, after the first
    // value numbering, and the second one folds the bank.
    const std::vector<Instruction> code{Ldc(0, 17, 0x18), LdcSegmented(2, 0), Exit};
    CHECK_FALSE(Translate(code, VtxShader::Stage::VertexB).has_value());
    CHECK_FALSE(Translate(code, VtxShader::Stage::Fragment).has_value());
    // Without them the bank isn't known.
    CHECK(Translate(code, VtxShader::Stage::Compute).has_value());
}

TEST_CASE("Direct NVN gives legacy varyings generics while there are any, and leaves out the rest",
          "[vtx][shader][input_bounds]") {
    const std::vector<Attribute> varyings = LegacyVaryings();
    const std::size_t fit = IR::NUM_GENERICS - varyings.size();
    // Without a store of fog, the header can still say that there's one, for indexed stores. Then
    // fog has a generic that no store sets.
    for (const auto& [generics, fog] :
         {std::pair{fit, true}, {fit + 1, true}, {fit + 1, false}, {IR::NUM_GENERICS, true}}) {
        CAPTURE(generics, fog);
        OneBlock vertex{VtxShader::Stage::VertexB};
        const auto store = [&](Attribute attribute) {
            vertex.ir.SetAttribute(attribute, vertex.ir.Imm32(0.5f), vertex.ir.Imm32(0));
            vertex.program.info.stores.Set(attribute);
        };
        for (std::size_t i = 0; i < generics; ++i) {
            store(Attribute::Generic0X + i * 4);
        }
        for (const Attribute varying : varyings) {
            if (fog || varying != Attribute::FogCoordinate) {
                store(varying);
            }
        }
        vertex.program.info.stores.Set(Attribute::FogCoordinate);
        VtxShader::RuntimeInfo first{};
        first.previous_stage_stores.mask.set();
        VtxShader::Maxwell::ConvertLegacyToGeneric(vertex.program, first);
        const auto& mapping = vertex.program.info.legacy_stores_mapping;
        std::size_t next = generics;
        for (const Attribute varying : varyings) {
            const auto it = mapping.find(varying);
            CHECK((it != mapping.end()) == (next < IR::NUM_GENERICS));
            if (it != mapping.end()) {
                CHECK(it->second == Attribute::Generic0X + next * 4);
            }
            ++next;
        }
        CHECK(vertex.LegacyAccesses() == 0);

        // The next stage reads the last one from its generic, or as a varying that nothing stores.
        OneBlock fragment{VtxShader::Stage::Fragment};
        for (u32 i = 0; i < 4; ++i) {
            fragment.ir.SetFragColor(0, i, fragment.ir.GetAttribute(varyings.back() + i));
            fragment.program.info.loads.Set(varyings.back() + i);
        }
        VtxShader::RuntimeInfo second{};
        second.previous_stage_stores = vertex.program.info.stores;
        second.previous_stage_legacy_stores_mapping = mapping;
        VtxShader::Maxwell::ConvertLegacyToGeneric(fragment.program, second);
        CHECK(fragment.LegacyAccesses() == 0);
        std::vector<float> constants;
        std::vector<Attribute> read;
        for (const IR::Inst& inst : fragment.block.Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::GetAttribute) {
                read.push_back(inst.Arg(0).Attribute());
            } else if (inst.GetOpcode() == IR::Opcode::SetFragColor && inst.Arg(2).IsImmediate()) {
                constants.push_back(inst.Arg(2).F32());
            }
        }
        if (generics == fit) {
            const Attribute given = mapping.at(varyings.back());
            CHECK(read == std::vector{given, given + 1, given + 2, given + 3});
            CHECK(constants.empty());
        } else {
            CHECK(read.empty());
            CHECK(constants == std::vector{0.0f, 0.0f, 0.0f, 1.0f});
        }
    }
}

TEST_CASE("Direct NVN gives a generic to a legacy varying that the previous stage didn't leave out",
          "[vtx][shader][input_bounds]") {
    OneBlock stage{VtxShader::Stage::VertexB};
    stage.ir.SetAttribute(Attribute::Generic0X,
                          stage.ir.GetAttribute(Attribute::ColorFrontDiffuseR), stage.ir.Imm32(0));
    stage.program.info.loads.Set(Attribute::ColorFrontDiffuseR);
    VtxShader::RuntimeInfo runtime_info{};
    SECTION("In the first stage, which has no previous one") {
        runtime_info.previous_stage_stores.mask.set();
    }
    SECTION("When the previous stage stores it without a generic, and has one free") {
        // As a passthrough geometry stage
        runtime_info.previous_stage_stores.Set(Attribute::ColorFrontDiffuseR);
        for (std::size_t i = 0; i + 1 < IR::NUM_GENERICS; ++i) {
            runtime_info.previous_stage_stores.Set(Attribute::Generic0X + i * 4);
        }
    }
    VtxShader::Maxwell::ConvertLegacyToGeneric(stage.program, runtime_info);
    std::vector<Attribute> read;
    for (const IR::Inst& inst : stage.block.Instructions()) {
        if (inst.GetOpcode() == IR::Opcode::GetAttribute) {
            read.push_back(inst.Arg(0).Attribute());
        }
    }
    CHECK(read == std::vector{Attribute::Generic0X});
}
