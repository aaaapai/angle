//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// EmulateDualSourceBlending.h: Emulate GL_EXT_blend_func_extended dual-source blending.
//

#ifndef COMPILER_TRANSLATOR_TREEOPS_SPIRV_EMULATEDUALSOURCEBLENDING_H_
#define COMPILER_TRANSLATOR_TREEOPS_SPIRV_EMULATEDUALSOURCEBLENDING_H_

#include "common/angleutils.h"

namespace sh
{

class DriverUniform;
class TCompiler;
class TIntermBlock;
class TSymbolTable;
struct InputAttachmentMap;

// Emulates GL_EXT_blend_func_extended dual-source blending.
//
// The Vulkan backend may not support the dualSrcBlend feature, in which case the driver cannot
// execute dual-source fragment outputs (SPIR-V Index 1 decorations) nor the SRC1_* blend factors.
//
// The emulation is a real one: the fragment shader is rewritten so that it reads back the
// destination color with subpassLoad() (framebuffer fetch), evaluates the blend equation itself
// and writes the result to the primary color output.  The blend state is communicated through
// driver uniforms so that a single compiled shader can be reused with different blend states.
//
// Returns false if the shader could not be rewritten, in which case the compilation fails with a
// clean error rather than producing SPIR-V the driver cannot execute.
[[nodiscard]] bool EmulateDualSourceBlending(TCompiler *compiler,
                                             TIntermBlock *root,
                                             TSymbolTable *symbolTable,
                                             const DriverUniform *driverUniforms,
                                             InputAttachmentMap *inputAttachmentMapOut);

}  // namespace sh

#endif  // COMPILER_TRANSLATOR_TREEOPS_SPIRV_EMULATEDUALSOURCEBLENDING_H_
