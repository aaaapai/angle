//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// DynamicOpaqueIndexing.h: Helpers and a pass to make opaque array indexing constant.
//

#ifndef COMPILER_TRANSLATOR_TREEOPS_DYNAMICOPAQUEINDEXING_H_
#define COMPILER_TRANSLATOR_TREEOPS_DYNAMICOPAQUEINDEXING_H_

#include "common/angleutils.h"

namespace sh
{

class TCompiler;
class TDiagnostics;
class TIntermBlock;
class TIntermTyped;
class TSymbolTable;
class TType;

// Returns true if a dynamic index into this array must not be left for the backends.  This
// includes opaque arrays and the special built-in arrays whose indexing the backends cannot lower.
bool IsIndexBaseUnsupportedByBackend(const TType &type);

// Convenience overload for an already parsed index expression.
bool IsIndexExprUnsupportedByBackend(TIntermTyped *base, TIntermTyped *index);

// Rewrites every remaining dynamic index that |IsIndexBaseUnsupportedByBackend| rejects into an
// if/else dispatch over constant indices.  Returns false and reports a compile error if any
// occurrence cannot be rewritten safely.
[[nodiscard]] bool LowerDynamicOpaqueIndexing(TCompiler *compiler,
                                              TIntermBlock *root,
                                              TSymbolTable *symbolTable,
                                              TDiagnostics *diagnostics);

}  // namespace sh

#endif  // COMPILER_TRANSLATOR_TREEOPS_DYNAMICOPAQUEINDEXING_H_
