// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Storage images a program picks from an array with a value found at run time: the module declares
// the array, or the program is refused. The programs are written by hand from the instruction
// encodings.

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {
namespace IR = Shader::IR;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
// Bits 16..18 of every instruction: execute under PT, always.
constexpr u64 Always = 0x70000;

// The handles are eight bytes apart. A table can take the first 16 KiB of its buffer, and at most
// 1024 of them: this one starts where there is room for 16.
constexpr u32 Elements = 16;
constexpr u64 S2rWorkgroupX = 0xF0C8000002570002ULL; // S2R R2, SR_CTAID.X
constexpr u64 ShiftIndex = 0x3848000000370203ULL;    // SHL R3, R2, 3
// LDC.B32 R5, c[0][R3 + table]
constexpr u64 LoadHandle(u64 table) {
    return 0xEF90000000000000ULL | (u64{4} << 48) | (table << 20) | Always | (u64{3} << 8) | 5;
}
constexpr u64 ShortTable = 0x3F80;

// The surface instructions take the handle in R5, coordinates in R0 and R1, and R4 as their data
// or destination register.
constexpr u64 Image2D = u64{3} << 33;
constexpr u64 ImageBuffer = u64{1} << 33;
constexpr u64 Bindless = (u64{5} << 39) | Always;
constexpr u64 SuldD = 0xEB00000000000000ULL | (u64{1} << 52) | Bindless | (u64{4} << 20) | 4;
constexpr u64 SustD = 0xEB20000000000000ULL | (u64{1} << 52) | Bindless | (u64{4} << 20) | 4;
constexpr u64 SustP = 0xEB20000000000000ULL | Bindless | (u64{0xF} << 20) | 4;
constexpr u64 SuldP = 0xEB00000000000000ULL | Bindless | (u64{0xF} << 20) | 4;
constexpr u64 SuatomAdd = 0xEA00000000000000ULL | (u64{1} << 54) | Bindless | (u64{2} << 20) | 4;

// STS.B32 [RZ], R<data>
constexpr u64 StsB32(u32 data) {
    return 0xEF58000000000000ULL | (u64{4} << 48) | Always | (u64{255} << 8) | data;
}

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(
        const std::vector<u64>& instructions, Shader::Stage stage_ = Shader::Stage::Compute,
        Shader::TexturePixelFormat format_ = Shader::TexturePixelFormat::R32_UINT)
        : format{format_} {
        stage = stage_;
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
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return format;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return format == Shader::TexturePixelFormat::R32_UINT;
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
    Shader::TexturePixelFormat format;
};

// EDEN_STORAGE_IMAGE_TEST_OUTPUT=<dir>: write the modules for spirv-val.
void Dump(const std::vector<u32>& words, std::string_view name) {
    const char* const directory{std::getenv("EDEN_STORAGE_IMAGE_TEST_OUTPUT")};
    if (!directory) {
        return;
    }
    std::filesystem::create_directories(directory);
    std::ofstream file{std::filesystem::path{directory} / (std::string{name} + ".spv"),
                       std::ios::binary};
    file.write(reinterpret_cast<const char*>(words.data()),
               static_cast<std::streamsize>(words.size() * sizeof(u32)));
    REQUIRE(file.good());
}

/// A host that can index storage image arrays, and has room for this one.
Shader::HostTranslateInfo Host() {
    Shader::HostTranslateInfo host{};
    host.support_storage_image_arrays = true;
    host.support_storage_image_extended_formats = true;
    host.max_per_stage_descriptor_storage_images = Elements;
    return host;
}

std::vector<u32> Emit(const std::vector<u64>& instructions, const Shader::HostTranslateInfo& host,
                      Shader::TexturePixelFormat format) {
    HandWrittenEnvironment env{instructions, Shader::Stage::Compute, format};
    Shader::ObjectPool<IR::Inst> inst_pool{8192};
    Shader::ObjectPool<IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    IR::Program program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host);
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_typeless_image_loads = !host.needs_typeless_read_formats;
    profile.support_storage_image_array_nonuniform_indexing = true;
    Shader::Backend::Bindings bindings;
    return Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
}

std::vector<u32> Emit(u64 access, const Shader::HostTranslateInfo& host, u64 table = ShortTable,
                      bool store_result = true) {
    return Emit({S2rWorkgroupX, ShiftIndex, LoadHandle(table), StsB32(5), access,
                 store_result ? StsB32(4) : Exit, Exit},
                host, Shader::TexturePixelFormat::R32_UINT);
}

struct Instruction {
    spv::Op opcode;
    std::span<const u32> operands;
};

std::vector<Instruction> Instructions(std::span<const u32> words) {
    std::vector<Instruction> result;
    for (std::size_t at = 5; at < words.size();) {
        const u32 count = words[at] >> 16;
        REQUIRE(count != 0);
        REQUIRE(at + count <= words.size());
        result.push_back(
            {static_cast<spv::Op>(words[at] & 0xFFFF), words.subspan(at + 1, count - 1)});
        at += count;
    }
    return result;
}

} // Anonymous namespace

TEST_CASE("A storage image picked at run time comes from a declared array",
          "[shader][spirv][image_arrays]") {
    struct Form {
        const char* name;
        u64 access;
        bool read_formats;
    };
    const Form forms[]{
        {"array_suld_d", SuldD | Image2D, false},
        {"array_sust_d", SustD | Image2D, false},
        {"array_suld_p", SuldP | Image2D, false},
        {"array_suld_p_read_format", SuldP | Image2D, true},
    };
    for (const Form& form : forms) {
        INFO(form.name);
        Shader::HostTranslateInfo host{Host()};
        host.needs_typeless_read_formats = form.read_formats;
        const std::vector<u32> words{Emit(form.access, host)};
        Dump(words, form.name);
        const std::vector<Instruction> module{Instructions(words)};

        std::map<u32, u32> constants;
        std::map<u32, u32> lengths;  // Of the arrays of storage images, by type
        std::map<u32, u32> pointees; // By pointer type
        std::map<u32, bool> storage_images;
        std::map<u32, u32> variables; // The length of the array a variable holds
        std::size_t capabilities = 0;
        std::size_t picks = 0;
        for (const auto& [opcode, operands] : module) {
            switch (opcode) {
            case spv::Op::OpCapability:
                capabilities += operands[0] == spv::CapabilityStorageImageArrayDynamicIndexing;
                break;
            case spv::Op::OpConstant:
                constants[operands[1]] = operands[2];
                break;
            case spv::Op::OpTypeImage:
                storage_images[operands[0]] = operands[6] == 2;
                break;
            case spv::Op::OpTypeArray:
                if (storage_images[operands[1]]) {
                    lengths[operands[0]] = constants[operands[2]];
                }
                break;
            case spv::Op::OpTypePointer:
                pointees[operands[0]] = operands[2];
                break;
            case spv::Op::OpVariable:
                if (lengths.contains(pointees[operands[0]])) {
                    variables[operands[1]] = lengths[pointees[operands[0]]];
                }
                break;
            case spv::Op::OpAccessChain:
                if (variables.contains(operands[2])) {
                    ++picks;
                    CHECK(storage_images[pointees[operands[0]]]);
                    CHECK_FALSE(constants.contains(operands[3]));
                }
                break;
            default:
                break;
            }
        }
        CHECK(capabilities == 1);
        REQUIRE(variables.size() == 1);
        CHECK(variables.begin()->second == Elements);
        CHECK(picks == 1);
    }
}

TEST_CASE("A storage image array the host can't take is refused", "[shader][spirv][image_arrays]") {
    REQUIRE_NOTHROW(Emit(SustD | Image2D, Host()));
    Shader::HostTranslateInfo host{Host()};
    SECTION("no indexing") {
        host.support_storage_image_arrays = false;
    }
    SECTION("fewer images in a stage") {
        host.max_per_stage_descriptor_storage_images = Elements - 1;
    }
    SECTION("fewer images in a set") {
        host.max_descriptor_set_storage_images = Elements - 1;
    }
    CHECK_THROWS_AS(Emit(SustD | Image2D, host), Shader::NotImplementedException);
}

TEST_CASE("A storage image array counts against a stage's resources with the rest",
          "[shader][spirv][image_arrays]") {
    Shader::HostTranslateInfo host{Host()};
    host.max_per_stage_descriptor_storage_images = 1024;
    // The constant buffer with the handles, and the longest array
    host.max_per_stage_resources = 1 + 1024;
    CHECK_NOTHROW(Emit(SustD | Image2D, host, 0));
    host.max_per_stage_resources = 1024;
    CHECK_THROWS_AS(Emit(SustD | Image2D, host, 0), Shader::NotImplementedException);
}

TEST_CASE("An array only a dropped read used becomes a single storage image",
          "[shader][spirv][image_arrays]") {
    // No room for an array, and no indexing
    Shader::HostTranslateInfo host{Host()};
    host.support_storage_image_arrays = false;
    host.max_per_stage_descriptor_storage_images = 1;
    for (const u64 access : {SuldD | Image2D, SuldD | ImageBuffer}) {
        CAPTURE(access);
        CHECK_THROWS_AS(Emit(access, host), Shader::NotImplementedException);
        const std::vector<u32> words{Emit(access, host, ShortTable, false)};
        Dump(words, access == (SuldD | Image2D) ? "unused_image" : "unused_buffer");
        std::size_t images = 0;
        for (const auto& [opcode, operands] : Instructions(words)) {
            images += opcode == spv::Op::OpTypeImage && operands[6] == 2 ? 1 : 0;
            CHECK(opcode != spv::Op::OpImageRead);
            CHECK((opcode != spv::Op::OpCapability ||
                   operands[0] != spv::CapabilityStorageImageArrayDynamicIndexing));
        }
        CHECK(images == 1);
    }
}

TEST_CASE("An array read as zeros for want of a format becomes a single storage image",
          "[shader][spirv][image_arrays]") {
    // No reads without a format, no room for an array, and no indexing
    Shader::HostTranslateInfo host{Host()};
    host.needs_typeless_read_formats = true;
    host.support_storage_image_arrays = false;
    host.max_per_stage_descriptor_storage_images = 1;
    const auto emit = [&](u64 first, u64 second, Shader::TexturePixelFormat format) {
        return Emit({S2rWorkgroupX, ShiftIndex, LoadHandle(ShortTable), StsB32(5), first, StsB32(4),
                     second, Exit},
                    host, format);
    };
    // The host has a storage format to declare for the first, and none for the second
    constexpr auto Declared = Shader::TexturePixelFormat::R32_UINT;
    constexpr auto Undeclared = Shader::TexturePixelFormat::B5G6R5_UNORM;
    struct Form {
        const char* name;
        u64 access;
        Shader::TexturePixelFormat format;
    };
    const Form forms[]{
        {"zeros_image", SuldP | Image2D, Undeclared},
        {"zeros_buffer", SuldP | ImageBuffer, Declared},
    };
    for (const Form& form : forms) {
        INFO(form.name);
        std::vector<u32> words;
        REQUIRE_NOTHROW(words = emit(form.access, Exit, form.format));
        Dump(words, form.name);
        std::size_t images = 0;
        for (const auto& [opcode, operands] : Instructions(words)) {
            images += opcode == spv::Op::OpTypeImage && operands[6] == 2 ? 1 : 0;
            CHECK(opcode != spv::Op::OpImageRead);
            CHECK((opcode != spv::Op::OpCapability ||
                   operands[0] != spv::CapabilityStorageImageArrayDynamicIndexing));
        }
        CHECK(images == 1);
    }
    // Reads with a format, in the instruction or declared for it, and writes do use the array
    CHECK_THROWS_AS(emit(SuldP | Image2D, Exit, Declared), Shader::NotImplementedException);
    CHECK_THROWS_AS(emit(SuldD | Image2D, Exit, Undeclared), Shader::NotImplementedException);
    CHECK_THROWS_AS(emit(SuldD | ImageBuffer, Exit, Declared), Shader::NotImplementedException);
    CHECK_THROWS_AS(emit(SuldP | Image2D, SustP | Image2D, Undeclared),
                    Shader::NotImplementedException);
    CHECK_THROWS_AS(emit(SuldP | ImageBuffer, SustP | ImageBuffer, Declared),
                    Shader::NotImplementedException);
    // A host that reads without a format does use it too
    host.needs_typeless_read_formats = false;
    CHECK_THROWS_AS(emit(SuldP | Image2D, Exit, Undeclared), Shader::NotImplementedException);
    CHECK_THROWS_AS(emit(SuldP | ImageBuffer, Exit, Declared), Shader::NotImplementedException);
}

TEST_CASE("The storage image arrays of joined vertex programs count together",
          "[shader][spirv][image_arrays]") {
    // LDC.B32 R2, c[0][16]: the index
    constexpr u64 LoadIndex =
        0xEF90000000000000ULL | (u64{4} << 48) | (u64{16} << 20) | Always | (u64{255} << 8) | 2;
    Shader::HostTranslateInfo host{Host()};
    host.ApplyDescriptorLimitPolicy();
    Shader::ObjectPool<IR::Inst> inst_pool{8192};
    Shader::ObjectPool<IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    const auto program = [](u64 table) {
        return std::vector<u64>{LoadIndex, ShiftIndex, LoadHandle(table), SustD | Image2D, Exit};
    };
    // 16 images and the last 8 of the same table: each half has room, both together don't
    HandWrittenEnvironment env_a{program(ShortTable), Shader::Stage::VertexA};
    HandWrittenEnvironment env_b{program(ShortTable + 64), Shader::Stage::VertexB};
    Shader::Maxwell::Flow::CFG cfg_a{env_a, flow_pool, 0};
    Shader::Maxwell::Flow::CFG cfg_b{env_b, flow_pool, 0};
    IR::Program vertex_a{
        Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env_a, cfg_a, host)};
    IR::Program vertex_b{
        Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env_b, cfg_b, host)};
    IR::Program joined{Shader::Maxwell::MergeDualVertexPrograms(vertex_a, vertex_b, env_b, host)};
    REQUIRE(joined.info.image_descriptors.size() == 2);
    CHECK_THROWS_AS(Shader::Optimization::CheckStorageImageArrays(joined, host),
                    Shader::NotImplementedException);
    Shader::HostTranslateInfo larger{host};
    larger.max_per_stage_descriptor_storage_images = Elements + Elements / 2;
    CHECK_NOTHROW(Shader::Optimization::CheckStorageImageArrays(joined, larger));
    CHECK(joined.info.image_descriptors[0].count == Elements);
    CHECK(joined.info.image_descriptors[1].count == Elements / 2);
}

TEST_CASE("Arrays of storage texel buffers and atomics on arrays are refused",
          "[shader][spirv][image_arrays]") {
    CHECK_THROWS_AS(Emit(SustD | ImageBuffer, Host()), Shader::NotImplementedException);
    CHECK_THROWS_AS(Emit(SuldD | ImageBuffer, Host()), Shader::NotImplementedException);
    CHECK_THROWS_AS(Emit(SuatomAdd | Image2D, Host()), Shader::NotImplementedException);
}
