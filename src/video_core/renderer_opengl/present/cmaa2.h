// SPDX-FileCopyrightText: Copyright (c) 2018 Intel Corporation
// SPDX-FileCopyrightText: Copyright (c) 2021 Pascal Gilcher
// SPDX-License-Identifier: Apache-2.0
// Modified for Lichii's OpenGL presentation pipeline.

#pragma once

#include <array>

#include "video_core/renderer_opengl/gl_resource_manager.h"

namespace OpenGL {

class ProgramManager;

class CMAA2 {
public:
    explicit CMAA2(u32 width, u32 height);
    ~CMAA2();

    GLuint Draw(ProgramManager& program_manager, GLuint input_texture);

private:
    u32 width;
    u32 height;
    OGLProgram edge_detect_program;
    OGLProgram process_program;
    OGLProgram vertex_program;
    OGLProgram apply_program;
    OGLFramebuffer framebuffer;
    OGLTexture edges_texture;
    std::array<OGLTexture, 4> deferred_textures;
    OGLTexture output_texture;
};

} // namespace OpenGL
