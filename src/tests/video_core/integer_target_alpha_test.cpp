// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

TEST_CASE("Fragments skip the alpha test on integer targets", "[shader][alpha_test]") {
    // o0 = (1, 1, 1, 0.25), kept where alpha is over 0.5
    const auto kills = [](Shader::AttributeType type) {
        Shader::ObjectPool<Shader::IR::Inst> instructions;
        Shader::IR::Block block{instructions};
        Shader::IR::Program program;
        program.stage = Shader::Stage::Fragment;
        program.blocks = {&block};
        program.post_order_blocks = {&block};
        program.syntax_list = {
            {{.block = &block}, Shader::IR::AbstractSyntaxNode::Type::Block},
            {{}, Shader::IR::AbstractSyntaxNode::Type::Return},
        };
        program.info.stores_frag_color[0] = true;
        Shader::IR::IREmitter ir{block};
        ir.Prologue();
        for (u32 component = 0; component < 4; ++component) {
            ir.SetFragColor(0, component, ir.Imm32(component == 3 ? 0.25f : 1.0f));
        }
        ir.Epilogue();

        Shader::Profile profile{};
        profile.supported_spirv = 0x00010600;
        Shader::RuntimeInfo runtime{};
        runtime.alpha_test_func = Shader::CompareFunction::Greater;
        runtime.alpha_test_reference = 0.5f;
        runtime.color_output_types[0] = type;
        Shader::Backend::Bindings bindings{};
        const std::vector<u32> module =
            Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
        std::size_t count = 0;
        for (std::size_t word = 5; word < module.size(); word += module[word] >> 16) {
            REQUIRE((module[word] >> 16) != 0);
            count += static_cast<spv::Op>(module[word] & 0xffffU) == spv::Op::OpKill;
        }
        return count;
    };
    CHECK(kills(Shader::AttributeType::Float) == 1);
    CHECK(kills(Shader::AttributeType::SignedInt) == 0);
    CHECK(kills(Shader::AttributeType::UnsignedInt) == 0);
}
