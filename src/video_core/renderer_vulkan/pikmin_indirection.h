// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/ir/modifiers.h"

namespace Vulkan {

// The brick scatter kernel reads xyz from a linear table and stores a uint4 in a volume.
// Its handles come from storage, so TexturePass cannot inspect the TIC at translation time.
inline bool FixPikminIndirection(Shader::IR::Program& program, u64 title, u64 hash) {
    namespace IR = Shader::IR;
    using Shader::TextureType;
    auto& info = program.info;
    if (title != 0x0400B7C00933A000ULL || hash != 0xf64cf7bd9e54f57eULL ||
        program.workgroup_size != std::array{64U, 1U, 1U} ||
        info.texture_descriptors.size() != 1 || info.image_descriptors.size() != 1 ||
        !info.texture_buffer_descriptors.empty() || !info.image_buffer_descriptors.empty()) {
        return false;
    }
    const auto& src = info.texture_descriptors.front();
    auto& dst = info.image_descriptors.front();
    if (src.type != TextureType::Color1D || src.count != 1 || src.handle_program == ~0U ||
        src.is_depth || src.is_multisample || dst.type != TextureType::Color3D ||
        dst.count != 1 || !dst.is_written || dst.is_read || dst.handle_program == ~0U) {
        return false;
    }
    std::array<IR::Inst*, 3> loads{};
    size_t count{};
    for (auto* block : program.blocks) {
        for (auto& inst : *block) {
            if (inst.GetOpcode() == IR::Opcode::ImageFetch) {
                if (count == loads.size() || inst.Flags<IR::TextureInstInfo>().type != TextureType::Color1D) {
                    return false;
                }
                loads[count++] = &inst;
            }
        }
    }
    if (count != loads.size()) {
        return false;
    }
    info.texture_buffer_descriptors.push_back({
        .count = 1,
        .size_shift = src.size_shift,
        .handle_program = src.handle_program,
        .is_integer = true,
    });
    info.texture_descriptors.clear();
    dst.is_integer = true;
    for (auto* load : loads) {
        auto flags = load->Flags<IR::TextureInstInfo>();
        flags.type.Assign(TextureType::Buffer);
        flags.is_integer.Assign(1);
        load->SetFlags(flags);
    }
    return true;
}

// The grid builder reads float4 light parameters. The compacting kernel reads
// uint links and cell heads. Both write unsigned indices into linear buffers.
inline bool FixPikminLightGrid(Shader::IR::Program& program, u64 title, u64 hash) {
    namespace IR = Shader::IR;
    using Shader::TextureType;
    const bool compact = hash == 0xef0e9ae2318883f1ULL;
    auto& info = program.info;
    if (title != 0x0400B7C00933A000ULL || (!compact && hash != 0x276ece633cf8e70eULL) ||
        program.workgroup_size != std::array{4U, 4U, 4U} ||
        info.texture_descriptors.empty() || !info.texture_buffer_descriptors.empty() ||
        !info.image_descriptors.empty() || info.image_buffer_descriptors.empty()) {
        return false;
    }
    for (const auto& src : info.texture_descriptors) {
        if (src.type != TextureType::Color1D || src.count != 1 || src.handle_program == ~0U ||
            src.is_depth || src.is_multisample || src.has_secondary) {
            return false;
        }
    }
    for (const auto& dst : info.image_buffer_descriptors) {
        if (dst.count != 1 || dst.handle_program == ~0U) {
            return false;
        }
    }
    std::array<IR::Inst*, 8> loads{};
    size_t count{};
    for (auto* block : program.blocks) {
        for (auto& inst : *block) {
            if (inst.GetOpcode() != IR::Opcode::ImageFetch) {
                continue;
            }
            const auto flags = inst.Flags<IR::TextureInstInfo>();
            if (flags.type != TextureType::Color1D || count >= loads.size() ||
                flags.descriptor_index.Value() >= info.texture_descriptors.size()) {
                return false;
            }
            loads[count++] = &inst;
        }
    }
    if (compact ? (count != 4 && count != 8) : count != 2) {
        return false;
    }
    for (const auto& src : info.texture_descriptors) {
        info.texture_buffer_descriptors.push_back({
            .count = 1,
            .size_shift = src.size_shift,
            .handle_program = src.handle_program,
            .is_integer = compact,
        });
    }
    info.texture_descriptors.clear();
    for (auto& dst : info.image_buffer_descriptors) {
        dst.is_integer = true;
    }
    for (size_t i = 0; i < count; ++i) {
        auto flags = loads[i]->Flags<IR::TextureInstInfo>();
        flags.type.Assign(TextureType::Buffer);
        flags.is_integer.Assign(compact ? 1 : 0);
        loads[i]->SetFlags(flags);
    }
    return true;
}

// Capsule shadows use a mix of 1D fetches from linear data and two real depth
// textures. Keep the latter in the sampled-image list with their indices remapped.
inline bool FixPikminCapsules(Shader::IR::Program& program, u64 title, u64 hash) {
    namespace IR = Shader::IR;
    using Shader::TextureType;
    auto& info = program.info;
    if (title != 0x0400B7C00933A000ULL || hash != 0x0f019630a6497149ULL ||
        program.workgroup_size != std::array{8U, 8U, 1U} ||
        !info.texture_buffer_descriptors.empty() || info.image_descriptors.size() != 1 ||
        info.image_descriptors.front().type != TextureType::Color2D ||
        !info.image_descriptors.front().is_written || info.image_buffer_descriptors.size() != 1) {
        return false;
    }
    Shader::Optimization::JoinedDescriptors remap;
    Shader::TextureDescriptors depth;
    Shader::TextureBufferDescriptors capsules;
    for (const auto& src : info.texture_descriptors) {
        remap.textures.push_back(static_cast<u32>(depth.size()));
        remap.texture_buffers.push_back(static_cast<u32>(capsules.size()));
        if (src.type == TextureType::Color2D) {
            depth.push_back(src);
        } else if (src.type == TextureType::Color1D && src.handle_program != ~0U &&
                   src.count == 1 && !src.has_secondary && !src.is_multisample && !src.is_depth) {
            capsules.push_back({.count = 1, .size_shift = src.size_shift,
                                .handle_program = src.handle_program});
        } else {
            return false;
        }
    }
    if (depth.size() != 2 || capsules.size() != 5) {
        return false;
    }
    std::vector<IR::Inst*> loads;
    for (auto* block : program.post_order_blocks) {
        for (auto& inst : *block) {
            if (inst.GetOpcode() != IR::Opcode::ImageFetch) {
                continue;
            }
            const auto flags = inst.Flags<IR::TextureInstInfo>();
            const u32 index = flags.descriptor_index.Value();
            if (flags.type != TextureType::Color1D || index >= info.texture_descriptors.size() ||
                info.texture_descriptors[index].type != TextureType::Color1D) {
                return false;
            }
            loads.push_back(&inst);
        }
    }
    if (loads.empty()) {
        return false;
    }
    for (auto* inst : loads) {
        auto flags = inst->Flags<IR::TextureInstInfo>();
        flags.type.Assign(TextureType::Buffer);
        inst->SetFlags(flags);
    }
    info.texture_buffer_descriptors = std::move(capsules);
    info.texture_descriptors = std::move(depth);
    info.image_buffer_descriptors.front().is_integer = true;
    Shader::Optimization::RemapTextureDescriptors(program, remap);
    return true;
}

} // namespace Vulkan
