// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Texel fetches with and without a sample index from one texture slot, translated and emitted as
// SPIR-V. The slot is declared once, as multisampled, so each of its fetches needs a sample. The
// programs are written by hand from the instruction encodings.

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
// The predicate that is always true. With zeros there, an instruction runs only if P0 is set.
constexpr u64 Always = u64{7} << 16;

// MOV Rd, c[0][offset]
constexpr u64 MovCbuf(u32 reg, u32 offset) {
    return 0x4C98000000000000ULL | Always | (0xFULL << 39) | (u64{offset / 4} << 20) | reg;
}

// STS.B32 [address], R<data>
constexpr u64 StsB32(u32 address, u32 data) {
    return 0xEF58000000000000ULL | Always | (u64{4} << 48) | (u64{address} << 20) |
           (u64{255} << 8) | data;
}

// The texture instructions below read all components of the texture at constant buffer offset 8,
// with coordinates from R0 and no sparse predicate.
constexpr u64 Slot = (u64{7} << 51) | (u64{2} << 36) | (0xFULL << 31) | (u64{0} << 8);

// TLD.LL R<dest>, R0, R8, <type>: the level of detail is in R8, then the offsets with AOFFI, then
// the sample index with MS.
struct Fetch {
    bool aoffi;
    bool ms;
};
constexpr u64 Tld(u32 dest, u64 type, Fetch fetch) {
    return 0xDC00000000000000ULL | Always | Slot | (u64{1} << 55) | (u64{fetch.ms} << 50) |
           (u64{fetch.aoffi} << 35) | (type << 28) | (u64{8} << 20) | dest;
}

// TXQ R<dest>, R8, dimensions: the level of detail is in R8.
constexpr u64 Txq(u32 dest) {
    return 0xDF48000000000000ULL | Always | (u64{2} << 36) | (0xFULL << 31) | (u64{1} << 22) |
           (u64{8} << 8) | dest;
}

constexpr u64 Type2D = 2;
constexpr u64 TypeArray2D = 3;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(const std::vector<u64>& instructions, Shader::TextureType texture_type_)
        : texture_type{texture_type_} {
        stage = Shader::Stage::Compute;
        start_address = 0;
        u32 address = 0;
        std::size_t next = 0;
        while (next < instructions.size()) {
            code.push_back(address % 32 == 0 ? Sched : instructions[next++]);
            address += sizeof(u64);
        }
    }

    u64 ReadInstruction(u32 address) override {
        const std::size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return texture_type;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 64;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {32, 1, 1};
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
    Shader::TextureType texture_type;
};

// EDEN_TEXTURE_FETCH_TEST_OUTPUT=<dir>: write the modules for spirv-val.
void Dump(const std::vector<u32>& code, std::string_view name) {
    const char* const directory{std::getenv("EDEN_TEXTURE_FETCH_TEST_OUTPUT")};
    if (!directory) {
        return;
    }
    std::filesystem::create_directories(directory);
    std::ofstream file{std::filesystem::path{directory} / (std::string{name} + ".spv"),
                       std::ios::binary};
    file.write(reinterpret_cast<const char*>(code.data()),
               static_cast<std::streamsize>(code.size() * sizeof(u32)));
    REQUIRE(file.good());
}

// Translates a compute program that loads R0-R2 (coordinates) and R8-R10 (level of detail, offsets
// or sample index) from a constant buffer, runs two texture instructions with results in R12-R15
// and R16-R19, and stores a component of each.
std::vector<u32> Translate(u64 first, u64 second, Shader::TextureType texture_type,
                           std::string_view name) {
    HandWrittenEnvironment env{{MovCbuf(0, 0x10), MovCbuf(1, 0x14), MovCbuf(2, 0x18),
                                MovCbuf(8, 0x20), MovCbuf(9, 0x24), MovCbuf(10, 0x28), first,
                                second, StsB32(0, 12), StsB32(4, 16), Exit},
                               texture_type};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    Shader::IR::Program program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                                    Shader::HostTranslateInfo{});
    // Both instructions read the same slot
    REQUIRE(program.info.texture_descriptors.size() == 1);

    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    Shader::Backend::Bindings bindings;
    std::vector<u32> words = Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
    REQUIRE(words.size() > 5);
    Dump(words, name);
    return words;
}

struct Module {
    // OpTypeImage's MS operand, for the one image type
    std::vector<u32> multisampled;
    // Each fetch's image operands: the mask, then the ids
    std::vector<std::vector<u32>> fetches;
    std::vector<spv::Op> queries;
    std::map<u32, u32> constants;
};

Module Read(const std::vector<u32>& words) {
    Module module;
    for (std::size_t at = 5; at < words.size();) {
        const u32 count = words[at] >> 16;
        REQUIRE(count != 0);
        REQUIRE(at + count <= words.size());
        const auto opcode = static_cast<spv::Op>(words[at] & 0xFFFF);
        const auto operand = [&](u32 index) { return words[at + index]; };
        if (opcode == spv::Op::OpTypeImage) {
            module.multisampled.push_back(operand(6));
        } else if (opcode == spv::Op::OpImageFetch) {
            module.fetches.emplace_back(words.begin() + at + 5, words.begin() + at + count);
        } else if (opcode == spv::Op::OpImageQuerySize || opcode == spv::Op::OpImageQuerySizeLod ||
                   opcode == spv::Op::OpImageQueryLevels) {
            module.queries.push_back(opcode);
        } else if (opcode == spv::Op::OpConstant && count == 4) {
            module.constants[operand(2)] = operand(3);
        }
        at += count;
    }
    return module;
}

constexpr u32 LodMask = static_cast<u32>(spv::ImageOperandsLodMask);
constexpr u32 SampleMask = static_cast<u32>(spv::ImageOperandsSampleMask);

struct ImageCase {
    const char* name;
    u64 type;
    Shader::TextureType texture_type;
};
constexpr std::array ImageCases{
    ImageCase{"2d", Type2D, Shader::TextureType::Color2D},
    ImageCase{"array_2d", TypeArray2D, Shader::TextureType::ColorArray2D},
};

} // Anonymous namespace

TEST_CASE("A fetch without a sample index reads sample 0 of a multisampled slot",
          "[shader][spirv][texture][texture_fetch]") {
    for (const ImageCase& image : ImageCases) {
        for (const bool aoffi : {false, true}) {
            for (const bool indexed_first : {false, true}) {
                const std::string name{std::string{image.name} + (aoffi ? "_aoffi" : "") +
                                       (indexed_first ? "_indexed_first" : "_indexed_second")};
                INFO(name);
                const Module module{
                    Read(Translate(Tld(12, image.type, {.aoffi = aoffi, .ms = indexed_first}),
                                   Tld(16, image.type, {.aoffi = aoffi, .ms = !indexed_first}),
                                   image.texture_type, name))};
                CHECK(module.multisampled == std::vector<u32>{1});
                REQUIRE(module.fetches.size() == 2);
                for (const std::vector<u32>& operands : module.fetches) {
                    REQUIRE(operands.size() == 2);
                    CHECK(operands[0] == SampleMask);
                }
                // The plain fetch reads sample 0, the other the index in its register
                const u32 plain{module.fetches[indexed_first ? 1 : 0][1]};
                const u32 indexed{module.fetches[indexed_first ? 0 : 1][1]};
                REQUIRE(module.constants.contains(plain));
                CHECK(module.constants.at(plain) == 0);
                CHECK(!module.constants.contains(indexed));
            }
        }
    }
}

TEST_CASE("Fetches that agree on the sample index keep their operands",
          "[shader][spirv][texture][texture_fetch]") {
    for (const ImageCase& image : ImageCases) {
        for (const bool ms : {false, true}) {
            const std::string name{std::string{image.name} + (ms ? "_both_indexed" : "_plain")};
            INFO(name);
            const Module module{Read(Translate(Tld(12, image.type, {.aoffi = false, .ms = ms}),
                                               Tld(16, image.type, {.aoffi = true, .ms = ms}),
                                               image.texture_type, name))};
            CHECK(module.multisampled == std::vector<u32>{ms ? 1U : 0U});
            REQUIRE(module.fetches.size() == 2);
            for (const std::vector<u32>& operands : module.fetches) {
                REQUIRE(operands.size() == 2);
                CHECK(operands[0] == (ms ? SampleMask : LodMask));
                CHECK(!module.constants.contains(operands[1]));
            }
        }
    }
}

TEST_CASE("A size query of a multisampled slot takes no level of detail",
          "[shader][spirv][texture][texture_fetch]") {
    for (const ImageCase& image : ImageCases) {
        for (const bool query_first : {false, true}) {
            const std::string name{std::string{image.name} +
                                   (query_first ? "_query_first" : "_query_second")};
            INFO(name);
            const u64 fetch{Tld(query_first ? 16 : 12, image.type, {.aoffi = false, .ms = true})};
            const u64 query{Txq(query_first ? 12 : 16)};
            const Module module{
                Read(Translate(query_first ? query : fetch, query_first ? fetch : query,
                               image.texture_type, name))};
            CHECK(module.multisampled == std::vector<u32>{1});
            CHECK(module.queries == std::vector{spv::Op::OpImageQuerySize});
        }
    }
}
