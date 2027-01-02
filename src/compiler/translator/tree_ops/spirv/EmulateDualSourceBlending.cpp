//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// EmulateDualSourceBlending.cpp: Emulate GL_EXT_blend_func_extended dual-source blending.
//
// The Vulkan backend may not support the dualSrcBlend feature, in which case the driver cannot
// execute dual-source fragment outputs (SPIR-V Index 1 decorations) nor the SRC1_* blend factors.
//
// This transformation emulates dual-source blending by rewriting the fragment shader:
//
// - The secondary (index == 1) color output is turned into a private global variable.
// - The destination color is read back with subpassLoad() (framebuffer fetch).
// - At the end of the shader, the blend equation is evaluated in the shader and the result is
//   written to the primary color output.
//
// The blend state (factors, equations and the constant color) is communicated through driver
// uniforms, so that a single compiled shader can be used with different blend states.
//

#include "compiler/translator/tree_ops/spirv/EmulateDualSourceBlending.h"

#include "GLSLANG/ShaderLang.h"
#include "common/PackedEnums.h"
#include "compiler/translator/Compiler.h"
#include "compiler/translator/StaticType.h"
#include "compiler/translator/SymbolTable.h"
#include "compiler/translator/spirv/TranslatorSPIRV.h"
#include "compiler/translator/tree_util/DriverUniform.h"
#include "compiler/translator/tree_util/IntermNode_util.h"
#include "compiler/translator/tree_util/IntermTraverse.h"
#include "compiler/translator/tree_util/ReplaceVariable.h"
#include "compiler/translator/tree_util/RunAtTheEndOfShader.h"

namespace sh
{
namespace
{

constexpr const char *kFactorFunctionName   = "ANGLE_dual_source_factor";
constexpr const char *kEquationFunctionName = "ANGLE_dual_source_equation";
constexpr const char *kBlendFunctionName    = "ANGLE_dual_source_blend";
constexpr const char *kSecondaryColorName   = "ANGLE_dual_source_color";
constexpr const char *kSubpassInputName     = "ANGLEFragmentInput";

// The number of valid blend factors.  The values match the values of gl::BlendFactorType, with
// GL_SRC_ALPHA_SATURATE being the last one before the extended ones.
constexpr int kFactorCount = static_cast<int>(gl::BlendFactorType::InvalidEnum);

// The value of gl::BlendFactorType::SrcAlphaSaturate.
constexpr int kSrcAlphaSaturate = static_cast<int>(gl::BlendFactorType::SrcAlphaSaturate);

TIntermSymbol *MakeVariable(TSymbolTable *symbolTable, const char *name, const TType *type)
{
    const TVariable *var =
        new TVariable(symbolTable, ImmutableString(name), type, SymbolType::AngleInternal);
    return new TIntermSymbol(var);
}

TFunction *MakeFunction(TSymbolTable *symbolTable,
                        const char *name,
                        const TType *returnType,
                        const TVector<const TVariable *> &args)
{
    TFunction *function = new TFunction(symbolTable, ImmutableString(name),
                                        SymbolType::AngleInternal, returnType, false);
    for (const TVariable *arg : args)
    {
        function->addParameter(arg);
    }
    return function;
}

TIntermFunctionDefinition *MakeFunctionDefinition(const TFunction *function, TIntermBlock *body)
{
    return new TIntermFunctionDefinition(new TIntermFunctionPrototype(function), body);
}

TIntermTyped *Float(float f)
{
    return CreateFloatNode(f, EbpMedium);
}

// Returns the first element of an array-typed expression, or the expression itself if it is not an
// array.
TIntermTyped *GetFirstElementIfArray(TIntermTyped *var)
{
    TIntermTyped *element = var;
    while (element->getType().isArray())
    {
        element = new TIntermBinary(EOpIndexDirect, element, CreateIndexNode(0));
    }
    return element;
}

class Builder
{
  public:
    Builder(TCompiler *compiler,
            TSymbolTable *symbolTable,
            const DriverUniform *driverUniforms,
            InputAttachmentMap *inputAttachmentMap)
        : mCompiler(compiler),
          mSymbolTable(symbolTable),
          mDriverUniforms(driverUniforms),
          mInputAttachmentMap(inputAttachmentMap)
    {}

    bool build(TIntermBlock *root);

  private:
    bool findColorOutputs(TIntermBlock *root);
    bool convertSecondaryOutputToGlobal(TIntermBlock *root);
    void createSubpassInputVar(TIntermBlock *root);
    void generateFactorFunction();
    void generateEquationFunction();
    void generateBlendFunction();
    void insertGeneratedFunctions(TIntermBlock *root);
    void generateBlendCode(TIntermBlock *blendBlock);
    TIntermTyped *expandToVec4(TIntermTyped *value, const TType &vec4Type);

    TCompiler *mCompiler;
    TSymbolTable *mSymbolTable;
    const DriverUniform *mDriverUniforms;
    InputAttachmentMap *mInputAttachmentMap;

    // The destination color, read back with subpassLoad().
    const TVariable *mSubpassInputVar = nullptr;
    // The primary color output, which receives the blended result.
    const TVariable *mPrimaryOutputVar = nullptr;
    // The secondary (dual-source) color output, and the private global that replaces it.
    const TVariable *mSecondaryOutputVar = nullptr;
    const TVariable *mSecondaryColorVar = nullptr;

    TIntermFunctionDefinition *mFactorFunc   = nullptr;
    TIntermFunctionDefinition *mEquationFunc = nullptr;
    TIntermFunctionDefinition *mBlendFunc    = nullptr;
};

// Finds the primary and secondary color outputs.  Both the ESSL 3.10+ "layout(index = 1) out" form
// and the ESSL 1.00 gl_SecondaryFragColorEXT / gl_SecondaryFragDataEXT built-ins are handled: by
// the time this transformation runs, EmulateFragColorData has turned the latter into ordinary
// fragment outputs with an index of one.
bool Builder::findColorOutputs(TIntermBlock *root)
{
    for (TIntermNode *node : *root->getSequence())
    {
        TIntermDeclaration *asDecl = node->getAsDeclarationNode();
        if (asDecl == nullptr)
        {
            continue;
        }

        // SeparateDeclarations should have already been run.
        ASSERT(asDecl->getSequence()->size() == 1u);

        TIntermSymbol *symbol = asDecl->getSequence()->front()->getAsSymbolNode();
        if (symbol == nullptr)
        {
            continue;
        }

        const TType &type = symbol->getType();

        if (type.getQualifier() != EvqFragmentOut)
        {
            continue;
        }

        const int index = type.getLayoutQualifier().index;
        if (index == 1)
        {
            if (mSecondaryOutputVar != nullptr)
            {
                // Only one dual-source output is supported.
                return false;
            }
            mSecondaryOutputVar = &symbol->variable();
        }
        else if (mPrimaryOutputVar == nullptr ||
                 type.getLayoutQualifier().location == 0)
        {
            // Prefer the output at location zero, which is the one the dual-source blend result is
            // written to.
            mPrimaryOutputVar = &symbol->variable();
        }
    }

    return true;
}

// Turns the secondary color output into a private global variable.  The shader's writes to it are
// redirected to the new variable, which the generated blend code reads back.
bool Builder::convertSecondaryOutputToGlobal(TIntermBlock *root)
{
    const TType &oldType = mSecondaryOutputVar->getType();

    TType *newType = new TType(oldType);
    newType->setQualifier(EvqGlobal);

    // The location of the secondary output is meaningless once it is not a fragment output.
    TLayoutQualifier layoutQualifier = newType->getLayoutQualifier();
    layoutQualifier.location            = -1;
    layoutQualifier.index               = -1;
    newType->setLayoutQualifier(layoutQualifier);

    mSecondaryColorVar = new TVariable(mSymbolTable, ImmutableString(kSecondaryColorName), newType,
                                       SymbolType::AngleInternal);

    return ReplaceVariable(mCompiler, root, mSecondaryOutputVar, mSecondaryColorVar);
}

// Creates the subpass input variable used to read back the destination color.
void Builder::createSubpassInputVar(TIntermBlock *root)
{
    const TType &primaryType   = mPrimaryOutputVar->getType();
    const TPrecision precision = primaryType.getPrecision();

    // The input attachment index used for this color attachment would be identical to its location
    // (or implicitly 0 if not specified).
    const unsigned int inputAttachmentIndex =
        std::max(0, primaryType.getLayoutQualifier().location);

    // A subpass input may already exist if the shader uses framebuffer fetch.  Reuse the one for
    // the same color attachment if present.
    auto existing = mInputAttachmentMap->color.find(inputAttachmentIndex);
    if (existing != mInputAttachmentMap->color.end())
    {
        mSubpassInputVar = existing->second;
        return;
    }

    for (TIntermNode *node : *root->getSequence())
    {
        TIntermDeclaration *asDecl = node->getAsDeclarationNode();
        if (asDecl == nullptr)
        {
            continue;
        }

        TIntermSymbol *symbol = asDecl->getSequence()->front()->getAsSymbolNode();
        if (symbol == nullptr)
        {
            continue;
        }

        const TType &type = symbol->getType();
        if (IsSubpassInputType(type.getBasicType()) &&
            type.getLayoutQualifier().inputAttachmentIndex ==
                static_cast<int>(inputAttachmentIndex) &&
            symbol->getName() != "ANGLEDepthInputAttachment" &&
            symbol->getName() != "ANGLEStencilInputAttachment")
        {
            mSubpassInputVar                                  = &symbol->variable();
            mInputAttachmentMap->color[inputAttachmentIndex] = mSubpassInputVar;
            return;
        }
    }

    // Note that blending can only happen on float/fixed-point output.
    ASSERT(primaryType.getBasicType() == EbtFloat);

    // Create the subpass input uniform.
    TType *inputAttachmentType = new TType(EbtSubpassInput, precision, EvqUniform, 1);
    TLayoutQualifier inputAttachmentQualifier     = inputAttachmentType->getLayoutQualifier();
    inputAttachmentQualifier.inputAttachmentIndex = inputAttachmentIndex;
    inputAttachmentType->setLayoutQualifier(inputAttachmentQualifier);

    TIntermSymbol *subpassInputSymbol =
        MakeVariable(mSymbolTable, kSubpassInputName, inputAttachmentType);
    mSubpassInputVar = &subpassInputSymbol->variable();

    // Add its declaration to the shader.
    TIntermDeclaration *subpassInputDecl = new TIntermDeclaration;
    subpassInputDecl->appendDeclarator(subpassInputSymbol);
    root->insertStatement(0, subpassInputDecl);

    mInputAttachmentMap->color[inputAttachmentIndex] = mSubpassInputVar;
}

// Generates:
//
// float ANGLE_dual_source_factor(int factor, int isDst, int isAlpha, float srcC, float srcA,
//                                float dstC, float dstA, float src1C, float src1A,
//                                float constC, float constA)
// {
//     if (factor == 0) { return 0.0; }
//     ...
// }
//
// The factor values match the values of gl::BlendFactorType.  The isDst parameter indicates
// whether the factor is used as a destination factor, in which case GL_SRC_ALPHA_SATURATE is
// replaced with GL_ONE as mandated by the OpenGL ES specification.  The isAlpha parameter indicates
// whether the alpha channel is being computed; GL_SRC_ALPHA_SATURATE evaluates to GL_ONE for the
// alpha channel as well.
void Builder::generateFactorFunction()
{
    const TPrecision precision = EbpMedium;

    TType *floatParamType = new TType(EbtFloat, precision, EvqParamIn, 1);
    TType *intParamType   = new TType(EbtInt, precision, EvqParamIn, 1);
    TType *floatType      = new TType(EbtFloat, precision, EvqTemporary, 1);

    TIntermSymbol *factor = MakeVariable(mSymbolTable, "factor", intParamType);
    TIntermSymbol *isDst   = MakeVariable(mSymbolTable, "isDst", intParamType);
    TIntermSymbol *isAlpha = MakeVariable(mSymbolTable, "isAlpha", intParamType);
    TIntermSymbol *srcC    = MakeVariable(mSymbolTable, "srcC", floatParamType);
    TIntermSymbol *srcA    = MakeVariable(mSymbolTable, "srcA", floatParamType);
    TIntermSymbol *dstC    = MakeVariable(mSymbolTable, "dstC", floatParamType);
    TIntermSymbol *dstA    = MakeVariable(mSymbolTable, "dstA", floatParamType);
    TIntermSymbol *src1C   = MakeVariable(mSymbolTable, "src1C", floatParamType);
    TIntermSymbol *src1A   = MakeVariable(mSymbolTable, "src1A", floatParamType);
    TIntermSymbol *constC  = MakeVariable(mSymbolTable, "constC", floatParamType);
    TIntermSymbol *constA  = MakeVariable(mSymbolTable, "constA", floatParamType);

    // The expression returned for each factor value.
    std::vector<TIntermTyped *> results;
    results.push_back(Float(0.0f));                                        // GL_ZERO
    results.push_back(Float(1.0f));                                        // GL_ONE
    results.push_back(srcC->deepCopy());                                   // GL_SRC_COLOR
    results.push_back(new TIntermBinary(EOpSub, Float(1.0f), srcC->deepCopy()));
    results.push_back(srcA->deepCopy());                                   // GL_SRC_ALPHA
    results.push_back(new TIntermBinary(EOpSub, Float(1.0f), srcA->deepCopy()));
    results.push_back(dstA->deepCopy());                                   // GL_DST_ALPHA
    results.push_back(new TIntermBinary(EOpSub, Float(1.0f), dstA->deepCopy()));
    results.push_back(dstC->deepCopy());                                   // GL_DST_COLOR
    results.push_back(new TIntermBinary(EOpSub, Float(1.0f), dstC->deepCopy()));
    {
        // GL_SRC_ALPHA_SATURATE: min(srcAlpha, 1 - dstAlpha)
        TIntermSequence minArgs = {srcA->deepCopy(),
                                   new TIntermBinary(EOpSub, Float(1.0f), dstA->deepCopy())};
        results.push_back(CreateBuiltInFunctionCallNode("min", &minArgs, *mSymbolTable, 100));
    }
    results.push_back(constC->deepCopy());                                 // GL_CONSTANT_COLOR
    results.push_back(new TIntermBinary(EOpSub, Float(1.0f), constC->deepCopy()));
    results.push_back(constA->deepCopy());                                 // GL_CONSTANT_ALPHA
    results.push_back(new TIntermBinary(EOpSub, Float(1.0f), constA->deepCopy()));
    results.push_back(src1A->deepCopy());                                  // GL_SRC1_ALPHA
    results.push_back(src1C->deepCopy());                                  // GL_SRC1_COLOR
    results.push_back(new TIntermBinary(EOpSub, Float(1.0f), src1C->deepCopy()));
    results.push_back(new TIntermBinary(EOpSub, Float(1.0f), src1A->deepCopy()));

    ASSERT(static_cast<int>(results.size()) == kFactorCount);

    // Build the if-chain from the last factor to the first one, so that the resulting chain is in
    // increasing order of factor value.
    TIntermBlock *fallbackBlock = new TIntermBlock;
    fallbackBlock->appendStatement(new TIntermBranch(EOpReturn, Float(0.0f)));

    TIntermBlock *nextBlock = fallbackBlock;
    for (int i = kFactorCount - 1; i >= 0; --i)
    {
        TIntermBlock *thenBlock = new TIntermBlock;

        if (i == kSrcAlphaSaturate)
        {
            // GL_SRC_ALPHA_SATURATE is only valid as a source factor.  When it is used as the
            // destination factor, the destination factor is GL_ONE.  It also evaluates to GL_ONE
            // for the alpha channel.
            TIntermBlock *isOneBlock = new TIntermBlock;
            isOneBlock->appendStatement(new TIntermBranch(EOpReturn, Float(1.0f)));

            TIntermTyped *isDstCondition =
                new TIntermBinary(EOpNotEqual, isDst->deepCopy(), CreateIndexNode(0));
            TIntermTyped *isAlphaCondition =
                new TIntermBinary(EOpNotEqual, isAlpha->deepCopy(), CreateIndexNode(0));
            TIntermTyped *isOneCondition =
                new TIntermBinary(EOpLogicalOr, isDstCondition, isAlphaCondition);

            TIntermBlock *isOneElseBlock = new TIntermBlock;
            isOneElseBlock->appendStatement(new TIntermBranch(EOpReturn, results[i]));

            thenBlock->appendStatement(
                new TIntermIfElse(isOneCondition, isOneBlock, isOneElseBlock));
        }
        else
        {
            thenBlock->appendStatement(new TIntermBranch(EOpReturn, results[i]));
        }

        TIntermTyped *condition =
            new TIntermBinary(EOpEqual, factor->deepCopy(), CreateIndexNode(i));

        TIntermBlock *block = new TIntermBlock;
        block->appendStatement(new TIntermIfElse(condition, thenBlock, nextBlock));
        nextBlock = block;
    }

    TIntermBlock *body = new TIntermBlock;
    body->appendStatement(nextBlock->getSequence()->front());

    TVector<const TVariable *> args = {&factor->variable(), &isDst->variable(),
                                       &isAlpha->variable(), &srcC->variable(),
                                       &srcA->variable(),    &dstC->variable(),
                                       &dstA->variable(),    &src1C->variable(),
                                       &src1A->variable(),   &constC->variable(),
                                       &constA->variable()};

    const TFunction *function = MakeFunction(mSymbolTable, kFactorFunctionName, floatType, args);
    mFactorFunc                = MakeFunctionDefinition(function, body);
}

// Generates:
//
// float ANGLE_dual_source_equation(int equation, float src, float dst, float srcScaled,
//                                   float dstScaled)
// {
//     if (equation == 4) { return dstScaled - srcScaled; }
//     ...
// }
//
// The equation values match the values of gl::BlendEquationType.  The MIN and MAX equations ignore
// the blend factors, hence the separate scaled and unscaled values.
void Builder::generateEquationFunction()
{
    const TPrecision precision = EbpMedium;

    TType *floatParamType = new TType(EbtFloat, precision, EvqParamIn, 1);
    TType *intParamType   = new TType(EbtInt, precision, EvqParamIn, 1);
    TType *floatType      = new TType(EbtFloat, precision, EvqTemporary, 1);

    TIntermSymbol *equation   = MakeVariable(mSymbolTable, "equation", intParamType);
    TIntermSymbol *src        = MakeVariable(mSymbolTable, "src", floatParamType);
    TIntermSymbol *dst        = MakeVariable(mSymbolTable, "dst", floatParamType);
    TIntermSymbol *srcScaled  = MakeVariable(mSymbolTable, "srcScaled", floatParamType);
    TIntermSymbol *dstScaled  = MakeVariable(mSymbolTable, "dstScaled", floatParamType);

    struct EquationCase
    {
        gl::BlendEquationType equation;
        TIntermTyped *result;
    };

    std::vector<EquationCase> cases;
    cases.push_back({gl::BlendEquationType::Subtract,
                     new TIntermBinary(EOpSub, srcScaled->deepCopy(), dstScaled->deepCopy())});
    cases.push_back({gl::BlendEquationType::ReverseSubtract,
                     new TIntermBinary(EOpSub, dstScaled->deepCopy(), srcScaled->deepCopy())});
    {
        TIntermSequence minArgs = {src->deepCopy(), dst->deepCopy()};
        cases.push_back(
            {gl::BlendEquationType::Min,
             CreateBuiltInFunctionCallNode("min", &minArgs, *mSymbolTable, 100)});
    }
    {
        TIntermSequence maxArgs = {src->deepCopy(), dst->deepCopy()};
        cases.push_back(
            {gl::BlendEquationType::Max,
             CreateBuiltInFunctionCallNode("max", &maxArgs, *mSymbolTable, 100)});
    }

    TIntermBlock *fallbackBlock = new TIntermBlock;
    fallbackBlock->appendStatement(new TIntermBranch(
        EOpReturn, new TIntermBinary(EOpAdd, srcScaled->deepCopy(), dstScaled->deepCopy())));

    TIntermBlock *nextBlock = fallbackBlock;
    for (int i = static_cast<int>(cases.size()) - 1; i >= 0; --i)
    {
        TIntermBlock *thenBlock = new TIntermBlock;
        thenBlock->appendStatement(new TIntermBranch(EOpReturn, cases[i].result));

        TIntermTyped *condition =
            new TIntermBinary(EOpEqual, equation->deepCopy(),
                              CreateIndexNode(static_cast<int>(cases[i].equation)));

        TIntermBlock *block = new TIntermBlock;
        block->appendStatement(new TIntermIfElse(condition, thenBlock, nextBlock));
        nextBlock = block;
    }

    TIntermBlock *body = new TIntermBlock;
    body->appendStatement(nextBlock->getSequence()->front());

    TVector<const TVariable *> args = {&equation->variable(), &src->variable(),       &dst->variable(),
                                       &srcScaled->variable(), &dstScaled->variable()};

    const TFunction *function =
        MakeFunction(mSymbolTable, kEquationFunctionName, floatType, args);
    mEquationFunc = MakeFunctionDefinition(function, body);
}

// Generates:
//
// vec4 ANGLE_dual_source_blend(int state, vec4 src0, vec4 src1, vec4 dst, vec4 constColor)
// {
//     int srcRGBFactor = state & 31;
//     ...
// }
void Builder::generateBlendFunction()
{
    const TPrecision precision = EbpMedium;

    TType *intParamType  = new TType(EbtInt, precision, EvqParamIn, 1);
    TType *intType       = new TType(EbtInt, precision, EvqTemporary, 1);
    TType *vec4ParamType = new TType(EbtFloat, precision, EvqParamIn, 4);
    TType *vec4Type      = new TType(EbtFloat, precision, EvqTemporary, 4);
    TType *vec3Type      = new TType(EbtFloat, precision, EvqTemporary, 3);

    TIntermSymbol *state      = MakeVariable(mSymbolTable, "state", intParamType);
    TIntermSymbol *src0       = MakeVariable(mSymbolTable, "src0", vec4ParamType);
    TIntermSymbol *src1       = MakeVariable(mSymbolTable, "src1", vec4ParamType);
    TIntermSymbol *dst        = MakeVariable(mSymbolTable, "dst", vec4ParamType);
    TIntermSymbol *constColor = MakeVariable(mSymbolTable, "constColor", vec4ParamType);

    // Extracts a bit field out of the packed state.
    auto extractField = [&](uint32_t offset, uint32_t mask) -> TIntermTyped * {
        TIntermTyped *shifted = state->deepCopy();
        if (offset > 0)
        {
            shifted = new TIntermBinary(EOpBitShiftRight, shifted, CreateIndexNode(offset));
        }
        return new TIntermBinary(EOpBitwiseAnd, shifted, CreateIndexNode(mask));
    };

    TIntermSymbol *srcRGBFactor = MakeVariable(mSymbolTable, "srcRGBFactor", intType);
    TIntermSymbol *dstRGBFactor = MakeVariable(mSymbolTable, "dstRGBFactor", intType);
    TIntermSymbol *srcAlphaFactor = MakeVariable(mSymbolTable, "srcAlphaFactor", intType);
    TIntermSymbol *dstAlphaFactor = MakeVariable(mSymbolTable, "dstAlphaFactor", intType);
    TIntermSymbol *rgbEquation = MakeVariable(mSymbolTable, "rgbEquation", intType);
    TIntermSymbol *alphaEquation = MakeVariable(mSymbolTable, "alphaEquation", intType);

    TIntermBlock *body = new TIntermBlock;

    body->appendStatement(CreateTempInitDeclarationNode(
        &srcRGBFactor->variable(),
        extractField(sh::vk::kDriverUniformsDualSourceSrcColorFactorOffset,
                     sh::vk::kDriverUniformsDualSourceSrcColorFactorMask)));
    body->appendStatement(CreateTempInitDeclarationNode(
        &dstRGBFactor->variable(),
        extractField(sh::vk::kDriverUniformsDualSourceDstColorFactorOffset,
                     sh::vk::kDriverUniformsDualSourceDstColorFactorMask)));
    body->appendStatement(CreateTempInitDeclarationNode(
        &srcAlphaFactor->variable(),
        extractField(sh::vk::kDriverUniformsDualSourceSrcAlphaFactorOffset,
                     sh::vk::kDriverUniformsDualSourceSrcAlphaFactorMask)));
    body->appendStatement(CreateTempInitDeclarationNode(
        &dstAlphaFactor->variable(),
        extractField(sh::vk::kDriverUniformsDualSourceDstAlphaFactorOffset,
                     sh::vk::kDriverUniformsDualSourceDstAlphaFactorMask)));
    body->appendStatement(CreateTempInitDeclarationNode(
        &rgbEquation->variable(),
        extractField(sh::vk::kDriverUniformsDualSourceColorEquationOffset,
                     sh::vk::kDriverUniformsDualSourceColorEquationMask)));
    body->appendStatement(CreateTempInitDeclarationNode(
        &alphaEquation->variable(),
        extractField(sh::vk::kDriverUniformsDualSourceAlphaEquationOffset,
                     sh::vk::kDriverUniformsDualSourceAlphaEquationMask)));

    // Generates a call to ANGLE_dual_source_factor() for the given component.
    auto makeFactorCall = [&](TIntermSymbol *factor, int isDst, int isAlpha,
                              TIntermTyped *srcComponent, TIntermTyped *srcAlpha,
                              TIntermTyped *dstComponent, TIntermTyped *dstAlpha,
                              TIntermTyped *src1Component, TIntermTyped *src1Alpha,
                              TIntermTyped *constComponent,
                              TIntermTyped *constAlpha) -> TIntermTyped * {
        TIntermSequence args = {factor->deepCopy(), CreateIndexNode(isDst),
                                CreateIndexNode(isAlpha), srcComponent,
                                srcAlpha,         dstComponent,      dstAlpha,
                                src1Component,    src1Alpha,         constComponent,
                                constAlpha};
        return TIntermAggregate::CreateFunctionCall(*mFactorFunc->getFunction(), &args);
    };

    // Generates a call to ANGLE_dual_source_equation().
    auto makeEquationCall = [&](TIntermSymbol *equation, TIntermTyped *src, TIntermTyped *dst,
                                TIntermTyped *srcScaled, TIntermTyped *dstScaled) -> TIntermTyped * {
        TIntermSequence args = {equation->deepCopy(), src, dst, srcScaled, dstScaled};
        return TIntermAggregate::CreateFunctionCall(*mEquationFunc->getFunction(), &args);
    };

    // The RGB channels.  For the color channels, the alpha of the source, destination and constant
    // colors are used by the alpha blend factors.
    TIntermSymbol *rgb = MakeVariable(mSymbolTable, "rgb", vec3Type);
    body->appendStatement(CreateTempDeclarationNode(&rgb->variable()));

    for (uint32_t channel = 0; channel < 3; ++channel)
    {
        TIntermTyped *srcComponent   = new TIntermSwizzle(src0->deepCopy(), {channel});
        TIntermTyped *srcAlpha       = new TIntermSwizzle(src0->deepCopy(), {3});
        TIntermTyped *dstComponent   = new TIntermSwizzle(dst->deepCopy(), {channel});
        TIntermTyped *dstAlpha       = new TIntermSwizzle(dst->deepCopy(), {3});
        TIntermTyped *src1Component  = new TIntermSwizzle(src1->deepCopy(), {channel});
        TIntermTyped *src1Alpha      = new TIntermSwizzle(src1->deepCopy(), {3});
        TIntermTyped *constComponent = new TIntermSwizzle(constColor->deepCopy(), {channel});
        TIntermTyped *constAlpha     = new TIntermSwizzle(constColor->deepCopy(), {3});

        TIntermTyped *srcFactor =
            makeFactorCall(srcRGBFactor, 0, 0, srcComponent, srcAlpha, dstComponent, dstAlpha,
                           src1Component, src1Alpha, constComponent, constAlpha);
        TIntermTyped *dstFactor =
            makeFactorCall(dstRGBFactor, 1, 0, srcComponent, srcAlpha, dstComponent, dstAlpha,
                           src1Component, src1Alpha, constComponent, constAlpha);

        TIntermTyped *srcScaled = new TIntermBinary(EOpMul, srcFactor, srcComponent->deepCopy());
        TIntermTyped *dstScaled = new TIntermBinary(EOpMul, dstFactor, dstComponent->deepCopy());

        TIntermTyped *result =
            makeEquationCall(rgbEquation, srcComponent->deepCopy(), dstComponent->deepCopy(),
                             srcScaled, dstScaled);

        body->appendStatement(
            new TIntermBinary(EOpAssign, new TIntermSwizzle(rgb->deepCopy(), {channel}), result));
    }

    // The alpha channel.  For the alpha channel, the color components of the source, destination
    // and constant colors are the alpha values.
    TIntermTyped *srcComponent   = new TIntermSwizzle(src0->deepCopy(), {3});
    TIntermTyped *srcAlpha       = new TIntermSwizzle(src0->deepCopy(), {3});
    TIntermTyped *dstComponent   = new TIntermSwizzle(dst->deepCopy(), {3});
    TIntermTyped *dstAlpha       = new TIntermSwizzle(dst->deepCopy(), {3});
    TIntermTyped *src1Component  = new TIntermSwizzle(src1->deepCopy(), {3});
    TIntermTyped *src1Alpha      = new TIntermSwizzle(src1->deepCopy(), {3});
    TIntermTyped *constComponent = new TIntermSwizzle(constColor->deepCopy(), {3});
    TIntermTyped *constAlpha     = new TIntermSwizzle(constColor->deepCopy(), {3});

    TIntermTyped *srcFactor =
        makeFactorCall(srcAlphaFactor, 0, 1, srcComponent, srcAlpha, dstComponent, dstAlpha,
                       src1Component, src1Alpha, constComponent, constAlpha);
    TIntermTyped *dstFactor =
        makeFactorCall(dstAlphaFactor, 1, 1, srcComponent, srcAlpha, dstComponent, dstAlpha,
                       src1Component, src1Alpha, constComponent, constAlpha);

    TIntermTyped *srcScaled = new TIntermBinary(EOpMul, srcFactor, srcComponent->deepCopy());
    TIntermTyped *dstScaled = new TIntermBinary(EOpMul, dstFactor, dstComponent->deepCopy());

    TIntermTyped *alpha = makeEquationCall(alphaEquation, srcComponent->deepCopy(),
                                            dstComponent->deepCopy(), srcScaled, dstScaled);

    TIntermSequence rgbaArgs = {rgb->deepCopy(), alpha};
    body->appendStatement(
        new TIntermBranch(EOpReturn, TIntermAggregate::CreateConstructor(*vec4Type, &rgbaArgs)));

    TVector<const TVariable *> args = {&state->variable(), &src0->variable(), &src1->variable(),
                                       &dst->variable(),  &constColor->variable()};

    const TFunction *function = MakeFunction(mSymbolTable, kBlendFunctionName, vec4Type, args);
    mBlendFunc                = MakeFunctionDefinition(function, body);
}

void Builder::insertGeneratedFunctions(TIntermBlock *root)
{
    root->insertStatement(0, mBlendFunc);
    root->insertStatement(0, mEquationFunc);
    root->insertStatement(0, mFactorFunc);
}

// Expands a color value to a vec4, filling the missing components the way GL does.
TIntermTyped *Builder::expandToVec4(TIntermTyped *value, const TType &vec4Type)
{
    const uint32_t vecSize = value->getType().getNominalSize();
    if (vecSize >= 4)
    {
        return value;
    }

    TIntermSequence vec4Args = {value};
    for (uint32_t channel = vecSize; channel < 3; ++channel)
    {
        vec4Args.push_back(Float(0.0f));
    }
    vec4Args.push_back(Float(1.0f));
    return TIntermAggregate::CreateConstructor(vec4Type, &vec4Args);
}

// Generates the code that performs the blend at the end of the shader:
//
// if ((dualSourceState & kEnabledBit) != 0)
// {
//     vec4 dst = subpassLoad(ANGLEFragmentInput);
//     vec4 blended = ANGLE_dual_source_blend(dualSourceState, primary, secondary, dst,
//                                             blendColor);
//     primary = blended;
// }
void Builder::generateBlendCode(TIntermBlock *blendBlock)
{
    const TType &primaryType  = mPrimaryOutputVar->getType();
    const TPrecision precision = primaryType.getPrecision();

    TType *vec4Type = new TType(EbtFloat, precision, EvqTemporary, 4);

    TIntermTyped *stateRef = mDriverUniforms->getDualSourceBlend();

    // if ((state & kEnabledBit) != 0)
    TIntermTyped *enabledBit =
        CreateIndexNode(static_cast<int>(sh::vk::kDriverUniformsDualSourceEnabledBit));
    TIntermTyped *enabledTest = new TIntermBinary(EOpBitwiseAnd, stateRef->deepCopy(), enabledBit);
    TIntermTyped *condition    = new TIntermBinary(EOpNotEqual, enabledTest, CreateIndexNode(0));

    TIntermBlock *innerBlock = new TIntermBlock;

    // Read back the destination color.
    TIntermSequence subpassArguments = {new TIntermSymbol(mSubpassInputVar)};
    TIntermTyped *subpassLoadFuncCall = CreateBuiltInFunctionCallNode(
        "subpassLoad", &subpassArguments, *mSymbolTable, kESSLInternalBackendBuiltIns);

    TIntermSymbol *dstColor = MakeVariable(mSymbolTable, "ANGLE_dual_source_dst", vec4Type);
    innerBlock->appendStatement(
        CreateTempInitDeclarationNode(&dstColor->variable(), subpassLoadFuncCall));

    // The primary color output, which is also the blend source.
    TIntermTyped *primaryValue = expandToVec4(
        GetFirstElementIfArray(new TIntermSymbol(mPrimaryOutputVar)), *vec4Type);

    // The secondary color output.
    TIntermTyped *secondaryValue = expandToVec4(
        GetFirstElementIfArray(new TIntermSymbol(mSecondaryColorVar)), *vec4Type);

    // Call the blend function.
    TIntermSequence blendArgs = {stateRef->deepCopy(), primaryValue, secondaryValue,
                                  new TIntermSymbol(&dstColor->variable()),
                                  mDriverUniforms->getBlendColor()};
    TIntermTyped *blendResult =
        TIntermAggregate::CreateFunctionCall(*mBlendFunc->getFunction(), &blendArgs);

    // Write the result back to the primary color output.
    TIntermTyped *outputValue = GetFirstElementIfArray(new TIntermSymbol(mPrimaryOutputVar));
    const uint32_t outputSize = outputValue->getType().getNominalSize();
    if (outputSize < 4)
    {
        TVector<uint32_t> swizzle = {0, 1, 2, 3};
        swizzle.resize(outputSize);
        blendResult = new TIntermSwizzle(blendResult, swizzle);
    }
    innerBlock->appendStatement(new TIntermBinary(EOpAssign, outputValue, blendResult));

    blendBlock->appendStatement(new TIntermIfElse(condition, innerBlock, nullptr));
}

bool Builder::build(TIntermBlock *root)
{
    if (!findColorOutputs(root))
    {
        return false;
    }

    // Nothing to emulate if the shader does not have a dual-source output.
    if (mSecondaryOutputVar == nullptr)
    {
        return true;
    }

    if (mPrimaryOutputVar == nullptr)
    {
        return false;
    }

    if (!convertSecondaryOutputToGlobal(root))
    {
        return false;
    }

    createSubpassInputVar(root);

    generateFactorFunction();
    generateEquationFunction();
    generateBlendFunction();
    insertGeneratedFunctions(root);

    // Perform the blend at the end of the shader.
    TIntermBlock *blendBlock = new TIntermBlock;
    generateBlendCode(blendBlock);

    return RunAtTheEndOfShader(mCompiler, root, blendBlock, mSymbolTable);
}

}  // anonymous namespace

bool EmulateDualSourceBlending(TCompiler *compiler,
                                TIntermBlock *root,
                                TSymbolTable *symbolTable,
                                const DriverUniform *driverUniforms,
                                InputAttachmentMap *inputAttachmentMapOut)
{
    if (compiler->getShaderType() != GL_FRAGMENT_SHADER)
    {
        return true;
    }

    Builder builder(compiler, symbolTable, driverUniforms, inputAttachmentMapOut);
    if (!builder.build(root))
    {
        return false;
    }

    return compiler->validateAST(root);
}

}  // namespace sh
