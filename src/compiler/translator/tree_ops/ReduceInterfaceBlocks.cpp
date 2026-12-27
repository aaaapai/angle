//
// Copyright 2020 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//

#include <algorithm>

#include <iostream>

#include "compiler/translator/IntermRebuild.h"
#include "compiler/translator/Name.h"
#include "compiler/translator/SymbolTable.h"
#include "compiler/translator/tree_ops/ReduceInterfaceBlocks.h"
#include "compiler/translator/tree_ops/SeparateDeclarations.h"
#include "compiler/translator/tree_util/IntermNode_util.h"
#include "common/hash_containers.h"

using namespace sh;

////////////////////////////////////////////////////////////////////////////////

namespace
{

class Reducer : public TIntermRebuild
{
    angle::HashMap<const TInterfaceBlock *, const TVariable *> mLiftedMap;
    angle::HashMap<const TInterfaceBlock *, const TVariable *> mStorageBlockMap;
    angle::HashMap<const TVariable *, const TVariable *> mInstanceMap;
    InterfaceBlockInstanceVarNameGen &mInstanceVarNameGen;
    const bool mReduceShaderStorageBlocks;

  public:
    Reducer(TCompiler &compiler,
            InterfaceBlockInstanceVarNameGen &instanceVarNameGen,
            bool reduceShaderStorageBlocks)
        : TIntermRebuild(compiler, true, false),
          mInstanceVarNameGen(instanceVarNameGen),
          mReduceShaderStorageBlocks(reduceShaderStorageBlocks)
    {}

    PreResult visitDeclarationPre(TIntermDeclaration &declNode) override
    {
        ASSERT(declNode.getChildCount() == 1);
        TIntermNode &node = *declNode.getChildNode(0);

        if (TIntermSymbol *symbolNode = node.getAsSymbolNode())
        {
            const TVariable &var        = symbolNode->variable();
            const TType &type           = var.getType();
            const SymbolType symbolType = var.symbolType();
            if (const TInterfaceBlock *interfaceBlock = type.getInterfaceBlock())
            {
                // Shader storage blocks are lowered directly by the MSL emitter
                // (GenMetalTraverser::emitFunctionParameter emits `device T *p [[buffer(N)]]`).
                // Leave their declarations untouched so they keep the EbtInterfaceBlock type the
                // emitter looks for; reducing them would turn them into ordinary structs.
                if (!mReduceShaderStorageBlocks && type.getQualifier() == TQualifier::EvqBuffer)
                {
                    if (symbolType != SymbolType::Empty)
                    {
                        return {declNode, VisitBits::Neither};
                    }

                    // An unnamed storage block still needs a named instance variable so member
                    // references can be rewritten to EOpIndexDirectInterfaceBlock nodes.
                    Name newInstanceVarName(mInstanceVarNameGen(), SymbolType::AngleInternal);
                    TType *blockType =
                        new TType(interfaceBlock, TQualifier::EvqBuffer, type.getLayoutQualifier());
                    blockType->setMemoryQualifier(type.getMemoryQualifier());
                    if (type.isArray())
                    {
                        blockType->makeArrays(type.getArraySizes());
                    }
                    auto *instanceVar = new TVariable(&mSymbolTable, newInstanceVarName.rawName(),
                                                      blockType, newInstanceVarName.symbolType());
                    mStorageBlockMap[interfaceBlock] = instanceVar;
                    return {new TIntermDeclaration{new TIntermSymbol(instanceVar)},
                            VisitBits::Neither};
                }
                const bool isEmptySymbol = symbolType == SymbolType::Empty;
                Name newInstanceVarName =
                    isEmptySymbol ? Name(mInstanceVarNameGen(), SymbolType::AngleInternal)
                                  : Name(var);

                auto &structure =
                    *new TStructure(&mSymbolTable, interfaceBlock->name(),
                                    &interfaceBlock->fields(), interfaceBlock->symbolType());
                structure.setImplementingInterfaceBlock();
                auto &structVar = CreateStructTypeVariable(mSymbolTable, structure);
                auto &instanceVar =
                    CreateInstanceVariable(mSymbolTable, structure, newInstanceVarName,
                                           TQualifier::EvqBuffer, &type.getArraySizes());

                if (isEmptySymbol)
                {
                    mLiftedMap[interfaceBlock] = &instanceVar;
                }
                else
                {
                    ASSERT(type.getQualifier() == TQualifier::EvqUniform);
                    mInstanceMap[&var] = &instanceVar;
                }

                TIntermNode *replacements[] = {
                    new TIntermDeclaration{new TIntermSymbol(&structVar)},
                    new TIntermDeclaration{new TIntermSymbol(&instanceVar)}};
                return PreResult::Multi(std::begin(replacements), std::end(replacements));
            }
        }

        return {declNode, VisitBits::Both};
    }

    PreResult visitSymbolPre(TIntermSymbol &symbolNode) override
    {
        const TVariable &var = symbolNode.variable();
        {
            auto it = mInstanceMap.find(&var);
            if (it != mInstanceMap.end())
            {
                return *new TIntermSymbol(it->second);
            }
        }
        if (const TInterfaceBlock *ib = var.getType().getInterfaceBlock())
        {
            auto storageIt = mStorageBlockMap.find(ib);
            if (storageIt != mStorageBlockMap.end())
            {
                return *AccessFieldOfNamedInterfaceBlock(
                    storageIt->second,
                    static_cast<int>(var.getType().getInterfaceBlockFieldIndex()));
            }
            auto it = mLiftedMap.find(ib);
            if (it != mLiftedMap.end())
            {
                return AccessField(*(it->second), Name(var));
            }
        }
        return symbolNode;
    }
};

}  // anonymous namespace

////////////////////////////////////////////////////////////////////////////////

bool sh::ReduceInterfaceBlocks(TCompiler &compiler,
                               TIntermBlock &root,
                               InterfaceBlockInstanceVarNameGen nameGen,
                               bool reduceShaderStorageBlocks)
{
    Reducer reducer(compiler, nameGen, reduceShaderStorageBlocks);
    if (!reducer.rebuildRoot(root))
    {
        return false;
    }

    // Shader storage blocks are intentionally left unreduced (see visitDeclarationPre) so they
    // keep their EbtInterfaceBlock type.  GenMetalTraverser::emitFunctionParameter lowers them
    // directly to `device T *p [[buffer(N)]]`.  Do not fail here.

    if (!SeparateDeclarations(compiler, root, false))
    {
        return false;
    }

    return true;
}
