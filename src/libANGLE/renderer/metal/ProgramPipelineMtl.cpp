//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// ProgramPipelineMtl.cpp:
//    Implements the class methods for ProgramPipelineMtl.
//

#include "libANGLE/renderer/metal/ProgramPipelineMtl.h"

#include "libANGLE/Program.h"
#include "libANGLE/renderer/metal/ContextMtl.h"
#include "libANGLE/renderer/metal/ProgramExecutableMtl.h"

namespace rx
{

ProgramPipelineMtl::ProgramPipelineMtl(const gl::ProgramPipelineState &state)
    : ProgramPipelineImpl(state)
{}

ProgramPipelineMtl::~ProgramPipelineMtl() {}

void ProgramPipelineMtl::destroy(const gl::Context *context) {}

angle::Result ProgramPipelineMtl::link(const gl::Context *glContext,
                                       const gl::ProgramMergedVaryings &mergedVaryings,
                                       const gl::ProgramVaryingPacking &varyingPacking)
{
    ContextMtl *contextMtl                    = mtl::GetImpl(glContext);
    const gl::ProgramExecutable &glExecutable = mState.getExecutable();
    ProgramExecutableMtl *executableMtl       = mtl::GetImpl(&glExecutable);

    // Collect the compiled shaders attached to each stage's separable program. The Metal backend
    // compiles each separable program independently, so the pipeline executable inherits the
    // per-stage translated MSL info from the corresponding program executable.
    gl::ShaderMap<gl::SharedCompiledShaderState> attachedShaders;
    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        attachedShaders[shaderType].reset();
        const gl::Program *program = mState.getShaderProgram(shaderType);
        if (program != nullptr)
        {
            attachedShaders[shaderType] = program->getState().getAttachedShader(shaderType);
        }
    }

    return executableMtl->linkForProgramPipeline(contextMtl, attachedShaders);
}

}  // namespace rx
