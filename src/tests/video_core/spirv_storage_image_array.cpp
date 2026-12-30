// SPDX-License-Identifier: GPL-3.0-or-later

// A storage image or texel buffer descriptor that holds more than one element is declared as an
// array: every access selects its element with an access chain, which is invalid on a variable that
// holds a single image. The programs are written by hand: one block with one image read.

#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/abstract_syntax_list.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/modifiers.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {

using Shader::ImageFormat;
using Shader::TextureType;

// EDEN_STORAGE_IMAGE_ARRAY_TEST_OUTPUT=<dir>: write the modules for spirv-val.
void Dump(const std::vector<u32>& code, std::string_view name) {
    const char* const directory{std::getenv("EDEN_STORAGE_IMAGE_ARRAY_TEST_OUTPUT")};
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

// Reads the last element of a descriptor with count elements.
std::vector<u32> Emit(TextureType type, u32 count) {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::IR::Block block{inst_pool};
    Shader::IR::TextureInstInfo info{};
    info.type.Assign(type);
    info.descriptor_index.Assign(0);
    info.image_format.Assign(ImageFormat::R32_UINT);
    Shader::IR::Value coords{u32{0}};
    if (type != TextureType::Buffer) {
        const auto pair{
            block.PrependNewInst(block.end(), Shader::IR::Opcode::CompositeConstructU32x2,
                                 {Shader::IR::Value{u32{0}}, Shader::IR::Value{u32{0}}})};
        coords = Shader::IR::Value{&*pair};
    }
    block.PrependNewInst(block.end(), Shader::IR::Opcode::ImageRead,
                         {Shader::IR::Value{count - 1}, coords}, info.raw);

    Shader::IR::Program program;
    program.stage = Shader::Stage::Fragment;
    program.blocks.push_back(&block);
    program.post_order_blocks.push_back(&block);
    Shader::IR::AbstractSyntaxNode block_node{};
    block_node.type = Shader::IR::AbstractSyntaxNode::Type::Block;
    block_node.data.block = &block;
    Shader::IR::AbstractSyntaxNode return_node{};
    return_node.type = Shader::IR::AbstractSyntaxNode::Type::Return;
    program.syntax_list = {block_node, return_node};
    if (type == TextureType::Buffer) {
        program.info.image_buffer_descriptors = {{
            .format = ImageFormat::R32_UINT,
            .is_read = true,
            .is_integer = true,
            .count = count,
        }};
    } else {
        program.info.image_descriptors = {{
            .type = type,
            .format = ImageFormat::R32_UINT,
            .is_read = true,
            .is_integer = true,
            .count = count,
        }};
    }
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    return Shader::Backend::SPIRV::EmitSPIRV(profile, program);
}

struct Module {
    /// Elements of the array each UniformConstant variable holds, 0 for a single image
    std::vector<u32> images;
    /// Whether each access chain indexes a variable that holds an array
    std::vector<bool> chains;
};

Module Parse(const std::vector<u32>& words) {
    std::map<u32, u32> constants;
    std::map<u32, u32> arrays;
    std::map<u32, u32> pointees;
    std::map<u32, u32> variables;
    Module result;
    for (std::size_t at = 5; at < words.size();) {
        const u32 count = words[at] >> 16;
        REQUIRE(count != 0);
        REQUIRE(at + count <= words.size());
        switch (static_cast<spv::Op>(words[at] & 0xFFFF)) {
        case spv::Op::OpConstant:
            constants[words[at + 2]] = words[at + 3];
            break;
        case spv::Op::OpTypeArray:
            arrays[words[at + 1]] = constants.at(words[at + 3]);
            break;
        case spv::Op::OpTypePointer:
            pointees[words[at + 1]] = words[at + 3];
            break;
        case spv::Op::OpVariable:
            if (static_cast<spv::StorageClass>(words[at + 3]) ==
                spv::StorageClass::UniformConstant) {
                const auto array{arrays.find(pointees.at(words[at + 1]))};
                const u32 elements{array == arrays.end() ? 0 : array->second};
                variables[words[at + 2]] = elements;
                result.images.push_back(elements);
            }
            break;
        case spv::Op::OpAccessChain:
            result.chains.push_back(variables.at(words[at + 3]) != 0);
            break;
        default:
            break;
        }
        at += count;
    }
    return result;
}

} // Anonymous namespace

TEST_CASE("A storage image descriptor of several elements is declared as an array",
          "[shader][spirv][image]") {
    struct Case {
        const char* name;
        TextureType type;
    };
    for (const Case test :
         {Case{"image", TextureType::Color2D}, Case{"buffer", TextureType::Buffer}}) {
        INFO(test.name);
        const std::vector<u32> array{Emit(test.type, 1024)};
        Dump(array, std::string{test.name} + "_array");
        const Module indexed{Parse(array)};
        CHECK(indexed.images == std::vector<u32>{1024});
        CHECK(indexed.chains == std::vector<bool>{true});

        const std::vector<u32> single{Emit(test.type, 1)};
        Dump(single, std::string{test.name} + "_single");
        const Module direct{Parse(single)};
        CHECK(direct.images == std::vector<u32>{0});
        CHECK(direct.chains.empty());
    }
}
