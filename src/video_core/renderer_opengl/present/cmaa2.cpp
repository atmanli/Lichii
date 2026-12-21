// SPDX-FileCopyrightText: Copyright (c) 2018 Intel Corporation
// SPDX-FileCopyrightText: Copyright (c) 2021 Pascal Gilcher
// SPDX-License-Identifier: Apache-2.0
// Modified for Lichii's OpenGL presentation pipeline.

#include "common/common_types.h"
#include "common/div_ceil.h"
#include "video_core/host_shaders/cmaa2_apply_frag.h"
#include "video_core/host_shaders/cmaa2_edge_detect_comp.h"
#include "video_core/host_shaders/cmaa2_process_comp.h"
#include "video_core/host_shaders/fxaa_vert.h"
#include "video_core/renderer_opengl/gl_shader_manager.h"
#include "video_core/renderer_opengl/gl_shader_util.h"
#include "video_core/renderer_opengl/present/cmaa2.h"

namespace OpenGL {

CMAA2::CMAA2(u32 width_, u32 height_) : width(width_), height(height_) {
    edge_detect_program = CreateProgram(HostShaders::CMAA2_EDGE_DETECT_COMP, GL_COMPUTE_SHADER);
    process_program = CreateProgram(HostShaders::CMAA2_PROCESS_COMP, GL_COMPUTE_SHADER);
    vertex_program = CreateProgram(HostShaders::FXAA_VERT, GL_VERTEX_SHADER);
    apply_program = CreateProgram(HostShaders::CMAA2_APPLY_FRAG, GL_FRAGMENT_SHADER);

    const auto set_texture_parameters = [](GLuint texture) {
        glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTextureParameteri(texture, GL_TEXTURE_BASE_LEVEL, 0);
        glTextureParameteri(texture, GL_TEXTURE_MAX_LEVEL, 0);
    };

    edges_texture.Create(GL_TEXTURE_2D);
    glTextureStorage2D(edges_texture.handle, 1, GL_R8, width, height);
    set_texture_parameters(edges_texture.handle);

    for (OGLTexture& texture : deferred_textures) {
        texture.Create(GL_TEXTURE_2D);
        glTextureStorage2D(texture.handle, 1, GL_RGBA16F, width, height);
        set_texture_parameters(texture.handle);
    }

    output_texture.Create(GL_TEXTURE_2D);
    glTextureStorage2D(output_texture.handle, 1, GL_RGBA16F, width, height);
    set_texture_parameters(output_texture.handle);
    framebuffer.Create();
    glNamedFramebufferTexture(framebuffer.handle, GL_COLOR_ATTACHMENT0, output_texture.handle, 0);
}

CMAA2::~CMAA2() = default;

GLuint CMAA2::Draw(ProgramManager& program_manager, GLuint input_texture) {
    constexpr u32 edge_tile_size = 28;
    constexpr u32 process_tile_size = 16;
    constexpr std::array<f32, 4> clear_color{};

    glBindTextureUnit(0, input_texture);
    glBindImageTexture(1, edges_texture.handle, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R8);
    program_manager.BindComputeProgram(edge_detect_program.handle);
    glDispatchCompute(Common::DivCeil(width, edge_tile_size),
                      Common::DivCeil(height, edge_tile_size), 1);
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);

    for (const OGLTexture& texture : deferred_textures) {
        glClearTexImage(texture.handle, 0, GL_RGBA, GL_FLOAT, clear_color.data());
    }

    glBindTextureUnit(0, input_texture);
    glBindTextureUnit(1, edges_texture.handle);
    for (u32 i = 0; i < deferred_textures.size(); ++i) {
        glBindImageTexture(2 + i, deferred_textures[i].handle, 0, GL_FALSE, 0, GL_WRITE_ONLY,
                           GL_RGBA16F);
    }
    program_manager.BindComputeProgram(process_program.handle);
    glDispatchCompute(Common::DivCeil(width, process_tile_size),
                      Common::DivCeil(height, process_tile_size), 1);
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer.handle);
    glBindTextureUnit(0, deferred_textures[0].handle);
    glBindTextureUnit(1, deferred_textures[1].handle);
    glBindTextureUnit(2, deferred_textures[2].handle);
    glBindTextureUnit(3, deferred_textures[3].handle);
    glFrontFace(GL_CCW);
    program_manager.BindPresentPrograms(vertex_program.handle, apply_program.handle);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFrontFace(GL_CW);
    return output_texture.handle;
}

} // namespace OpenGL
