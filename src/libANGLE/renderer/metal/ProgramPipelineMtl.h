//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// ProgramPipelineMtl.h:
//    Defines the class interface for ProgramPipelineMtl, implementing
//    ProgramPipelineImpl for the Metal backend.
//

#ifndef LIBANGLE_RENDERER_METAL_PROGRAMPIPELINEMTL_H_
#define LIBANGLE_RENDERER_METAL_PROGRAMPIPELINEMTL_H_

#include "libANGLE/renderer/ProgramPipelineImpl.h"

namespace rx
{

class ProgramPipelineMtl : public ProgramPipelineImpl
{
  public:
    ProgramPipelineMtl(const gl::ProgramPipelineState &state);
    ~ProgramPipelineMtl() override;

    void destroy(const gl::Context *context) override;

    angle::Result link(const gl::Context *glContext,
                       const gl::ProgramMergedVaryings &mergedVaryings,
                       const gl::ProgramVaryingPacking &varyingPacking) override;
};

}  // namespace rx

#endif  // LIBANGLE_RENDERER_METAL_PROGRAMPIPELINEMTL_H_
