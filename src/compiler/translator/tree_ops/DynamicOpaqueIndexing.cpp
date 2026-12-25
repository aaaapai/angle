//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// DynamicOpaqueIndexing.cpp: Lower dynamic indexing of opaque arrays to constant-index dispatches.
//

#include "compiler/translator/tree_ops/DynamicOpaqueIndexing.h"

#include <algorithm>
#include <functional>
#include <set>
#include <vector>

#include "compiler/translator/Compiler.h"
#include "compiler/translator/Diagnostics.h"
#include "compiler/translator/IntermNode.h"
#include "compiler/translator/SymbolTable.h"
#include "compiler/translator/tree_util/IntermNode_util.h"
#include "compiler/translator/tree_util/IntermTraverse.h"
#include "compiler/translator/tree_util/ReplaceVariable.h"

namespace sh
{
namespace
{
constexpr int kMaxDispatchLeaves = 64;

bool ContainsOpaqueType(const TType &type)
{
    if (IsOpaqueType(type.getBasicType()))
    {
        return true;
    }

    const TStructure *structure = type.getStruct();
    if (structure == nullptr)
    {
        return false;
    }

    for (const TField *field : structure->fields())
    {
        if (ContainsOpaqueType(*field->type()))
        {
            return true;
        }
    }
    return false;
}

bool IsCandidateNode(const TIntermBinary *node)
{
    return node->getOp() == EOpIndexIndirect &&
           IsIndexExprUnsupportedByBackend(node->getLeft(), node->getRight());
}

class CandidateCollector : public TIntermTraverser
{
  public:
    CandidateCollector() : TIntermTraverser(true, false, false) {}

    bool visitBinary(Visit visit, TIntermBinary *node) override
    {
        if (visit != PreVisit)
        {
            return true;
        }
        if (IsCandidateNode(node))
        {
            mCandidates.push_back(node);
        }
        return true;
    }

    std::vector<TIntermBinary *> mCandidates;
};

void CollectCandidates(TIntermNode *node, std::vector<TIntermBinary *> *candidates)
{
    if (node == nullptr)
    {
        return;
    }
    CandidateCollector collector;
    node->traverse(&collector);
    candidates->insert(candidates->end(), collector.mCandidates.begin(),
                       collector.mCandidates.end());
}

bool IsPureIndexExpression(TIntermNode *node)
{
    if (node == nullptr)
    {
        return true;
    }
    if (node->getAsConstantUnion() != nullptr || node->getAsSymbolNode() != nullptr)
    {
        return true;
    }
    if (TIntermSwizzle *swizzle = node->getAsSwizzleNode())
    {
        return IsPureIndexExpression(swizzle->getOperand());
    }
    if (TIntermBinary *binary = node->getAsBinaryNode())
    {
        const TOperator op = binary->getOp();
        if (IsAssignment(op) || op == EOpInitialize || op == EOpIndexIndirect ||
            op == EOpIndexDirect)
        {
            return false;
        }
        return IsPureIndexExpression(binary->getLeft()) &&
               IsPureIndexExpression(binary->getRight());
    }
    if (TIntermUnary *unary = node->getAsUnaryNode())
    {
        const TOperator op = unary->getOp();
        if (op == EOpPreIncrement || op == EOpPostIncrement || op == EOpPreDecrement ||
            op == EOpPostDecrement)
        {
            return false;
        }
        return IsPureIndexExpression(unary->getOperand());
    }
    if (TIntermTernary *ternary = node->getAsTernaryNode())
    {
        return IsPureIndexExpression(ternary->getCondition()) &&
               IsPureIndexExpression(ternary->getTrueExpression()) &&
               IsPureIndexExpression(ternary->getFalseExpression());
    }
    if (TIntermAggregate *aggregate = node->getAsAggregate())
    {
        if (aggregate->getOp() != EOpConstruct)
        {
            return false;
        }
        for (TIntermNode *argument : *aggregate->getSequence())
        {
            if (!IsPureIndexExpression(argument))
            {
                return false;
            }
        }
        return true;
    }
    return false;
}

class SymbolCollector : public TIntermTraverser
{
  public:
    SymbolCollector() : TIntermTraverser(true, false, false) {}

    void visitSymbol(TIntermSymbol *node) override { mSymbols.insert(node->variable().uniqueId()); }

    std::set<TSymbolUniqueId> mSymbols;
};

void CollectReadSymbols(TIntermNode *node, std::set<TSymbolUniqueId> *symbols)
{
    SymbolCollector collector;
    node->traverse(&collector);
    symbols->insert(collector.mSymbols.begin(), collector.mSymbols.end());
}

// Collects the objects an assignment can modify, ignoring the index expressions used to address
// them (which are reads).
void CollectLValueRoots(TIntermNode *node, std::set<TSymbolUniqueId> *symbols)
{
    if (node == nullptr)
    {
        return;
    }
    if (TIntermSymbol *symbol = node->getAsSymbolNode())
    {
        symbols->insert(symbol->variable().uniqueId());
        return;
    }
    if (TIntermBinary *binary = node->getAsBinaryNode())
    {
        if (binary->getOp() == EOpIndexIndirect || binary->getOp() == EOpIndexDirect ||
            binary->getOp() == EOpIndexDirectStruct ||
            binary->getOp() == EOpIndexDirectInterfaceBlock)
        {
            CollectLValueRoots(binary->getLeft(), symbols);
        }
        return;
    }
    if (TIntermSwizzle *swizzle = node->getAsSwizzleNode())
    {
        CollectLValueRoots(swizzle->getOperand(), symbols);
    }
}

class SideEffectCollector : public TIntermTraverser
{
  public:
    SideEffectCollector() : TIntermTraverser(true, false, false), mHasSideEffect(false) {}

    void visitSymbol(TIntermSymbol *node) override {}
    bool visitBinary(Visit visit, TIntermBinary *node) override
    {
        if (visit == PreVisit && (IsAssignment(node->getOp()) || node->getOp() == EOpInitialize))
        {
            CollectLValueRoots(node->getLeft(), &mWrittenSymbols);
        }
        return true;
    }
    bool visitUnary(Visit visit, TIntermUnary *node) override
    {
        if (visit != PreVisit)
        {
            return true;
        }
        const TOperator op = node->getOp();
        if (op == EOpPreIncrement || op == EOpPostIncrement || op == EOpPreDecrement ||
            op == EOpPostDecrement)
        {
            CollectLValueRoots(node->getOperand(), &mWrittenSymbols);
        }
        return true;
    }
    bool visitAggregate(Visit visit, TIntermAggregate *node) override
    {
        if (visit == PreVisit && node->getFunction() != nullptr && node->hasSideEffects())
        {
            mHasSideEffect = true;
        }
        return true;
    }

    std::set<TSymbolUniqueId> mWrittenSymbols;
    bool mHasSideEffect;
};

bool HasSideEffectingCall(TIntermNode *node)
{
    SideEffectCollector collector;
    node->traverse(&collector);
    return collector.mHasSideEffect;
}

void CollectWrittenSymbols(TIntermNode *node, std::set<TSymbolUniqueId> *symbols)
{
    SideEffectCollector collector;
    node->traverse(&collector);
    symbols->insert(collector.mWrittenSymbols.begin(), collector.mWrittenSymbols.end());
}

TIntermConstantUnion *MakeIndexConstant(int value, TBasicType type)
{
    TConstantUnion *constant = new TConstantUnion();
    if (type == EbtUInt)
    {
        constant->setUConst(static_cast<unsigned int>(value));
    }
    else
    {
        constant->setIConst(value);
    }
    return new TIntermConstantUnion(constant, TType(type, EbpHigh, EvqConst));
}

class ReplaceIndexWithConstants : public TIntermTraverser
{
  public:
    explicit ReplaceIndexWithConstants(const std::vector<int> &constants)
        : TIntermTraverser(true, false, false), mConstants(constants), mCount(0)
    {}

    bool visitBinary(Visit visit, TIntermBinary *node) override
    {
        if (visit != PreVisit || !IsCandidateNode(node))
        {
            return true;
        }

        if (mCount >= mConstants.size())
        {
            return false;
        }

        TBasicType type = node->getRight()->getType().getBasicType();
        if (type != EbtInt && type != EbtUInt)
        {
            return false;
        }

        queueReplacementWithParent(node, node->getRight(),
                                   MakeIndexConstant(mConstants[mCount], type),
                                   OriginalNode::IS_DROPPED);
        ++mCount;
        return true;
    }

    size_t count() const { return mCount; }

  private:
    const std::vector<int> &mConstants;
    size_t mCount;
};

class ConstantIndirectToDirect : public TIntermTraverser
{
  public:
    ConstantIndirectToDirect() : TIntermTraverser(true, false, false), mConverted(0) {}

    bool visitBinary(Visit visit, TIntermBinary *node) override
    {
        if (visit != PostVisit || node->getOp() != EOpIndexIndirect ||
            node->getRight()->getAsConstantUnion() == nullptr ||
            HasConstantIndirectIndex(node->getLeft()))
        {
            return true;
        }

        TIntermConstantUnion *constant = node->getRight()->getAsConstantUnion();
        int index                      = node->getRight()->getType().getBasicType() == EbtUInt
                                             ? static_cast<int>(constant->getUConst(0))
                                             : constant->getIConst(0);
        TIntermBinary *direct = new TIntermBinary(EOpIndexDirect, node->getLeft()->deepCopy(),
                                                  MakeIndexConstant(index, EbtInt));
        direct->setLine(node->getLine());
        queueReplacement(direct, OriginalNode::IS_DROPPED);
        ++mConverted;
        return true;
    }

    int converted() const { return mConverted; }

  private:
    class Detector : public TIntermTraverser
    {
      public:
        Detector() : TIntermTraverser(true, false, false), found(false) {}
        bool visitBinary(Visit visit, TIntermBinary *node) override
        {
            if (visit == PreVisit && node->getOp() == EOpIndexIndirect &&
                node->getRight()->getAsConstantUnion() != nullptr)
            {
                found = true;
            }
            return true;
        }
        bool found;
    };

    static bool HasConstantIndirectIndex(TIntermNode *node)
    {
        Detector detector;
        node->traverse(&detector);
        return detector.found;
    }

    int mConverted;
};

bool ConvertConstantIndirectIndices(TCompiler *compiler, TIntermNode *root)
{
    // Convert the innermost accesses first.  A converted node is replaced as a whole, so it must
    // not still contain an unconverted dynamic access in its base expression.
    for (int iteration = 0; iteration < 32; ++iteration)
    {
        ConstantIndirectToDirect converter;
        root->traverse(&converter);
        if (converter.converted() == 0)
        {
            return true;
        }
        if (!converter.updateTree(compiler, root))
        {
            return false;
        }
    }
    return false;
}

bool CreateConstantIndexClone(TCompiler *compiler,
                              TSymbolTable *symbolTable,
                              TIntermNode *statement,
                              const std::vector<int> &constants,
                              TIntermBlock **outBlock)
{
    TIntermBlock *block = new TIntermBlock();
    block->getSequence()->push_back(statement->deepCopy());

    VariableReplacementMap replacements;
    GetDeclaratorReplacements(symbolTable, block, &replacements);
    if (!replacements.empty() && !ReplaceVariables(compiler, block, replacements))
    {
        return false;
    }

    ReplaceIndexWithConstants replacer(constants);
    block->traverse(&replacer);
    if (replacer.count() != constants.size())
    {
        return false;
    }
    if (!replacer.updateTree(compiler, block))
    {
        return false;
    }
    if (!ConvertConstantIndirectIndices(compiler, block))
    {
        return false;
    }

    *outBlock = block;
    return true;
}

bool ReportLoweringError(TDiagnostics *diagnostics, const TSourceLoc &location, const char *reason)
{
    diagnostics->error(location, reason, "[]");
    return false;
}

}  // namespace

bool IsIndexBaseUnsupportedByBackend(const TType &type)
{
    if (!type.isArray())
    {
        return false;
    }

    if (ContainsOpaqueType(type))
    {
        return true;
    }

    switch (type.getQualifier())
    {
        case EvqFragmentOut:
        case EvqFragmentInOut:
        case EvqLastFragData:
        case EvqFragData:
        case EvqSecondaryFragDataEXT:
            return true;
        default:
            return false;
    }
}

bool IsIndexExprUnsupportedByBackend(TIntermTyped *base, TIntermTyped *index)
{
    // Constant indices are already safe for the backends.
    if (index->getAsConstantUnion() != nullptr)
    {
        return false;
    }
    return IsIndexBaseUnsupportedByBackend(base->getType());
}

namespace
{
class DynamicOpaqueIndexingLowerer
{
  public:
    DynamicOpaqueIndexingLowerer(TCompiler *compiler,
                                 TSymbolTable *symbolTable,
                                 TDiagnostics *diagnostics)
        : mCompiler(compiler), mSymbolTable(symbolTable), mDiagnostics(diagnostics)
    {}

    bool lower(TIntermBlock *root, bool inFunction)
    {
        TIntermSequence *sequence = root->getSequence();
        for (size_t i = 0; i < sequence->size(); ++i)
        {
            if (!lowerSequenceElement(sequence, i, inFunction))
            {
                return false;
            }
        }
        return true;
    }

  private:
    bool lowerSequenceElement(TIntermSequence *sequence, size_t index, bool inFunction)
    {
        TIntermNode *statement = (*sequence)[index];

        if (TIntermFunctionDefinition *function = statement->getAsFunctionDefinition())
        {
            return function->getBody() != nullptr && lower(function->getBody(), true);
        }

        if (TIntermBlock *block = statement->getAsBlock())
        {
            return lower(block, inFunction);
        }

        if (TIntermIfElse *ifElse = statement->getAsIfElseNode())
        {
            if (!lower(ifElse->getTrueBlock(), inFunction))
            {
                return false;
            }
            if (ifElse->getFalseBlock() != nullptr && !lower(ifElse->getFalseBlock(), inFunction))
            {
                return false;
            }
            std::vector<TIntermBinary *> candidates;
            CollectCandidates(ifElse->getCondition(), &candidates);
            if (!candidates.empty())
            {
                return replaceStatement(sequence, index, ifElse, candidates);
            }
            return true;
        }

        if (TIntermLoop *loop = statement->getAsLoopNode())
        {
            if (loop->getBody() != nullptr && !lower(loop->getBody(), inFunction))
            {
                return false;
            }
            std::vector<TIntermBinary *> candidates;
            CollectCandidates(loop->getInit(), &candidates);
            CollectCandidates(loop->getCondition(), &candidates);
            CollectCandidates(loop->getExpression(), &candidates);
            if (!candidates.empty())
            {
                return ReportLoweringError(
                    mDiagnostics, candidates[0]->getLine(),
                    "non-constant index into an opaque array cannot be used in a loop header");
            }
            return true;
        }

        if (TIntermSwitch *switchNode = statement->getAsSwitchNode())
        {
            if (switchNode->getStatementList() != nullptr &&
                !lower(switchNode->getStatementList(), inFunction))
            {
                return false;
            }
            std::vector<TIntermBinary *> candidates;
            CollectCandidates(switchNode->getInit(), &candidates);
            if (!candidates.empty())
            {
                return replaceStatement(sequence, index, switchNode, candidates);
            }
            return true;
        }

        if (TIntermDeclaration *declaration = statement->getAsDeclarationNode())
        {
            return lowerDeclaration(sequence, index, declaration, inFunction);
        }

        std::vector<TIntermBinary *> candidates;
        CollectCandidates(statement, &candidates);
        if (candidates.empty())
        {
            return true;
        }
        return replaceStatement(sequence, index, statement, candidates);
    }

    bool lowerDeclaration(TIntermSequence *sequence,
                          size_t index,
                          TIntermDeclaration *declaration,
                          bool inFunction)
    {
        TIntermSequence *declarators = declaration->getSequence();
        std::vector<TIntermBinary *> candidates;
        CollectCandidates(declaration, &candidates);
        if (candidates.empty())
        {
            return true;
        }

        if (!inFunction)
        {
            return ReportLoweringError(
                mDiagnostics, candidates[0]->getLine(),
                "non-constant opaque array index in a global initializer cannot be lowered");
        }

        if (declarators->size() != 1)
        {
            return ReportLoweringError(
                mDiagnostics, candidates[0]->getLine(),
                "non-constant opaque array index in a multi-variable declaration cannot be "
                "lowered");
        }

        TIntermBinary *initializer = (*declarators)[0]->getAsBinaryNode();
        if (initializer == nullptr || initializer->getOp() != EOpInitialize)
        {
            return ReportLoweringError(
                mDiagnostics, candidates[0]->getLine(),
                "non-constant opaque array index in this declaration cannot be lowered");
        }

        TIntermSymbol *symbol = initializer->getLeft()->getAsSymbolNode();
        if (symbol == nullptr)
        {
            return ReportLoweringError(
                mDiagnostics, candidates[0]->getLine(),
                "non-constant opaque array index in this declaration cannot be lowered");
        }

        const TVariable &variable = symbol->variable();
        if (variable.getType().getQualifier() == EvqConst || variable.getType().isArray() ||
            ContainsOpaqueType(variable.getType()))
        {
            return ReportLoweringError(
                mDiagnostics, candidates[0]->getLine(),
                "non-constant opaque array index in a const, array or opaque declaration cannot be "
                "lowered");
        }

        // Split "T x = initializer;" into "T x;" and "x = initializer;" so the variable stays in
        // scope after the dispatch.
        TIntermDeclaration *plainDeclaration = new TIntermDeclaration{&variable};
        plainDeclaration->setLine(declaration->getLine());
        TIntermBinary *assignment =
            new TIntermBinary(EOpAssign, new TIntermSymbol(&variable), initializer->getRight());
        assignment->setLine(initializer->getLine());

        (*sequence)[index] = plainDeclaration;
        sequence->insert(sequence->begin() + index + 1, assignment);
        return true;
    }

    bool replaceStatement(TIntermSequence *sequence,
                          size_t index,
                          TIntermNode *statement,
                          const std::vector<TIntermBinary *> &candidates)
    {
        std::vector<int> sizes(candidates.size());
        int leaves = 1;
        for (size_t i = 0; i < candidates.size(); ++i)
        {
            TIntermTyped *base      = candidates[i]->getLeft();
            TIntermTyped *indexExpr = candidates[i]->getRight();
            const TType &baseType   = base->getType();

            if (baseType.isUnsizedArray() || baseType.getOutermostArraySize() <= 0)
            {
                return ReportLoweringError(
                    mDiagnostics, indexExpr->getLine(),
                    "non-constant index into an unsized opaque array cannot be lowered");
            }
            sizes[i] = baseType.getOutermostArraySize();

            if (!indexExpr->getType().isScalar() ||
                (indexExpr->getType().getBasicType() != EbtInt &&
                 indexExpr->getType().getBasicType() != EbtUInt))
            {
                return ReportLoweringError(
                    mDiagnostics, indexExpr->getLine(),
                    "non-constant index with unsupported type cannot be lowered");
            }

            if (indexExpr->hasSideEffects() || !IsPureIndexExpression(indexExpr))
            {
                return ReportLoweringError(
                    mDiagnostics, indexExpr->getLine(),
                    "non-constant index with side effects cannot be lowered");
            }

            std::set<TSymbolUniqueId> readSymbols;
            CollectReadSymbols(indexExpr, &readSymbols);
            std::set<TSymbolUniqueId> writtenSymbols;
            CollectWrittenSymbols(statement, &writtenSymbols);
            for (const TSymbolUniqueId &id : readSymbols)
            {
                if (writtenSymbols.count(id) != 0)
                {
                    return ReportLoweringError(
                        mDiagnostics, indexExpr->getLine(),
                        "non-constant index reads a value modified by the same statement and "
                        "cannot be lowered");
                }
            }
            if (!readSymbols.empty() && HasSideEffectingCall(statement))
            {
                return ReportLoweringError(
                    mDiagnostics, indexExpr->getLine(),
                    "non-constant index cannot be hoisted past a side-effecting call");
            }

            if (leaves > kMaxDispatchLeaves / sizes[i])
            {
                return ReportLoweringError(
                    mDiagnostics, indexExpr->getLine(),
                    "non-constant opaque array index expansion is too large");
            }
            leaves *= sizes[i];
        }

        TIntermBlock *replacement = new TIntermBlock();
        std::vector<TVariable *> temps(candidates.size());
        for (size_t i = 0; i < candidates.size(); ++i)
        {
            // CreateTempVariable may retain the TType pointer, so allocate the index type in the
            // translator pool instead of passing the address of a stack temporary.
            TType *indexType = new TType(candidates[i]->getRight()->getType());
            indexType->setQualifier(EvqTemporary);
            indexType->setInterfaceBlock(nullptr);
            temps[i] = CreateTempVariable(mSymbolTable, indexType);
            TIntermDeclaration *tempDeclaration =
                CreateTempInitDeclarationNode(temps[i], candidates[i]->getRight()->deepCopy());
            tempDeclaration->setLine(candidates[i]->getLine());
            replacement->getSequence()->push_back(tempDeclaration);
        }

        std::vector<int> constants(candidates.size(), 0);
        std::function<TIntermNode *(size_t)> buildDispatch = [&](size_t level) -> TIntermNode * {
            if (level == candidates.size())
            {
                TIntermBlock *leaf = nullptr;
                if (!CreateConstantIndexClone(mCompiler, mSymbolTable, statement, constants, &leaf))
                {
                    return nullptr;
                }
                return leaf;
            }

            TIntermNode *elseNode = nullptr;
            for (int k = sizes[level] - 1; k >= 0; --k)
            {
                constants[level]    = k;
                TIntermNode *branch = buildDispatch(level + 1);
                if (branch == nullptr)
                {
                    return nullptr;
                }

                TIntermBlock *trueBlock = new TIntermBlock();
                trueBlock->getSequence()->push_back(branch);

                TIntermBinary *condition = new TIntermBinary(
                    EOpEqual, CreateTempSymbolNode(temps[level]),
                    MakeIndexConstant(k, candidates[level]->getRight()->getType().getBasicType()));
                condition->setLine(candidates[level]->getLine());

                TIntermBlock *falseBlock = nullptr;
                if (elseNode != nullptr)
                {
                    falseBlock = new TIntermBlock();
                    falseBlock->getSequence()->push_back(elseNode);
                }

                TIntermIfElse *ifNode = new TIntermIfElse(condition, trueBlock, falseBlock);
                ifNode->setLine(candidates[level]->getLine());
                elseNode = ifNode;
            }
            return elseNode;
        };

        TIntermNode *dispatch = buildDispatch(0);
        if (dispatch == nullptr)
        {
            return ReportLoweringError(mDiagnostics, candidates[0]->getLine(),
                                       "failed to lower non-constant opaque array index");
        }
        replacement->getSequence()->push_back(dispatch);
        replacement->setLine(statement->getLine());
        (*sequence)[index] = replacement;

        // Verify no candidate survived in the replacement.  This is a safety net against a
        // mismatched predicate between collection and rewriting.
        std::vector<TIntermBinary *> remaining;
        CollectCandidates(replacement, &remaining);
        if (!remaining.empty())
        {
            return ReportLoweringError(mDiagnostics, remaining[0]->getLine(),
                                       "failed to eliminate non-constant opaque array index");
        }
        return true;
    }

    TCompiler *mCompiler;
    TSymbolTable *mSymbolTable;
    TDiagnostics *mDiagnostics;
};
}  // namespace

bool LowerDynamicOpaqueIndexing(TCompiler *compiler,
                                TIntermBlock *root,
                                TSymbolTable *symbolTable,
                                TDiagnostics *diagnostics)
{
    DynamicOpaqueIndexingLowerer lowerer(compiler, symbolTable, diagnostics);
    return lowerer.lower(root, false);
}

}  // namespace sh
