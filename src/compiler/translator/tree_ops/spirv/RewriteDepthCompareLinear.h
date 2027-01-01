//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// RewriteDepthCompareLinear: Emulate linear filtering of shadow (depth compare) samplers in the
// shader with a 2x2 nearest-tap PCF when hardware linear depth compare filtering is unavailable
// or corrupt.
//

#ifndef COMPILER_TRANSLATOR_TREE_OPS_SPIRV_REWRITEDEPTHCOMPARELINEAR_H_
#define COMPILER_TRANSLATOR_TREE_OPS_SPIRV_REWRITEDEPTHCOMPARELINEAR_H_

#include "compiler/translator/Compiler.h"
#include "compiler/translator/tree_util/DriverUniform.h"

namespace sh
{
bool RewriteDepthCompareLinear(TCompiler *compiler,
                               TIntermBlock *root,
                               TSymbolTable *symbolTable,
                               const DriverUniform *driverUniform);
}  // namespace sh

#endif  // COMPILER_TRANSLATOR_TREE_OPS_SPIRV_REWRITEDEPTHCOMPARELINEAR_H_
