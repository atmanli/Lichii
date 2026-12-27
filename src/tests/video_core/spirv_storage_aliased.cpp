// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <map>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"

namespace {
using namespace Shader;

struct StorageVariables {
    std::map<u32, std::set<u32>> bindings; ///< Storage buffer variables of each binding
    std::set<u32> pointer_parameters;      ///< Function parameters that point to storage buffers
    std::set<u32> aliased;                 ///< Every id decorated Aliased, of any kind
};

/// Two storage buffer descriptors, or an array of `array_size`, read and written as `types`.
StorageVariables Emit(IR::Type types, bool descriptor_aliasing, bool cas_loops = false,
                      u32 array_size = 0) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.info.used_storage_buffer_types = types;
    program.info.uses_int8 = True(types & IR::Type::U8);
    program.info.uses_int64 = True(types & IR::Type::U64);
    program.info.storage_buffers_descriptors = {{0, 0, 1, true}, {0, 0x10, 1, true}};
    for (u32 index = 2; index < array_size; ++index) {
        program.info.storage_buffers_descriptors.push_back({0, index * 0x10, 1, true});
    }
    program.info.storage_buffer_array = array_size != 0;
    // Both helpers that take a storage buffer pointer: the atomics' loop and the one of the 8-bit
    // writes, which needs 8-bit storage access to be missing
    program.info.uses_global_increment = cas_loops;
    program.info.uses_int8 |= cas_loops;
    IR::IREmitter ir{block};
    block.AppendNewInst(IR::Opcode::WriteStorage32, {ir.Imm32(0), ir.Imm32(0x20), ir.Imm32(1)});

    Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.unified_descriptor_binding = true;
    profile.support_descriptor_aliasing = descriptor_aliasing;
    profile.support_int8 = true;
    profile.support_storage_buffer_8bit = !cas_loops;
    profile.support_int64 = true;
    const std::vector<u32> code = Backend::SPIRV::EmitSPIRV(profile, program);

    StorageVariables result;
    std::map<u32, u32> bindings;
    std::set<u32> variables;
    std::set<u32> pointer_types;
    for (size_t offset = 5; offset < code.size();) {
        const u32 size = code[offset] >> 16;
        REQUIRE(size != 0);
        REQUIRE(offset + size <= code.size());
        const auto words = std::span{code}.subspan(offset, size);
        const auto opcode = static_cast<spv::Op>(words[0] & 0xffffU);
        if (opcode == spv::Op::OpDecorate) {
            const auto decoration = static_cast<spv::Decoration>(words[2]);
            if (decoration == spv::Decoration::Aliased) {
                result.aliased.insert(words[1]);
            } else if (decoration == spv::Decoration::Binding) {
                bindings[words[1]] = words[3];
            }
        } else if (opcode == spv::Op::OpVariable &&
                   words[3] == static_cast<u32>(spv::StorageClass::StorageBuffer)) {
            variables.insert(words[2]);
        } else if (opcode == spv::Op::OpTypePointer &&
                   words[2] == static_cast<u32>(spv::StorageClass::StorageBuffer)) {
            pointer_types.insert(words[1]);
        } else if (opcode == spv::Op::OpFunctionParameter && pointer_types.contains(words[1])) {
            result.pointer_parameters.insert(words[2]);
        }
        offset += size;
    }
    for (const u32 variable : variables) {
        REQUIRE(bindings.contains(variable));
        result.bindings[bindings.at(variable)].insert(variable);
    }
    return result;
}
} // Anonymous namespace

TEST_CASE("Storage buffer variables that share a binding are Aliased",
          "[video_core][spirv][storage_aliased]") {
    struct Case {
        IR::Type types;
        size_t variables; ///< Per binding
    };
    // 8-bit accesses declare an unsigned and a signed variable; the 32-bit one is always there
    for (const auto& [types, variables] :
         {Case{IR::Type::U32 | IR::Type::U32x4, 2}, Case{IR::Type::F32, 2}, Case{IR::Type::U8, 3},
          Case{IR::Type::U32 | IR::Type::U64 | IR::Type::U32x2, 3}}) {
        CAPTURE(static_cast<u32>(types));
        const StorageVariables emitted = Emit(types, true);
        REQUIRE(emitted.bindings.size() == 2);
        std::set<u32> all;
        for (const auto& [binding, ids] : emitted.bindings) {
            CAPTURE(binding);
            CHECK(ids.size() == variables);
            all.insert(ids.begin(), ids.end());
        }
        CHECK(emitted.aliased == all);
    }
}

TEST_CASE("Storage buffer variables alone on their binding are not Aliased",
          "[video_core][spirv][storage_aliased]") {
    // The only type in use, and a device that can't alias descriptors
    for (const StorageVariables& emitted :
         {Emit(IR::Type::U32, true),
          Emit(IR::Type::U8 | IR::Type::U32 | IR::Type::F32 | IR::Type::U32x4, false)}) {
        REQUIRE(emitted.bindings.size() == 2);
        for (const auto& [binding, ids] : emitted.bindings) {
            CAPTURE(binding);
            CHECK(ids.size() == 1);
        }
        CHECK(emitted.aliased.empty());
    }
}

TEST_CASE("Storage buffer arrays that share their binding are Aliased",
          "[video_core][spirv][storage_aliased]") {
    // The number of variables doesn't depend on the number of descriptors
    for (const u32 array_size : {2U, 4U}) {
        for (const auto& [types, variables] :
             {std::pair{IR::Type::U32, size_t{1}}, std::pair{IR::Type::U32x4, size_t{2}},
              std::pair{IR::Type::U64 | IR::Type::U32x2, size_t{3}}}) {
            CAPTURE(array_size, static_cast<u32>(types));
            const StorageVariables emitted = Emit(types, true, false, array_size);
            REQUIRE(emitted.bindings.size() == 1);
            const std::set<u32>& ids = emitted.bindings.begin()->second;
            CHECK(ids.size() == variables);
            CHECK(emitted.aliased == (variables > 1 ? ids : std::set<u32>{}));
        }
    }
}

TEST_CASE("Storage buffer pointer parameters are Aliased with the variables",
          "[video_core][spirv][storage_aliased]") {
    for (const bool shared_binding : {true, false}) {
        CAPTURE(shared_binding);
        const StorageVariables emitted =
            Emit(shared_binding ? IR::Type::U32 | IR::Type::U32x4 : IR::Type::U32, true, true);
        REQUIRE(emitted.pointer_parameters.size() == 2);
        for (const u32 parameter : emitted.pointer_parameters) {
            CHECK(emitted.aliased.contains(parameter) == shared_binding);
        }
    }
}
