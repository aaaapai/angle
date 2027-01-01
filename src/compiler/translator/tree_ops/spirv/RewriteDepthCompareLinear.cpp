//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// RewriteDepthCompareLinear: Emulate linear filtering of shadow (depth compare) samplers in the
// shader with a 2x2 nearest-tap PCF when the device cannot do hardware linear filtering on depth
// compare samplers.  The Vulkan sampler is forced to nearest in that case; a driver uniform bit
// selects between the emulated PCF result and the plain hardware compare result depending on the
// bound sampler state.
//

#include "compiler/translator/tree_ops/spirv/RewriteDepthCompareLinear.h"

#include <array>

#include "compiler/translator/SymbolTable.h"
#include "compiler/translator/tree_util/DriverUniform.h"
#include "compiler/translator/tree_util/IntermNode_util.h"
#include "compiler/translator/tree_util/IntermTraverse.h"

namespace sh
{
namespace
{
constexpr int kSpirvShaderVersion = 300;

TIntermTyped *MakeFloatVec2(float x, float y)
{
    const std::array<float, 2> values = {x, y};
    return CreateVecNode(values, EbpHigh);
}

TIntermTyped *MakeIntConst(int value)
{
    TConstantUnion *u = new TConstantUnion[1];
    u[0].setIConst(value);
    return new TIntermConstantUnion(u, TType(EbtInt, EbpHigh, EvqConst, 1));
}

class Traverser : public TIntermTraverser
{
  public:
    Traverser(TSymbolTable *symbolTable, const DriverUniform *driverUniform)
        : TIntermTraverser(true, false, false, symbolTable), mDriverUniform(driverUniform)
    {}

    bool visitAggregate(Visit visit, TIntermAggregate *node) override;
    TIntermTyped *buildPCF(TIntermTyped *sampler, TIntermTyped *coord);

  private:
    const DriverUniform *mDriverUniform;
};

TIntermTyped *Traverser::buildPCF(TIntermTyped *sampler, TIntermTyped *coord)
{
    const TType vec2Type(EbtFloat, EbpHigh, EvqTemporary, 2);
    const TType vec3Type(EbtFloat, EbpHigh, EvqTemporary, 3);
    const TSymbolTable &symbolTable = *mSymbolTable;

    auto makeUV = [&]() -> TIntermTyped * { return CreateSwizzle(coord->deepCopy(), 0u, 1u); };
    auto makeRef = [&]() -> TIntermTyped * { return CreateSwizzle(coord->deepCopy(), 2u); };

    // vec2(textureSize(shadowSampler, 0))
    auto makeSize = [&]() -> TIntermTyped *
    {
        TIntermTyped *sizeInt = CreateBuiltInFunctionCallNode(
            "textureSize", {sampler->deepCopy(), MakeIntConst(0)}, symbolTable, kSpirvShaderVersion);
        return TIntermAggregate::CreateConstructor(vec2Type, {sizeInt});
    };

    // st = uv * size - 0.5
    auto makeST = [&]() -> TIntermTyped *
    {
        TIntermTyped *scaled = new TIntermBinary(EOpMul, makeUV(), makeSize());
        return new TIntermBinary(EOpSub, scaled, MakeFloatVec2(0.5f, 0.5f));
    };

    auto makeFloorST = [&]() -> TIntermTyped *
    {
        return CreateBuiltInFunctionCallNode("floor", {makeST()}, symbolTable, kSpirvShaderVersion);
    };

    // Sample the shadow sampler at one texel center offset from the base floor texel.
    auto makeTap = [&](float offsetX, float offsetY) -> TIntermTyped *
    {
        TIntermTyped *texel = new TIntermBinary(EOpAdd, makeFloorST(),
                                                MakeFloatVec2(offsetX, offsetY));
        TIntermTyped *uv = new TIntermBinary(EOpDiv, texel, makeSize());
        TIntermTyped *texCoord = TIntermAggregate::CreateConstructor(vec3Type, {uv, makeRef()});
        return CreateBuiltInFunctionCallNode("texture", {sampler->deepCopy(), texCoord},
                                             symbolTable, kSpirvShaderVersion);
    };

    // Bilinear weight for the low texel on the given axis.
    auto makeWeight = [&](uint32_t axis) -> TIntermTyped *
    {
        TIntermTyped *st = makeST();
        TIntermTyped *fl = makeFloorST();
        return new TIntermBinary(EOpSub, CreateSwizzle(st, axis), CreateSwizzle(fl, axis));
    };

    auto makeMix = [&](TIntermTyped *a, TIntermTyped *b, TIntermTyped *weight) -> TIntermTyped *
    {
        return CreateBuiltInFunctionCallNode("mix", {a, b, weight}, symbolTable,
                                             kSpirvShaderVersion);
    };

    TIntermTyped *c00 = makeTap(0.5f, 0.5f);
    TIntermTyped *c10 = makeTap(1.5f, 0.5f);
    TIntermTyped *c01 = makeTap(0.5f, 1.5f);
    TIntermTyped *c11 = makeTap(1.5f, 1.5f);

    TIntermTyped *top    = makeMix(c00, c10, makeWeight(0));
    TIntermTyped *bottom = makeMix(c01, c11, makeWeight(0));
    return makeMix(top, bottom, makeWeight(1));
}

bool Traverser::visitAggregate(Visit visit, TIntermAggregate *node)
{
    if (node->getOp() != EOpTexture)
    {
        return true;
    }

    const TIntermSequence &arguments = *node->getSequence();
    if (arguments.size() != 2)
    {
        return true;
    }

    const TFunction *function = node->getFunction();
    if (function == nullptr ||
        function->getParam(0)->getType().getBasicType() != EbtSampler2DShadow)
    {
        return true;
    }

    TIntermTyped *coord = arguments[1]->getAsTyped();
    if (coord == nullptr || coord->getType().getBasicType() != EbtFloat ||
        coord->getType().getNominalSize() != 3 || coord->getType().isArray())
    {
        return true;
    }

    TIntermTyped *sampler = arguments[0]->getAsTyped();
    if (sampler == nullptr)
    {
        return true;
    }

    // Replace
    //
    //     texture(shadowSampler, vec3(uv, ref))
    //
    // with
    //
    //     shadowLinearFilter ? <2x2 PCF with nearest taps> : texture(shadowSampler, vec3(uv, ref))
    //
    // When the hardware sampler is nearest (either because the app requested nearest, or because
    // emulateDepthCompareLinear forced it), the driver uniform bit is false and the original
    // hardware compare result is returned directly.
    TIntermTyped *pcf       = buildPCF(sampler, coord);
    TIntermTyped *original  = node->deepCopy();
    TIntermTyped *condition = mDriverUniform->getShadowCompareLinear();
    TIntermTyped *replacement = new TIntermTernary(condition, pcf, original);

    queueReplacement(replacement, OriginalNode::IS_DROPPED);

    // Do not traverse into the replacement.
    return false;
}
}  // anonymous namespace

bool RewriteDepthCompareLinear(TCompiler *compiler,
                               TIntermBlock *root,
                               TSymbolTable *symbolTable,
                               const DriverUniform *driverUniform)
{
    Traverser traverser(symbolTable, driverUniform);
    root->traverse(&traverser);
    return traverser.updateTree(compiler, root);
}
}  // namespace sh
