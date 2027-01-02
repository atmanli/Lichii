// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Legacy varyings (colours, fog and fixed function texture coordinates) are given the generics a
// stage doesn't use. When none is free they are left out: the store is dropped, and a load gives
// what a varying that nothing stores does. The programs are written by hand from the instruction
// encodings.

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/program_header.h"
#include "shader_recompiler/runtime_info.h"

namespace {

using Shader::Stage;
using Shader::IR::Attribute;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 PT = 7ULL << 16;
constexpr u64 RZ = 255;

// AST.32 a[attribute], src, and ALD.32 dest, a[attribute]
constexpr u64 StoreAttribute(Attribute attribute, u64 src) {
    return 0xEFF0000000000000ULL | RZ << 39 | static_cast<u64>(attribute) * 4 << 20 | PT | RZ << 8 |
           src;
}
constexpr u64 LoadAttribute(Attribute attribute, u64 dest) {
    return 0xEFD8000000000000ULL | RZ << 39 | static_cast<u64>(attribute) * 4 << 20 | PT | RZ << 8 |
           dest;
}

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(Stage stage_, const std::vector<u64>& instructions) {
        stage = stage_;
        start_address = 0;
        code_base = sizeof(Shader::ProgramHeader);
        sph.common0.sph_type.Assign(1);
        sph.common0.shader_type.Assign(stage == Stage::TessellationEval ? 3 : 1);
        u32 address = code_base;
        for (std::size_t next = 0; next < instructions.size(); address += sizeof(u64)) {
            code.push_back(address % 32 == 0 ? Sched : instructions[next++]);
        }
    }

    u32 CfgOffset() const {
        return code_base;
    }

    u64 ReadInstruction(u32 address) override {
        const std::size_t index = (address - code_base) / sizeof(u64);
        return address >= code_base && index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
    u32 code_base{};
};

struct Translation {
    explicit Translation(Stage stage, const std::vector<u64>& instructions)
        : env{stage, instructions} {
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, env.CfgOffset()};
        program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                    Shader::HostTranslateInfo{});
    }

    HandWrittenEnvironment env;
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::IR::Program program;
};

void EmitSpirv(const char* name, Shader::IR::Program& program,
               const Shader::RuntimeInfo& runtime_info) {
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010600;
    Shader::Backend::Bindings bindings;
    const std::vector<u32> code{
        Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, program, bindings)};
    CHECK(code.size() > 5);
    if (const char* const output_dir{std::getenv("EDEN_LEGACY_VARYINGS_TEST_OUTPUT")}) {
        std::ofstream file{std::filesystem::path{output_dir} / fmt::format("{}.spv", name),
                           std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()),
                   static_cast<std::streamsize>(code.size() * sizeof(u32)));
    }
}

/// The first component of each legacy varying, in the order they are given generics: 4 colours,
/// fog and 10 texture coordinates
std::vector<Attribute> LegacyVaryings() {
    std::vector<Attribute> varyings;
    for (std::size_t i = 0; i < 4; ++i) {
        varyings.push_back(Attribute::ColorFrontDiffuseR + i * 4);
    }
    varyings.push_back(Attribute::FogCoordinate);
    for (std::size_t i = 0; i < Shader::IR::NUM_FIXEDFNCTEXTURE; ++i) {
        varyings.push_back(Attribute::FixedFncTexture0S + i * 4);
    }
    return varyings;
}

/// A vertex shader that stores the first `generics` generics and every legacy varying, or all but
/// fog
std::vector<u64> StoreVaryings(std::size_t generics, bool fog) {
    std::vector<u64> code;
    for (std::size_t i = 0; i < generics; ++i) {
        code.push_back(StoreAttribute(Attribute::Generic0X + i * 4, RZ));
    }
    for (const Attribute varying : LegacyVaryings()) {
        if (fog || varying != Attribute::FogCoordinate) {
            code.push_back(StoreAttribute(varying, RZ));
        }
    }
    code.push_back(Exit);
    return code;
}

/// Accesses of legacy varyings left in the program. The backend can't emit them.
std::size_t LegacyAccesses(const Shader::IR::Program& program) {
    std::size_t count = 0;
    for (const Shader::IR::Block* const block : program.blocks) {
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            const auto opcode = inst.GetOpcode();
            count += (opcode == Shader::IR::Opcode::SetAttribute ||
                      opcode == Shader::IR::Opcode::GetAttribute) &&
                     Shader::IR::IsLegacyAttribute(inst.Arg(0).Attribute());
        }
    }
    return count;
}

} // Anonymous namespace

TEST_CASE("Legacy varyings get generics while there are any, and the rest are left out",
          "[shader][legacy_varyings]") {
    const std::vector<Attribute> varyings = LegacyVaryings();
    const std::size_t fit = Shader::IR::NUM_GENERICS - varyings.size();
    // Without a store of fog, the header can still say that there's one, for indexed stores. Then
    // fog has a generic that no store sets.
    for (const auto& [generics, fog] : {std::pair{fit, true},
                                        {fit + 1, true},
                                        {fit + 1, false},
                                        {Shader::IR::NUM_GENERICS, true}}) {
        CAPTURE(generics, fog);
        Translation vertex{Stage::VertexB, StoreVaryings(generics, fog)};
        vertex.program.info.stores.Set(Attribute::FogCoordinate);
        REQUIRE(vertex.program.info.stores.Legacy());
        Shader::RuntimeInfo first{};
        first.previous_stage_stores.mask.set();
        Shader::Maxwell::ConvertLegacyToGeneric(vertex.program, first);
        const auto& mapping = vertex.program.info.legacy_stores_mapping;
        std::size_t next = generics;
        for (const Attribute varying : varyings) {
            const auto it = mapping.find(varying);
            CHECK((it != mapping.end()) == (next < Shader::IR::NUM_GENERICS));
            if (it != mapping.end()) {
                CHECK(it->second == Attribute::Generic0X + next * 4);
            }
            ++next;
        }
        CHECK(LegacyAccesses(vertex.program) == 0);
        EmitSpirv(fmt::format("vertex_{}{}", generics, fog ? "" : "_no_fog").c_str(),
                  vertex.program, first);

        // The next stage reads what was given a generic from it, and the rest as a varying that
        // nothing stores.
        std::vector<u64> code;
        for (std::size_t i = 0; i < 4; ++i) {
            const Attribute last = varyings.back() + i;
            code.insert(code.end(),
                        {LoadAttribute(last, i), StoreAttribute(Attribute::Generic0X + i, i)});
        }
        code.push_back(Exit);
        Translation next_stage{Stage::TessellationEval, code};
        Shader::RuntimeInfo second{};
        second.previous_stage_stores = vertex.program.info.stores;
        second.previous_stage_legacy_stores_mapping = mapping;
        second.tess_primitive = Shader::TessPrimitive::Triangles;
        Shader::Maxwell::ConvertLegacyToGeneric(next_stage.program, second);
        CHECK(LegacyAccesses(next_stage.program) == 0);
        std::vector<float> constants;
        std::vector<Attribute> read;
        for (const Shader::IR::Block* const block : next_stage.program.blocks) {
            for (const Shader::IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() == Shader::IR::Opcode::GetAttribute) {
                    read.push_back(inst.Arg(0).Attribute());
                }
                if (inst.GetOpcode() == Shader::IR::Opcode::SetAttribute &&
                    inst.Arg(1).IsImmediate()) {
                    constants.push_back(inst.Arg(1).F32());
                }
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
        EmitSpirv(fmt::format("next_{}{}", generics, fog ? "" : "_no_fog").c_str(),
                  next_stage.program, second);
    }
}

TEST_CASE("A stage that reads more legacy varyings than it has free generics reads the rest as 0",
          "[shader][legacy_varyings]") {
    // It loads every generic, and the previous stage stores them all, so none is free.
    std::vector<u64> code;
    for (std::size_t i = 0; i < Shader::IR::NUM_GENERICS; ++i) {
        code.push_back(LoadAttribute(Attribute::Generic0X + i * 4, 0));
        code.push_back(StoreAttribute(Attribute::Generic0X + i * 4, 0));
    }
    code.push_back(LoadAttribute(Attribute::ColorFrontDiffuseR, 0));
    code.push_back(StoreAttribute(Attribute::PositionX, 0));
    code.push_back(Exit);
    Translation translation{Stage::VertexB, code};
    Shader::RuntimeInfo runtime_info{};
    runtime_info.previous_stage_stores.mask.set();
    runtime_info.generic_input_types.fill(Shader::AttributeType::Float);
    Shader::Maxwell::ConvertLegacyToGeneric(translation.program, runtime_info);
    CHECK(LegacyAccesses(translation.program) == 0);
    bool found = false;
    for (const Shader::IR::Block* const block : translation.program.blocks) {
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == Shader::IR::Opcode::SetAttribute &&
                inst.Arg(0).Attribute() == Attribute::PositionX && inst.Arg(1).IsImmediate()) {
                found = true;
                CHECK(inst.Arg(1).F32() == 0.0f);
            }
        }
    }
    CHECK(found);
    EmitSpirv("reads_all", translation.program, runtime_info);
}

TEST_CASE("A stage gives a generic to a legacy varying that the previous one didn't leave out",
          "[shader][legacy_varyings]") {
    Translation translation{Stage::VertexB,
                            {LoadAttribute(Attribute::ColorFrontDiffuseR, 0),
                             StoreAttribute(Attribute::Generic0X, 0), Exit}};
    Shader::RuntimeInfo runtime_info{};
    SECTION("In the first stage, which has no previous one") {
        runtime_info.previous_stage_stores.mask.set();
    }
    SECTION("When the previous stage stores it without a generic, and has one free") {
        // As a passthrough geometry stage
        runtime_info.previous_stage_stores.Set(Attribute::ColorFrontDiffuseR);
        for (std::size_t i = 0; i + 1 < Shader::IR::NUM_GENERICS; ++i) {
            runtime_info.previous_stage_stores.Set(Attribute::Generic0X + i * 4);
        }
    }
    Shader::Maxwell::ConvertLegacyToGeneric(translation.program, runtime_info);
    std::vector<Attribute> read;
    for (const Shader::IR::Block* const block : translation.program.blocks) {
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == Shader::IR::Opcode::GetAttribute) {
                read.push_back(inst.Arg(0).Attribute());
            }
        }
    }
    CHECK(read == std::vector{Attribute::Generic0X});
}
