//
// Copyright 2002 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//

// Shader.cpp: Implements the gl::Shader class and its  derived classes
// VertexShader and FragmentShader. Implements GL shader objects and related
// functionality. [OpenGL ES 2.0.24] section 2.10 page 24 and section 3.8 page 84.

#include "libANGLE/Shader.h"
#include "common/unsafe_buffers.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "GLSLANG/ShaderLang.h"
#include "common/angle_version_info.h"
#include "common/span_util.h"
#include "common/string_utils.h"
#include "common/system_utils.h"
#include "common/utilities.h"
#include "libANGLE/Caps.h"
#include "libANGLE/Compiler.h"
#include "libANGLE/Constants.h"
#include "libANGLE/Context.h"
#include "libANGLE/Debug.h"
#include "libANGLE/Display.h"
#include "libANGLE/MemoryShaderCache.h"
#include "libANGLE/Program.h"
#include "libANGLE/ResourceManager.h"
#include "libANGLE/renderer/GLImplFactory.h"
#include "libANGLE/renderer/ShaderImpl.h"
#include "libANGLE/trace.h"
#include "platform/autogen/FrontendFeatures_autogen.h"

namespace gl
{

namespace
{
// Bumped when the CompiledShaderState serialization format changes (e.g. the originalLocalSize
// field added for work group size compatibility clamping).
constexpr uint32_t kShaderCacheIdentifier = 0x12345679;

// Environment variable (and associated Android property) for the path to read and write shader
// dumps
constexpr char kShaderDumpPathVarName[]       = "ANGLE_SHADER_DUMP_PATH";
constexpr char kEShaderDumpPathPropertyName[] = "debug.angle.shader_dump_path";

size_t ComputeShaderHash(const std::string &mergedSource)
{
    return std::hash<std::string>{}(mergedSource);
}

void GetSourceImpl(const std::string &source, GLsizei bufSize, GLsizei *length, char *buffer)
{
    int index = 0;

    if (bufSize > 0)
    {
        index = std::min(bufSize - 1, static_cast<GLsizei>(source.length()));
        ANGLE_UNSAFE_TODO(memcpy(buffer, source.c_str(), index));

        ANGLE_UNSAFE_TODO(buffer[index]) = '\0';
    }

    if (length)
    {
        *length = index;
    }
}

// Compatibility rewrites for SPIR-V compute shaders whose declared local work group size exceeds
// the device limits.  The LocalSize execution mode is rewritten to the clamped size so the driver
// accepts the pipeline, and the work group builtins are remapped so the shader keeps observing its
// declared (pre-clamp) work group geometry:
//
//   gl_WorkGroupID          = gl_GlobalInvocationID / declaredSize
//   gl_LocalInvocationID    = gl_GlobalInvocationID % declaredSize
//   gl_LocalInvocationIndex = lid.x + lid.y * sizeX + lid.z * sizeX * sizeY
//
// gl_GlobalInvocationID is already continuous across the scaled dispatch (see
// ContextVk::dispatchCompute), so the remapped values are exact for every in-range invocation.
// Shader code that dereferences gl_NumWorkGroups still observes the scaled group counts.
constexpr uint32_t kSpvMagic = 0x07230203;

constexpr uint32_t kOpEntryPoint        = 15;
constexpr uint32_t kOpExecutionMode     = 16;
constexpr uint32_t kOpTypeInt           = 21;
constexpr uint32_t kOpTypeFloat         = 22;
constexpr uint32_t kOpTypeVector        = 23;
constexpr uint32_t kOpTypeMatrix        = 24;
constexpr uint32_t kOpTypeArray         = 28;
constexpr uint32_t kOpTypeStruct        = 30;
constexpr uint32_t kOpTypePointer       = 32;
constexpr uint32_t kOpConstant          = 43;
constexpr uint32_t kOpConstantComposite = 44;
constexpr uint32_t kOpSpecConstant      = 50;
constexpr uint32_t kOpFunction          = 54;
constexpr uint32_t kOpFunctionParameter = 55;
constexpr uint32_t kOpVariable          = 59;
constexpr uint32_t kOpLoad              = 61;
constexpr uint32_t kOpStore             = 62;
constexpr uint32_t kOpDecorate          = 71;
constexpr uint32_t kOpMemberDecorate    = 72;
constexpr uint32_t kOpCompositeExtract  = 81;
constexpr uint32_t kOpIAdd              = 128;
constexpr uint32_t kOpIMul              = 132;
constexpr uint32_t kOpUDiv              = 134;
constexpr uint32_t kOpUMod              = 137;
constexpr uint32_t kOpAccessChain       = 65;
constexpr uint32_t kOpInBoundsAccessChain = 66;
constexpr uint32_t kOpControlBarrier    = 224;
constexpr uint32_t kOpLabel             = 248;

constexpr uint32_t kStorageClassInput    = 1;
constexpr uint32_t kStorageClassWorkgroup = 4;
constexpr uint32_t kStorageClassPrivate  = 6;
constexpr uint32_t kStorageClassFunction = 7;

constexpr uint32_t kDecorationArrayStride  = 6;
constexpr uint32_t kDecorationMatrixStride = 7;
constexpr uint32_t kDecorationBuiltIn      = 11;
constexpr uint32_t kDecorationOffset       = 35;

constexpr uint32_t kBuiltInNumWorkgroups        = 24;
constexpr uint32_t kBuiltInWorkgroupId          = 26;
constexpr uint32_t kBuiltInLocalInvocationId    = 27;
constexpr uint32_t kBuiltInGlobalInvocationId   = 28;
constexpr uint32_t kBuiltInLocalInvocationIndex = 29;

constexpr uint32_t kExecutionModelGLCompute = 5;
constexpr uint32_t kExecutionModeLocalSize  = 17;

struct SpirvInst
{
    uint32_t offset;  // Word offset of the instruction in the module.
    uint32_t length;  // Word count, including the opcode word.
    uint32_t opcode;
};

// Result flags of PatchSpirvForClampedLocalSize for caller-side diagnostics.
struct SpirvClampPatchResult
{
    bool hasControlBarrier = false;  // Module contains OpControlBarrier.
    bool usesNumWorkgroups = false;  // Shader dereferences gl_NumWorkGroups.
    bool emulatedBuiltins  = false;  // Work group builtins were remapped.
    bool emulationFailed   = false;  // Builtins present but could not be remapped.
};

void PatchSpirvLocalSizeWords(sh::BinaryBlob &blob, const sh::WorkGroupSize &localSize)
{
    // Skip the 5-word module header before the instructions.
    constexpr uint32_t kHeaderWords = 5;
    size_t word                     = kHeaderWords;
    while (word < blob.size())
    {
        const uint32_t wordCount = blob[word] >> 16;
        const uint32_t opcode    = blob[word] & 0xFFFF;
        if (wordCount == 0)
        {
            // Invalid instruction; bail out instead of looping forever.
            break;
        }
        if (opcode == kOpExecutionMode && wordCount >= 6 && word + 6 <= blob.size() &&
            blob[word + 2] == kExecutionModeLocalSize)
        {
            blob[word + 3] = static_cast<uint32_t>(localSize[0]);
            blob[word + 4] = static_cast<uint32_t>(localSize[1]);
            blob[word + 5] = static_cast<uint32_t>(localSize[2]);
        }
        word += wordCount;
    }
}

void PatchSpirvLocalSize(sh::BinaryBlob &blob, const sh::WorkGroupSize &localSize)
{
    PatchSpirvLocalSizeWords(blob, localSize);
}

// Rewrites a clamped compute shader module: rewrites the LocalSize execution modes in place and
// remaps the work group builtins to the declared (original) geometry.  Returns diagnostics; on
// failure the module is left with only the LocalSize rewrite applied.
SpirvClampPatchResult PatchSpirvForClampedLocalSize(sh::BinaryBlob &blob,
                                                    const sh::WorkGroupSize &originalLocalSize,
                                                    const sh::WorkGroupSize &clampedLocalSize)
{
    SpirvClampPatchResult result;

    if (blob.size() < 5 || blob[0] != kSpvMagic)
    {
        result.emulationFailed = true;
        return result;
    }

    PatchSpirvLocalSizeWords(blob, clampedLocalSize);

    // Scan the instructions, skipping the 5-word module header.
    constexpr uint32_t kHeaderWords = 5;
    std::vector<SpirvInst> insts;
    for (uint32_t word = kHeaderWords; word < blob.size();)
    {
        const uint32_t wordCount = blob[word] >> 16;
        const uint32_t opcode    = blob[word] & 0xFFFF;
        if (wordCount == 0 || word + wordCount > blob.size())
        {
            result.emulationFailed = true;
            return result;
        }
        insts.push_back({word, wordCount, opcode});
        word += wordCount;
    }

    // Collect the relevant information.
    std::unordered_map<uint32_t, uint32_t> builtinOfVar;     // var id -> builtin number
    std::unordered_map<uint32_t, uint32_t> typeOfVar;        // var id -> result type id
    std::unordered_map<uint32_t, uint32_t> storageOfVar;     // var id -> storage class
    std::unordered_map<uint32_t, uint32_t> typeInstIndex;    // type id -> index in insts
    std::unordered_map<uint32_t, uint32_t> inputPtrOfPointee;  // pointee type -> Input ptr type
    uint32_t firstTypeOffset = 0;  // Word offset of the first OpType* (end of the annotation section).

    for (size_t i = 0; i < insts.size(); ++i)
    {
        const SpirvInst &inst = insts[i];
        // OpTypeVoid (19) through OpTypeFunction (33) are the type-definition opcodes.
        if (firstTypeOffset == 0 && inst.opcode >= 19 && inst.opcode <= 33)
        {
            firstTypeOffset = inst.offset;
        }
        switch (inst.opcode)
        {
            case kOpControlBarrier:
                result.hasControlBarrier = true;
                break;
            case kOpDecorate:
                if (inst.length >= 4 && blob[inst.offset + 2] == kDecorationBuiltIn)
                {
                    builtinOfVar[blob[inst.offset + 1]] = blob[inst.offset + 3];
                }
                break;
            case kOpVariable:
                if (inst.length >= 4)
                {
                    const uint32_t varId     = blob[inst.offset + 2];
                    typeOfVar[varId]         = blob[inst.offset + 1];
                    storageOfVar[varId]      = blob[inst.offset + 3];
                }
                break;
            case kOpTypeInt:
            case kOpTypeVector:
            case kOpTypePointer:
                if (inst.length >= 3)
                {
                    typeInstIndex[blob[inst.offset + 1]] = static_cast<uint32_t>(i);
                }
                if (inst.opcode == kOpTypePointer && inst.length >= 4 &&
                    blob[inst.offset + 2] == kStorageClassInput)
                {
                    inputPtrOfPointee[blob[inst.offset + 3]] = blob[inst.offset + 1];
                }
                break;
            default:
                break;
        }
    }

    // Identify the builtin input variables.
    auto findBuiltinVar = [&](uint32_t builtin) -> uint32_t {
        for (const auto &iter : builtinOfVar)
        {
            if (iter.second == builtin && storageOfVar[iter.first] == kStorageClassInput)
            {
                return iter.first;
            }
        }
        return 0;
    };

    for (const auto &iter : builtinOfVar)
    {
        if (iter.second == kBuiltInNumWorkgroups && storageOfVar[iter.first] == kStorageClassInput)
        {
            result.usesNumWorkgroups = true;
        }
    }

    uint32_t globalIdVar       = findBuiltinVar(kBuiltInGlobalInvocationId);
    const uint32_t workGroupVar = findBuiltinVar(kBuiltInWorkgroupId);
    const uint32_t localIdVar   = findBuiltinVar(kBuiltInLocalInvocationId);
    const uint32_t localIdxVar  = findBuiltinVar(kBuiltInLocalInvocationIndex);

    if (workGroupVar == 0 && localIdVar == 0 && localIdxVar == 0)
    {
        // Nothing to remap.
        return result;
    }

    // glslang only emits an Input variable for builtins the shader actually references.  A shader
    // can use gl_WorkGroupID / gl_LocalInvocationID without ever using gl_GlobalInvocationID, in
    // which case we must synthesize the GlobalInvocationId input variable ourselves (including its
    // decoration and entry point interface entry) to drive the remapping.
    const bool injectGlobalIdVar = (globalIdVar == 0);

    // Variables have pointer types; resolve the value type behind them.
    const auto pointeeOf = [&](uint32_t typeId) -> uint32_t {
        uint32_t resolved = typeId;
        for (int depth = 0; depth < 4 && typeInstIndex.count(resolved) == 1; ++depth)
        {
            const SpirvInst &typeInst = insts[typeInstIndex.at(resolved)];
            if (typeInst.opcode != kOpTypePointer || typeInst.length < 4)
            {
                break;
            }
            resolved = blob[typeInst.offset + 3];
        }
        return resolved;
    };

    // Derive the uvec3 value type from gl_GlobalInvocationID when present, otherwise from the
    // vector-valued work group builtins that are present.
    const uint32_t vecVarId = injectGlobalIdVar
                                  ? (workGroupVar != 0 ? workGroupVar : localIdVar)
                                  : globalIdVar;
    const auto globalIdTypeIter = typeInstIndex.find(pointeeOf(typeOfVar[vecVarId]));
    if (globalIdTypeIter == typeInstIndex.end())
    {
        result.emulationFailed = true;
        return result;
    }
    const SpirvInst &vecInst = insts[globalIdTypeIter->second];
    if (vecInst.opcode != kOpTypeVector || vecInst.length < 4 ||
        blob[vecInst.offset + 3] != 3)
    {
        result.emulationFailed = true;
        return result;
    }
    const uint32_t vecType = blob[vecInst.offset + 1];
    const auto scalarTypeIter = typeInstIndex.find(blob[vecInst.offset + 2]);
    if (scalarTypeIter == typeInstIndex.end())
    {
        result.emulationFailed = true;
        return result;
    }
    const SpirvInst &intInst = insts[scalarTypeIter->second];
    if (intInst.opcode != kOpTypeInt || intInst.length < 4 || blob[intInst.offset + 2] != 32 ||
        blob[intInst.offset + 3] != 0)
    {
        result.emulationFailed = true;
        return result;
    }
    const uint32_t scalarType = blob[intInst.offset + 1];

    // The remapped builtins must use the same value types.
    if ((workGroupVar != 0 && pointeeOf(typeOfVar[workGroupVar]) != vecType) ||
        (localIdVar != 0 && pointeeOf(typeOfVar[localIdVar]) != vecType) ||
        (localIdxVar != 0 && pointeeOf(typeOfVar[localIdxVar]) != scalarType))
    {
        result.emulationFailed = true;
        return result;
    }

    // Allocate fresh <id>s for the injected instructions.
    uint32_t nextId = blob[3];
    const auto newId = [&nextId]() { return nextId++; };

    const uint32_t cSizeX = newId();
    const uint32_t cSizeY = newId();
    const uint32_t cSizeZ = newId();
    const uint32_t cSizeVec = newId();
    if (injectGlobalIdVar)
    {
        globalIdVar = newId();
    }
    const uint32_t newInputVecPtrType =
        injectGlobalIdVar && inputPtrOfPointee.count(vecType) == 0 ? newId() : 0;
    std::unordered_map<uint32_t, uint32_t> remapVar;  // builtin var id -> private var id

    // The remapped builtins may also be accessed component-wise through access chains on the
    // input pointer.  Those chains need to be re-based onto the private variable, and their
    // result types re-pointed at a Private-storage pointer type with the same pointee.  Collect
    // the pointee types that need a Private pointer twin.
    std::vector<uint32_t> accessChainPointees;
    {
        const auto isRemappedBuiltinVar = [&builtinOfVar](uint32_t varId) {
            const auto iter = builtinOfVar.find(varId);
            return iter != builtinOfVar.end() &&
                   (iter->second == kBuiltInWorkgroupId ||
                    iter->second == kBuiltInLocalInvocationId ||
                    iter->second == kBuiltInLocalInvocationIndex);
        };
        for (const SpirvInst &inst : insts)
        {
            if (inst.opcode != kOpAccessChain && inst.opcode != kOpInBoundsAccessChain)
            {
                continue;
            }
            if (inst.length >= 4 && isRemappedBuiltinVar(blob[inst.offset + 3]))
            {
                accessChainPointees.push_back(pointeeOf(blob[inst.offset + 1]));
            }
        }
    }

    // Build the module-scope instructions (pointer types, constants and private variables).
    std::vector<uint32_t> globals;
    const auto emit = [&globals](uint32_t opcode, std::initializer_list<uint32_t> operands) {
        globals.push_back((static_cast<uint32_t>(operands.size()) + 1) << 16 | opcode);
        for (uint32_t operand : operands)
        {
            globals.push_back(operand);
        }
    };

    if (injectGlobalIdVar)
    {
        uint32_t inputVecPtrType = 0;
        const auto inputPtrIter  = inputPtrOfPointee.find(vecType);
        if (inputPtrIter != inputPtrOfPointee.end())
        {
            inputVecPtrType = inputPtrIter->second;
        }
        else
        {
            inputVecPtrType = newInputVecPtrType;
            emit(kOpTypePointer, {inputVecPtrType, kStorageClassInput, vecType});
        }
        emit(kOpVariable, {inputVecPtrType, globalIdVar, kStorageClassInput});
    }

    // Private-storage pointer types for the remapped variables and access chains.
    std::unordered_map<uint32_t, uint32_t> privatePtrOfType;  // pointee type -> private ptr type
    privatePtrOfType.emplace(vecType, 0).first->second    = newId();
    privatePtrOfType.emplace(scalarType, 0).first->second = newId();
    for (uint32_t pointee : accessChainPointees)
    {
        privatePtrOfType.emplace(pointee, 0);
    }
    for (auto &iter : privatePtrOfType)
    {
        if (iter.second == 0)
        {
            iter.second = newId();
        }
    }
    for (const auto &iter : privatePtrOfType)
    {
        emit(kOpTypePointer, {iter.second, kStorageClassPrivate, iter.first});
    }

    emit(kOpConstant, {scalarType, cSizeX, static_cast<uint32_t>(originalLocalSize[0])});
    emit(kOpConstant, {scalarType, cSizeY, static_cast<uint32_t>(originalLocalSize[1])});
    emit(kOpConstant, {scalarType, cSizeZ, static_cast<uint32_t>(originalLocalSize[2])});
    emit(kOpConstantComposite, {vecType, cSizeVec, cSizeX, cSizeY, cSizeZ});

    const bool needLocalId = localIdVar != 0 || localIdxVar != 0;
    if (workGroupVar != 0)
    {
        const uint32_t var = newId();
        remapVar[workGroupVar] = var;
        emit(kOpVariable, {privatePtrOfType.at(vecType), var, kStorageClassPrivate});
    }
    if (localIdVar != 0)
    {
        const uint32_t var = newId();
        remapVar[localIdVar] = var;
        emit(kOpVariable, {privatePtrOfType.at(vecType), var, kStorageClassPrivate});
    }
    uint32_t cSizeXY = 0;
    if (localIdxVar != 0)
    {
        const uint32_t var = newId();
        remapVar[localIdxVar] = var;
        emit(kOpVariable, {privatePtrOfType.at(scalarType), var, kStorageClassPrivate});

        cSizeXY = newId();
        emit(kOpConstant,
             {scalarType, cSizeXY,
              static_cast<uint32_t>(originalLocalSize[0]) *
                  static_cast<uint32_t>(originalLocalSize[1])});
    }

    // Build the per-entry-point computations.
    struct EntryPointPatch
    {
        uint32_t insertOffset;       // Word offset to insert at.
        std::vector<uint32_t> words;
    };
    std::vector<EntryPointPatch> patches;
    bool foundFirstFunction = false;

    if (injectGlobalIdVar)
    {
        if (firstTypeOffset == 0)
        {
            result.emulationFailed = true;
            return result;
        }
        // OpDecorate must be placed in the annotation section, before any type definition.
        EntryPointPatch annotatePatch;
        annotatePatch.insertOffset = firstTypeOffset;
        annotatePatch.words        = {(4u << 16) | kOpDecorate,
                                      globalIdVar,
                                      kDecorationBuiltIn,
                                      kBuiltInGlobalInvocationId};
        patches.push_back(std::move(annotatePatch));
    }

    for (size_t i = 0; i < insts.size(); ++i)
    {
        const SpirvInst &inst = insts[i];
        if (inst.opcode != kOpFunction)
        {
            continue;
        }
        if (!foundFirstFunction)
        {
            // Module-scope instructions must precede the first function.
            foundFirstFunction = true;
            patches.push_back({inst.offset, std::move(globals)});
        }

        // Is this function a GLCompute entry point?
        bool isComputeEntryPoint = false;
        for (const SpirvInst &candidate : insts)
        {
            if (candidate.opcode != kOpEntryPoint)
            {
                continue;
            }
            if (blob[candidate.offset + 2] != blob[inst.offset + 2])
            {
                continue;
            }
            if (blob[candidate.offset + 1] == kExecutionModelGLCompute)
            {
                isComputeEntryPoint = true;
            }
            break;
        }
        if (!isComputeEntryPoint)
        {
            continue;
        }

        // Find the entry block: skip the function parameters, then the leading function-scope
        // variables of the entry block, and insert the computation before the first real
        // instruction.
        size_t j = i + 1;
        while (j < insts.size() && insts[j].opcode == kOpFunctionParameter)
        {
            ++j;
        }
        if (j >= insts.size() || insts[j].opcode != kOpLabel)
        {
            result.emulationFailed = true;
            return result;
        }
        ++j;
        while (j < insts.size() && insts[j].opcode == kOpVariable &&
               blob[insts[j].offset + 3] == kStorageClassFunction)
        {
            ++j;
        }
        if (j >= insts.size())
        {
            result.emulationFailed = true;
            return result;
        }

        EntryPointPatch patch;
        patch.insertOffset = insts[j].offset;

        const auto emitFn = [&patch](uint32_t opcode, std::initializer_list<uint32_t> operands) {
            patch.words.push_back((static_cast<uint32_t>(operands.size()) + 1) << 16 | opcode);
            for (uint32_t operand : operands)
            {
                patch.words.push_back(operand);
            }
        };

        const uint32_t globalIdLoad = newId();
        emitFn(kOpLoad, {vecType, globalIdLoad, globalIdVar});

        if (workGroupVar != 0)
        {
            const uint32_t workGroupId = newId();
            emitFn(kOpUDiv, {vecType, workGroupId, globalIdLoad, cSizeVec});
            emitFn(kOpStore, {remapVar[workGroupVar], workGroupId});
        }
        if (needLocalId)
        {
            const uint32_t localId = newId();
            emitFn(kOpUMod, {vecType, localId, globalIdLoad, cSizeVec});
            if (localIdVar != 0)
            {
                emitFn(kOpStore, {remapVar[localIdVar], localId});
            }
            if (localIdxVar != 0)
            {
                const uint32_t localX = newId();
                const uint32_t localY = newId();
                const uint32_t localZ = newId();
                const uint32_t scaledY = newId();
                const uint32_t xyId    = newId();
                const uint32_t scaledZ = newId();
                const uint32_t indexId = newId();
                emitFn(kOpCompositeExtract, {scalarType, localX, localId, 0});
                emitFn(kOpCompositeExtract, {scalarType, localY, localId, 1});
                emitFn(kOpCompositeExtract, {scalarType, localZ, localId, 2});
                emitFn(kOpIMul, {scalarType, scaledY, localY, cSizeX});
                emitFn(kOpIAdd, {scalarType, xyId, localX, scaledY});
                emitFn(kOpIMul, {scalarType, scaledZ, localZ, cSizeXY});
                emitFn(kOpIAdd, {scalarType, indexId, xyId, scaledZ});
                emitFn(kOpStore, {remapVar[localIdxVar], indexId});
            }
        }
        patches.push_back(std::move(patch));
    }

    if (!foundFirstFunction)
    {
        result.emulationFailed = true;
        return result;
    }

    // Rebuild the module with the insertions and the OpLoad redirections.  The module header is
    // copied verbatim first (with the <id> bound updated afterwards).
    size_t insertedWords = 0;
    for (const EntryPointPatch &patch : patches)
    {
        insertedWords += patch.words.size();
    }
    std::vector<uint32_t> out;
    out.reserve(blob.size() + insertedWords);
    out.insert(out.end(), blob.begin(), blob.begin() + kHeaderWords);

    size_t patchIndex = 0;
    std::sort(patches.begin(), patches.end(),
              [](const EntryPointPatch &a, const EntryPointPatch &b) {
                  return a.insertOffset < b.insertOffset;
              });

    for (const SpirvInst &inst : insts)
    {
        while (patchIndex < patches.size() && patches[patchIndex].insertOffset == inst.offset)
        {
            out.insert(out.end(), patches[patchIndex].words.begin(),
                       patches[patchIndex].words.end());
            ++patchIndex;
        }
        const size_t base = out.size();
        out.insert(out.end(), blob.begin() + inst.offset,
                   blob.begin() + inst.offset + inst.length);
        if (injectGlobalIdVar && inst.opcode == kOpEntryPoint && inst.length >= 4 &&
            blob[inst.offset + 1] == kExecutionModelGLCompute)
        {
            // Expose the synthesized GlobalInvocationId input to the entry point.
            out.push_back(globalIdVar);
            out[base] = (inst.length + 1) << 16 | kOpEntryPoint;
        }
        if (inst.opcode == kOpLoad && inst.length >= 4)
        {
            const auto remapIter = remapVar.find(blob[inst.offset + 3]);
            if (remapIter != remapVar.end())
            {
                out[base + 3] = remapIter->second;
            }
        }
        else if ((inst.opcode == kOpAccessChain || inst.opcode == kOpInBoundsAccessChain) &&
                 inst.length >= 4)
        {
            const auto remapIter = remapVar.find(blob[inst.offset + 3]);
            if (remapIter != remapVar.end())
            {
                // Re-base the chain onto the private variable and re-type the result pointer.
                out[base + 3] = remapIter->second;
                const auto ptrIter = privatePtrOfType.find(pointeeOf(blob[inst.offset + 1]));
                if (ptrIter != privatePtrOfType.end())
                {
                    out[base + 1] = ptrIter->second;
                }
            }
        }
    }

    if (patchIndex != patches.size())
    {
        // A patch did not anchor to any instruction; the module would be invalid.
        result.emulationFailed = true;
        return result;
    }

    out[3] = nextId;  // Update the <id> bound in the header.
    blob = std::move(out);
    result.emulatedBuiltins = true;
    return result;
}

// Compatibility rewrite for SPIR-V compute shaders whose static Workgroup (shared) memory
// exceeds the device's maxComputeSharedMemorySize.  Desktop-oriented shader packs sometimes
// declare shared arrays larger than mobile hardware supports.  Rather than failing the compile,
// the lengths of the OpTypeArray types reachable from Workgroup variables are reduced (via fresh
// OpConstant definitions so that other uses of the original length constants are untouched) until
// the estimated static Workgroup footprint fits within the device limit.  Shaders that rely on the
// full shared array will read/write out of bounds, so this is a best-effort compatibility
// relaxation accompanied by a release-visible warning.
struct SpirvSharedMemoryPatchResult
{
    uint32_t originalBytes = 0;
    uint32_t patchedBytes  = 0;
    bool reduced           = false;
};

struct NewSpirvConstant
{
    uint32_t id;
    uint32_t typeId;
    uint32_t value;
};

SpirvSharedMemoryPatchResult PatchSpirvSharedMemoryLimit(sh::BinaryBlob &blob,
                                                         uint32_t maxSharedMemory)
{
    SpirvSharedMemoryPatchResult result;
    if (blob.size() < 5 || blob[0] != kSpvMagic)
    {
        return result;
    }

    constexpr uint32_t kHeaderWords = 5;
    std::vector<SpirvInst> insts;
    for (uint32_t word = kHeaderWords; word < blob.size();)
    {
        const uint32_t wordCount = blob[word] >> 16;
        const uint32_t opcode    = blob[word] & 0xFFFF;
        if (wordCount == 0 || word + wordCount > blob.size())
        {
            return result;
        }
        insts.push_back({word, wordCount, opcode});
        word += wordCount;
    }

    std::unordered_map<uint32_t, uint32_t> typeInstIndex;   // type id -> index in insts
    std::unordered_map<uint32_t, uint32_t> constValue;      // const id -> literal
    std::unordered_map<uint32_t, uint32_t> constType;       // const id -> result type id
    std::unordered_map<uint32_t, uint32_t> arrayStride;     // array type id -> stride bytes
    std::unordered_map<uint32_t, uint32_t> matrixStride;    // matrix type id -> stride bytes
    std::unordered_map<uint32_t, std::unordered_map<uint32_t, uint32_t>> memberOffset;
    std::vector<uint32_t> workgroupVarPointeeTypes;

    for (size_t i = 0; i < insts.size(); ++i)
    {
        const SpirvInst &inst = insts[i];
        switch (inst.opcode)
        {
            case kOpTypeInt:
            case kOpTypeFloat:
            case kOpTypeVector:
            case kOpTypeMatrix:
            case kOpTypeArray:
            case kOpTypeStruct:
            case kOpTypePointer:
                if (inst.length >= 3)
                {
                    typeInstIndex[blob[inst.offset + 1]] = static_cast<uint32_t>(i);
                }
                break;
            case kOpConstant:
            case kOpSpecConstant:
                if (inst.length >= 4)
                {
                    constValue[blob[inst.offset + 2]] = blob[inst.offset + 3];
                    constType[blob[inst.offset + 2]]  = blob[inst.offset + 1];
                }
                break;
            case kOpDecorate:
                if (inst.length >= 4)
                {
                    const uint32_t target = blob[inst.offset + 1];
                    const uint32_t deco   = blob[inst.offset + 2];
                    if (deco == kDecorationArrayStride)
                    {
                        arrayStride[target] = blob[inst.offset + 3];
                    }
                    else if (deco == kDecorationMatrixStride)
                    {
                        matrixStride[target] = blob[inst.offset + 3];
                    }
                }
                break;
            case kOpMemberDecorate:
                if (inst.length >= 6 && blob[inst.offset + 4] == kDecorationOffset)
                {
                    memberOffset[blob[inst.offset + 1]][blob[inst.offset + 3]] =
                        blob[inst.offset + 5];
                }
                break;
            case kOpVariable:
                if (inst.length >= 4 && blob[inst.offset + 3] == kStorageClassWorkgroup)
                {
                    const auto ptrIter = typeInstIndex.find(blob[inst.offset + 1]);
                    if (ptrIter != typeInstIndex.end() &&
                        insts[ptrIter->second].opcode == kOpTypePointer &&
                        insts[ptrIter->second].length >= 4)
                    {
                        workgroupVarPointeeTypes.push_back(
                            blob[insts[ptrIter->second].offset + 3]);
                    }
                }
                break;
            default:
                break;
        }
    }

    if (workgroupVarPointeeTypes.empty())
    {
        return result;
    }

    // Estimate the byte size of a SPIR-V type under std430 layout.  lenOverride maps OpTypeArray
    // instruction indices to their current (reduced) lengths; nullptr uses the original constants.
    // Use 64-bit accumulators so huge declared arrays cannot wrap around and appear small.
    const std::unordered_map<uint32_t, uint32_t> *lenOverride = nullptr;
    std::function<uint64_t(uint32_t)> typeSize = [&](uint32_t typeId) -> uint64_t {
        const auto iter = typeInstIndex.find(typeId);
        if (iter == typeInstIndex.end())
        {
            return 0;
        }
        const SpirvInst &inst = insts[iter->second];
        switch (inst.opcode)
        {
            case kOpTypeInt:
            case kOpTypeFloat:
                return (static_cast<uint64_t>(blob[inst.offset + 2]) + 7u) / 8u;
            case kOpTypeVector:
                return static_cast<uint64_t>(blob[inst.offset + 3]) *
                       typeSize(blob[inst.offset + 2]);
            case kOpTypeMatrix:
            {
                const auto ms = matrixStride.find(typeId);
                const uint64_t stride =
                    ms != matrixStride.end() ? ms->second : typeSize(blob[inst.offset + 2]);
                return static_cast<uint64_t>(blob[inst.offset + 3]) * stride;
            }
            case kOpTypeArray:
            {
                const auto cv = constValue.find(blob[inst.offset + 3]);
                uint64_t length = cv != constValue.end() ? cv->second : 0;
                if (lenOverride != nullptr)
                {
                    const auto ov = lenOverride->find(iter->second);
                    if (ov != lenOverride->end())
                    {
                        length = ov->second;
                    }
                }
                const auto as = arrayStride.find(typeId);
                const uint64_t stride =
                    as != arrayStride.end() ? as->second : typeSize(blob[inst.offset + 2]);
                return length * stride;
            }
            case kOpTypeStruct:
            {
                uint64_t total = 0;
                const auto mo  = memberOffset.find(typeId);
                for (uint32_t m = 0; inst.offset + 2 + m < inst.offset + inst.length; ++m)
                {
                    const uint64_t mSize = typeSize(blob[inst.offset + 2 + m]);
                    if (mo != memberOffset.end())
                    {
                        const auto off = mo->second.find(m);
                        const uint64_t memberOffsetValue =
                            off != mo->second.end() ? off->second : total;
                        total = std::max(total, memberOffsetValue + mSize);
                    }
                    else
                    {
                        total += mSize;
                    }
                }
                return total;
            }
            default:
                return 0;
        }
    };

    const auto computeTotal = [&]() {
        uint64_t total = 0;
        for (uint32_t typeId : workgroupVarPointeeTypes)
        {
            total += typeSize(typeId);
        }
        return total;
    };

    const auto saturateToUint32 = [](uint64_t value) {
        return static_cast<uint32_t>(
            std::min<uint64_t>(value, std::numeric_limits<uint32_t>::max()));
    };
    result.originalBytes = saturateToUint32(computeTotal());
    result.patchedBytes  = result.originalBytes;
    if (result.originalBytes <= maxSharedMemory)
    {
        return result;
    }

    // Collect all OpTypeArray instructions reachable from the Workgroup variable types.
    std::unordered_set<uint32_t> reachableArrays;
    std::function<void(uint32_t)> collectArrays = [&](uint32_t typeId) {
        const auto iter = typeInstIndex.find(typeId);
        if (iter == typeInstIndex.end())
        {
            return;
        }
        const SpirvInst &inst = insts[iter->second];
        switch (inst.opcode)
        {
            case kOpTypeArray:
                reachableArrays.insert(iter->second);
                collectArrays(blob[inst.offset + 2]);
                break;
            case kOpTypeVector:
            case kOpTypeMatrix:
            case kOpTypePointer:
                collectArrays(blob[inst.offset + 2]);
                break;
            case kOpTypeStruct:
                for (uint32_t m = 0; inst.offset + 2 + m < inst.offset + inst.length; ++m)
                {
                    collectArrays(blob[inst.offset + 2 + m]);
                }
                break;
            default:
                break;
        }
    };
    for (uint32_t typeId : workgroupVarPointeeTypes)
    {
        collectArrays(typeId);
    }

    // Halve the length of the largest contributing array each round until the total fits.
    std::unordered_map<uint32_t, uint32_t> overrides;   // array inst index -> current length
    std::unordered_map<uint32_t, uint32_t> newConstId;  // array inst index -> replacement const id
    std::vector<NewSpirvConstant> newConstants;
    uint32_t nextId = blob[3];
    constexpr uint32_t kMaxReductionIterations = 64;
    for (uint32_t iter = 0; iter < kMaxReductionIterations; ++iter)
    {
        lenOverride                = &overrides;
        const uint64_t currentTotal = computeTotal();
        if (currentTotal <= maxSharedMemory)
        {
            break;
        }

        uint32_t bestInstIndex    = 0;
        uint64_t bestContribution = 0;
        uint32_t bestLength       = 0;
        bool foundCandidate       = false;
        for (uint32_t instIndex : reachableArrays)
        {
            const SpirvInst &inst = insts[instIndex];
            const auto cv         = constValue.find(blob[inst.offset + 3]);
            if (cv == constValue.end() || cv->second <= 1)
            {
                continue;
            }
            const auto ov         = overrides.find(instIndex);
            const uint32_t length = ov != overrides.end() ? ov->second : cv->second;
            if (length <= 1)
            {
                continue;
            }
            const auto as = arrayStride.find(blob[inst.offset + 1]);
            const uint64_t stride =
                as != arrayStride.end() ? as->second : typeSize(blob[inst.offset + 2]);
            const uint64_t contribution = static_cast<uint64_t>(length) * stride;
            if (contribution > bestContribution)
            {
                bestContribution = contribution;
                bestInstIndex    = instIndex;
                bestLength       = length;
                foundCandidate   = true;
            }
        }
        if (!foundCandidate)
        {
            break;  // Cannot reduce further.
        }

        const uint32_t constTypeId = constType[blob[insts[bestInstIndex].offset + 3]];
        if (constTypeId == 0)
        {
            break;  // Cannot synthesize a new constant without knowing the integer type.
        }
        const uint32_t newLength = (bestLength + 1) / 2;
        overrides[bestInstIndex] = newLength;
        const uint32_t id        = nextId++;
        newConstId[bestInstIndex] = id;
        newConstants.push_back({id, constTypeId, newLength});
    }

    result.patchedBytes = saturateToUint32(computeTotal());
    lenOverride         = nullptr;
    if (newConstants.empty())
    {
        return result;
    }

    // Insert the new OpConstants before the first OpTypeArray that references them (so every use
    // is preceded by its definition), and rewrite each reduced array's Length operand.
    uint32_t insertBeforeInst = 0;
    bool foundInsertPoint     = false;
    for (size_t i = 0; i < insts.size(); ++i)
    {
        if (insts[i].opcode == kOpTypeArray)
        {
            insertBeforeInst = static_cast<uint32_t>(i);
            foundInsertPoint = true;
            break;
        }
    }
    if (!foundInsertPoint)
    {
        return result;
    }

    std::vector<uint32_t> out;
    out.reserve(blob.size() + newConstants.size() * 4);
    out.insert(out.end(), blob.begin(), blob.begin() + kHeaderWords);
    for (size_t i = 0; i < insts.size(); ++i)
    {
        if (i == insertBeforeInst)
        {
            for (const NewSpirvConstant &ci : newConstants)
            {
                out.push_back((4u << 16) | kOpConstant);
                out.push_back(ci.typeId);
                out.push_back(ci.id);
                out.push_back(ci.value);
            }
        }
        const SpirvInst &inst = insts[i];
        const size_t base     = out.size();
        out.insert(out.end(), blob.begin() + inst.offset,
                   blob.begin() + inst.offset + inst.length);
        const auto it = newConstId.find(static_cast<uint32_t>(i));
        if (it != newConstId.end())
        {
            out[base + 3] = it->second;  // OpTypeArray <id> <ElementType> <Length>
        }
    }
    out[3] = nextId;  // Update the <id> bound in the header.
    blob   = std::move(out);
    result.reduced = true;
    return result;
}

class CompileTask final : public angle::Closure
{
  public:
    // Translate and compile
    CompileTask(const angle::FrontendFeatures &frontendFeatures,
                ShHandle compilerHandle,
                ShShaderOutput outputType,
                const ShCompileOptions &options,
                std::shared_ptr<const std::string> source,
                size_t sourceHash,
                const SharedCompiledShaderState &compiledState,
                size_t maxComputeWorkGroupInvocations,
                size_t maxComputeSharedMemory,
                const std::array<GLint, 3> &maxComputeWorkGroupSize,
                std::shared_ptr<rx::ShaderTranslateTask> &&translateTask)
        : mFrontendFeatures(frontendFeatures),
          mMaxComputeWorkGroupInvocations(maxComputeWorkGroupInvocations),
          mMaxComputeSharedMemory(maxComputeSharedMemory),
          mMaxComputeWorkGroupSize(maxComputeWorkGroupSize),
          mCompilerHandle(compilerHandle),
          mOutputType(outputType),
          mOptions(options),
          mSource(source),
          mSourceHash(sourceHash),
          mCompiledState(compiledState),
          mTranslateTask(std::move(translateTask))
    {}

    // Load from binary
    CompileTask(const angle::FrontendFeatures &frontendFeatures,
                const SharedCompiledShaderState &compiledState,
                std::shared_ptr<rx::ShaderTranslateTask> &&translateTask)
        : mFrontendFeatures(frontendFeatures),
          mCompiledState(compiledState),
          mTranslateTask(std::move(translateTask))
    {}
    ~CompileTask() override = default;

    void operator()() override { mResult = compileImpl(); }

    angle::Result getResult()
    {
        // Note: this function is called from WaitCompileJobUnlocked(), and must therefore be
        // thread-safe if the linkJobIsThreadSafe feature is enabled.  Without linkJobIsThreadSafe,
        // the call will end up done in the main thread, which is the case for the GL backend (which
        // happens to be the only backend that actually does anything in getResult).
        //
        // Consequently, this function must not _write_ to anything, e.g. by trying to cache the
        // result of |mTranslateTask->getResult()|.
        ANGLE_TRY(mResult);
        ANGLE_TRY(mTranslateTask->getResult(mInfoLog));

        return angle::Result::Continue;
    }

    bool isCompilingInternally() { return mTranslateTask->isCompilingInternally(); }

    std::string &&getInfoLog() { return std::move(mInfoLog); }

  private:
    angle::Result compileImpl();
    angle::Result postTranslate();

    // Global constants that are safe to access by the worker thread
    const angle::FrontendFeatures &mFrontendFeatures;
    size_t mMaxComputeWorkGroupInvocations = 0;
    size_t mMaxComputeSharedMemory         = 0;
    std::array<GLint, 3> mMaxComputeWorkGroupSize = {0, 0, 0};

    // Access to the compile information.  Note that the compiler instance is kept alive until
    // resolveCompile.
    ShHandle mCompilerHandle = 0;
    ShShaderOutput mOutputType;
    ShCompileOptions mOptions;
    std::shared_ptr<const std::string> mSource;
    size_t mSourceHash = 0;
    SharedCompiledShaderState mCompiledState;

    std::shared_ptr<rx::ShaderTranslateTask> mTranslateTask;
    angle::Result mResult;
    std::string mInfoLog;
};

class CompileEvent final
{
  public:
    CompileEvent(const std::shared_ptr<CompileTask> &compileTask,
                 const std::shared_ptr<angle::WaitableEvent> &waitEvent)
        : mCompileTask(compileTask), mWaitableEvent(waitEvent)
    {}
    ~CompileEvent() = default;

    angle::Result wait()
    {
        ANGLE_TRACE_EVENT0("gpu.angle", "CompileEvent::wait");

        mWaitableEvent->wait();

        return mCompileTask->getResult();
    }
    bool isCompiling()
    {
        return !mWaitableEvent->isReady() || mCompileTask->isCompilingInternally();
    }

    std::string &&getInfoLog() { return std::move(mCompileTask->getInfoLog()); }

  private:
    std::shared_ptr<CompileTask> mCompileTask;
    std::shared_ptr<angle::WaitableEvent> mWaitableEvent;
};

angle::Result CompileTask::compileImpl()
{
    if (mCompilerHandle)
    {
        // Compiling from source

        // Call the translator and get the info log
        bool result = mTranslateTask->translate(mCompilerHandle, mOptions, *mSource);
        mInfoLog    = sh::GetInfoLog(mCompilerHandle);
        if (!result)
        {
            return angle::Result::Stop;
        }

        // Process the translation results itself; gather compilation info, substitute the shader if
        // being overriden, etc.
        return postTranslate();
    }
    else
    {
        // Loading from binary
        mTranslateTask->load(*mCompiledState.get());
        return angle::Result::Continue;
    }
}

angle::Result CompileTask::postTranslate()
{
    mCompiledState->buildCompiledShaderState(mCompilerHandle, mOutputType);

    ASSERT(!mCompiledState->translatedSource->empty() || !mCompiledState->compiledBinary.empty());

    // Compatibility-clamp the compute shader local size to the device limits.  The excess
    // coverage is emulated by scaling dispatch group counts (see ContextVk::dispatchCompute), so
    // the SPIR-V module's LocalSize must be rewritten to the clamped values as well.  This keeps
    // pipelines valid on devices whose limits are lower than what desktop-oriented shader packs
    // declare, which would otherwise be rejected (or worse, crash) by the driver.
    if (mCompiledState->shaderType == ShaderType::Compute)
    {
        const unsigned int sharedMemSize = sh::GetShaderSharedMemorySize(mCompilerHandle);

        // Desktop GL-style shader packs may omit the work group size declaration entirely.  The
        // translator then records (-1, -1, -1); default it to (1, 1, 1) like desktop GL.
        if (!mCompiledState->localSize.isDeclared())
        {
            mCompiledState->localSize.fill(1);
            mCompiledState->originalLocalSize = mCompiledState->localSize;

            AlwaysWarn(
                "Compute shader compatibility: local work group size is not specified; "
                "defaulting to (1, 1, 1).");

            if (!mCompiledState->compiledBinary.empty())
            {
                PatchSpirvLocalSize(mCompiledState->compiledBinary, mCompiledState->localSize);
            }
        }

        const size_t maxWorkGroupSize[3] = {
            static_cast<size_t>(mMaxComputeWorkGroupSize[0]),
            static_cast<size_t>(mMaxComputeWorkGroupSize[1]),
            static_cast<size_t>(mMaxComputeWorkGroupSize[2]),
        };

        size_t workGroupSize[3] = {static_cast<size_t>(mCompiledState->localSize[0]),
                                   static_cast<size_t>(mCompiledState->localSize[1]),
                                   static_cast<size_t>(mCompiledState->localSize[2])};
        bool clamped            = false;

        // Every clamped dimension must remain a divisor of the declared dimension.  Otherwise the
        // hardware work group boundaries no longer align with the emulated logical work groups:
        // dispatch scaling would over/under-shoot and gl_WorkGroupID / gl_LocalInvocationID (derived
        // from the contiguous gl_GlobalInvocationID) would be misassigned across invocations.
        // Keeping divisor alignment makes both the dispatch scaling and the builtin remapping exact.
        const auto largestDivisorUpTo = [](size_t value, size_t limit) -> size_t {
            if (value == 0)
            {
                return 1;
            }
            if (limit == 0 || value <= limit)
            {
                return value;
            }
            for (size_t k = (value + limit - 1) / limit; k <= value; ++k)
            {
                if (value % k == 0)
                {
                    return value / k;
                }
            }
            return 1;
        };
        const auto largestProperDivisor = [](size_t value) -> size_t {
            for (size_t k = 2; k <= value; ++k)
            {
                if (value % k == 0)
                {
                    return value / k;
                }
            }
            return 1;
        };

        // Clamp each dimension to the device max work group size, staying on a divisor.
        for (size_t dim = 0; dim < 3; ++dim)
        {
            const size_t adjusted = largestDivisorUpTo(workGroupSize[dim], maxWorkGroupSize[dim]);
            if (adjusted != workGroupSize[dim])
            {
                workGroupSize[dim] = adjusted;
                clamped            = true;
            }
        }

        // Reduce the product until it fits within the device invocation limit, replacing the
        // largest dimension with its largest proper divisor each round.  Total coverage is restored
        // by dispatch scaling.
        constexpr size_t kMaxReductionIterations = 64;
        for (size_t iter = 0; iter < kMaxReductionIterations; ++iter)
        {
            const uint64_t product = static_cast<uint64_t>(workGroupSize[0]) * workGroupSize[1] *
                                     workGroupSize[2];
            if (mMaxComputeWorkGroupInvocations == 0 ||
                product <= mMaxComputeWorkGroupInvocations)
            {
                break;
            }
            size_t largestDim = 0;
            for (size_t dim = 1; dim < 3; ++dim)
            {
                if (workGroupSize[dim] > workGroupSize[largestDim])
                {
                    largestDim = dim;
                }
            }
            if (workGroupSize[largestDim] <= 1)
            {
                break;  // Cannot reduce further.
            }
            workGroupSize[largestDim] = largestProperDivisor(workGroupSize[largestDim]);
            clamped                   = true;
        }

        if (clamped)
        {
            const sh::WorkGroupSize originalLocalSize = mCompiledState->localSize;
            for (size_t dim = 0; dim < 3; ++dim)
            {
                mCompiledState->localSize[dim] = static_cast<int>(workGroupSize[dim]);
            }
            mCompiledState->originalLocalSize = originalLocalSize;

            std::ostringstream warnStream;
            warnStream
                << "Compute shader compatibility: declared local work group size ("
                << originalLocalSize[0] << ", " << originalLocalSize[1] << ", "
                << originalLocalSize[2] << ") exceeds device limits (max size "
                << mMaxComputeWorkGroupSize[0] << " x " << mMaxComputeWorkGroupSize[1] << " x "
                << mMaxComputeWorkGroupSize[2] << ", max invocations "
                << mMaxComputeWorkGroupInvocations << "); clamped to ("
                << mCompiledState->localSize[0] << ", " << mCompiledState->localSize[1] << ", "
                << mCompiledState->localSize[2]
                << ") with dispatch group scaling.";
            AlwaysWarn(warnStream.str().c_str());

            SpirvClampPatchResult patchResult;
            if (!mCompiledState->compiledBinary.empty())
            {
                patchResult = PatchSpirvForClampedLocalSize(
                    mCompiledState->compiledBinary, originalLocalSize, mCompiledState->localSize);
                if (patchResult.emulatedBuiltins)
                {
                    AlwaysWarn(
                        "Compute shader compatibility: remapped gl_WorkGroupID, "
                        "gl_LocalInvocationID and gl_LocalInvocationIndex to the declared work "
                        "group geometry.");
                }
                if (patchResult.emulationFailed)
                {
                    AlwaysWarn(
                        "Compute shader compatibility: could not remap work group builtins; "
                        "gl_WorkGroupID / gl_LocalInvocationID reflect the clamped work group "
                        "size.");
                }
                if (patchResult.usesNumWorkgroups)
                {
                    AlwaysWarn(
                        "Compute shader compatibility: gl_NumWorkGroups reflects the scaled "
                        "dispatch group counts.");
                }
            }

            // A work group split across multiple hardware work groups cannot preserve shared
            // memory semantics: barrier() only synchronizes invocations within a hardware work
            // group, so cross-invocation data exchange through shared variables would read stale
            // or undefined values.  Fail the compile instead of silently rendering garbage.
            if (sharedMemSize > 0)
            {
                std::ostringstream sharedStream;
                sharedStream
                    << "\nCompute shader declares shared memory and a work group size ("
                    << originalLocalSize[0] << ", " << originalLocalSize[1] << ", "
                    << originalLocalSize[2] << ") exceeding the device limits (clamped to "
                    << mCompiledState->localSize[0] << ", " << mCompiledState->localSize[1]
                    << ", " << mCompiledState->localSize[2]
                    << "); the logical work group would be split across hardware work "
                       "groups, so shared memory and barrier semantics cannot be preserved.";
                mInfoLog += sharedStream.str();
                return angle::Result::Stop;
            }
            if (patchResult.hasControlBarrier)
            {
                AlwaysWarn(
                    "Compute shader compatibility: the shader uses barrier() with a split work "
                    "group; barrier only synchronizes invocations within a hardware work group "
                    "and cross-invocation ordering is not preserved.");
            }
        }

        if (sharedMemSize > mMaxComputeSharedMemory)
        {
            // Compatibility relaxation: reduce the Workgroup array lengths in SPIR-V so the
            // static shared memory footprint fits the device limit instead of failing the compile.
            SpirvSharedMemoryPatchResult patchResult;
            if (!mCompiledState->compiledBinary.empty())
            {
                patchResult = PatchSpirvSharedMemoryLimit(
                    mCompiledState->compiledBinary,
                    static_cast<uint32_t>(mMaxComputeSharedMemory));
            }

            std::ostringstream sharedStream;
            sharedStream
                << "Compute shader compatibility: declared shared memory (" << sharedMemSize
                << " bytes) exceeds GL_MAX_COMPUTE_SHARED_MEMORY_SIZE (" << mMaxComputeSharedMemory
                << " bytes)";
            if (patchResult.reduced)
            {
                sharedStream << "; reduced Workgroup array lengths to approximately "
                             << patchResult.patchedBytes
                             << " bytes (out-of-bounds shared accesses may produce garbage).";
            }
            else
            {
                sharedStream << "; could not reduce Workgroup array lengths, proceeding with the "
                                "declared size.";
            }
            AlwaysWarn(sharedStream.str().c_str());
        }
    }

    bool substitutedTranslatedShader = false;
    const char *suffix               = "translated";
    if (mFrontendFeatures.enableTranslatedShaderSubstitution.enabled)
    {
        // To support reading/writing compiled binaries (SPIR-V representation), need more file
        // input/output facilities, and figure out the byte ordering of writing the 32-bit words to
        // disk.
        if (!mCompiledState->compiledBinary.empty())
        {
            INFO() << "Can not substitute compiled binary (SPIR-V) shaders yet";
        }
        else
        {
            std::string substituteShaderPath = GetShaderDumpFilePath(mSourceHash, suffix);

            std::string substituteShader;
            if (angle::ReadFileToString(substituteShaderPath, &substituteShader))
            {
                mCompiledState->translatedSource =
                    std::make_shared<std::string>(std::move(substituteShader));
                substitutedTranslatedShader      = true;
                INFO() << "Translated shader substitute found, loading from "
                       << substituteShaderPath;
            }
        }
    }

    // Only dump translated shaders that have not been previously substituted. It would write the
    // same data back to the file.
    if (mFrontendFeatures.dumpTranslatedShaders.enabled && !substitutedTranslatedShader)
    {
        if (!mCompiledState->compiledBinary.empty())
        {
            INFO() << "Can not dump compiled binary (SPIR-V) shaders yet";
        }
        else
        {
            std::string dumpFile = GetShaderDumpFilePath(mSourceHash, suffix);
            writeFile(dumpFile.c_str(), *mCompiledState->translatedSource);
            INFO() << "Dumped translated source: " << dumpFile;
        }
    }

#if defined(ANGLE_ENABLE_ASSERTS)
    if (!mCompiledState->compiledBinary.empty())
    {
        // Suffix the translated shader with commented out un-translated shader.
        // Useful in diagnostics tools which capture the shader source.
        std::ostringstream shaderStream;
        shaderStream << "\n";
        shaderStream << "// GLSL\n";
        shaderStream << "//\n";

        std::istringstream inputSourceStream(*mSource);
        std::string line;
        while (std::getline(inputSourceStream, line))
        {
            // Remove null characters from the source line
            std::erase(line, '\0');

            shaderStream << "// " << line;

            // glslang complains if a comment ends with backslash
            if (!line.empty() && line.back() == '\\')
            {
                shaderStream << "\\";
            }

            shaderStream << std::endl;
        }
        mCompiledState->translatedSource =
            std::make_shared<std::string>(*mCompiledState->translatedSource + shaderStream.str());
    }
#endif  // defined(ANGLE_ENABLE_ASSERTS)

    // Let the backend process the result of the compilation.  For the GL backend, this means
    // kicking off compilation internally.  Some of the other backends fill in their internal
    // "compiled state" at this point.
    mTranslateTask->postTranslate(mCompilerHandle, *mCompiledState.get());

    return angle::Result::Continue;
}

angle::JobThreadSafety GetTranslateTaskThreadSafety(const Context *context)
{
    // The GL backend relies on the driver's internal parallel compilation, and thus does not use a
    // thread to compile.  A front-end feature selects whether the single-threaded pool must be
    // used.
    return context->getFrontendFeatures().compileJobIsThreadSafe.enabled
               ? angle::JobThreadSafety::Safe
               : angle::JobThreadSafety::Unsafe;
}

}  // anonymous namespace

const char *GetShaderTypeString(ShaderType type)
{
    switch (type)
    {
        case ShaderType::Vertex:
            return "VERTEX";

        case ShaderType::Fragment:
            return "FRAGMENT";

        case ShaderType::Compute:
            return "COMPUTE";

        case ShaderType::Geometry:
            return "GEOMETRY";

        case ShaderType::TessControl:
            return "TESS_CONTROL";

        case ShaderType::TessEvaluation:
            return "TESS_EVALUATION";

        default:
            UNREACHABLE();
            return "";
    }
}

std::string GetShaderDumpFileDirectory()
{
    // Check the environment variable for the path to save and read shader dump files.
    std::string environmentVariableDumpDir =
        angle::GetAndSetEnvironmentVarOrUnCachedAndroidProperty(kShaderDumpPathVarName,
                                                                kEShaderDumpPathPropertyName);
    if (!environmentVariableDumpDir.empty() && environmentVariableDumpDir.compare("0") != 0)
    {
        return environmentVariableDumpDir;
    }

    // Fall back to the temp dir. If that doesn't exist, use the current working directory.
    return angle::GetTempDirectory().valueOr("");
}

std::string GetShaderDumpFileName(size_t shaderHash)
{
    std::stringstream name;
    name << shaderHash << ".essl";
    return name.str();
}

std::string GetShaderDumpFilePath(size_t shaderHash, const char *suffix)
{
    std::stringstream path;
    std::string shaderDumpDir = GetShaderDumpFileDirectory();
    if (!shaderDumpDir.empty())
    {
        path << shaderDumpDir << "/";
    }
    path << shaderHash << "." << suffix;

    return path.str();
}

struct CompileJob
{
    virtual ~CompileJob() = default;
    virtual bool wait() { return compileEvent->wait() == angle::Result::Continue; }

    std::unique_ptr<CompileEvent> compileEvent;
    ShCompilerInstance shCompilerInstance;
};

struct CompileJobDone final : public CompileJob
{
    CompileJobDone(bool compiledIn) : compiled(compiledIn) {}
    bool wait() override { return compiled; }

    bool compiled;
};

ShaderState::ShaderState(ShaderType shaderType)
    : mCompiledState(std::make_shared<CompiledShaderState>(shaderType))
{
    // Small optimization to avoid allocating another shared pointer to an empty string, use the one
    // from CompiledShaderState instead since it starts initialized to an empty string.
    mSource = mCompiledState->translatedSource;
    ASSERT(mSource && mSource->empty());
}

ShaderState::~ShaderState() {}

Shader::Shader(ShaderProgramManager *manager,
               rx::GLImplFactory *implFactory,
               const gl::Limitations &rendererLimitations,
               ShaderType type,
               ShaderProgramID handle)
    : mState(type),
      mImplementation(implFactory->createShader(mState)),
      mRendererLimitations(rendererLimitations),
      mHandle(handle),
      mRefCount(0),
      mDeleteStatus(false),
      mResourceManager(manager)
{
    ASSERT(mImplementation);

    mShaderHash = {0};
}

void Shader::onDestroy(const gl::Context *context)
{
    resolveCompile(context);
    mImplementation->onDestroy(context);
    mBoundCompiler.set(context, nullptr);
    mImplementation.reset(nullptr);
    delete this;
}

Shader::~Shader()
{
    ASSERT(!mImplementation);
}

angle::Result Shader::setLabel(const Context *context, const std::string &label)
{
    mState.mLabel = label;

    if (mImplementation)
    {
        return mImplementation->onLabelUpdate(context);
    }
    return angle::Result::Continue;
}

const std::string &Shader::getLabel() const
{
    return mState.mLabel;
}

ShaderProgramID Shader::getHandle() const
{
    return mHandle;
}

void Shader::setSource(const Context *context,
                       GLsizei count,
                       const char *const *string,
                       const GLint *length)
{
    std::string source = JoinShaderSources(count, string, length);

    // Compute the hash based on the original source before any substitutions
    size_t sourceHash = ComputeShaderHash(source);

    const angle::FrontendFeatures &frontendFeatures = context->getFrontendFeatures();

    bool substitutedShader = false;
    const char *suffix     = "essl";
    if (frontendFeatures.enableShaderSubstitution.enabled)
    {
        std::string subsitutionShaderPath = GetShaderDumpFilePath(sourceHash, suffix);

        std::string substituteShader;
        if (angle::ReadFileToString(subsitutionShaderPath, &substituteShader))
        {
            source            = std::move(substituteShader);
            substitutedShader = true;
            INFO() << "Shader substitute found, loading from " << subsitutionShaderPath;
        }
    }

    // Only dump shaders that have not been previously substituted. It would write the same data
    // back to the file.
    if (frontendFeatures.dumpShaderSource.enabled && !substitutedShader)
    {
        std::string dumpFile = GetShaderDumpFilePath(sourceHash, suffix);

        writeFile(dumpFile.c_str(), source);
        INFO() << "Dumped shader source: " << dumpFile;
    }

    mState.mSource     = std::make_shared<std::string>(std::move(source));
    mState.mSourceHash = sourceHash;
}

int Shader::getInfoLogLength(const Context *context)
{
    resolveCompile(context);
    if (mInfoLog.empty())
    {
        return 0;
    }

    return (static_cast<int>(mInfoLog.length()) + 1);
}

void Shader::getInfoLog(const Context *context, GLsizei bufSize, GLsizei *length, char *infoLog)
{
    resolveCompile(context);

    int index = 0;

    if (bufSize > 0)
    {
        index = std::min(bufSize - 1, static_cast<GLsizei>(mInfoLog.length()));
        ANGLE_UNSAFE_TODO(memcpy(infoLog, mInfoLog.c_str(), index));

        ANGLE_UNSAFE_TODO(infoLog[index]) = '\0';
    }

    if (length)
    {
        *length = index;
    }
}

int Shader::getSourceLength() const
{
    if (mState.mSource->empty())
    {
        return 0;
    }

    return static_cast<int>(mState.mSource->length()) + 1;
}

int Shader::getTranslatedSourceLength(const Context *context)
{
    resolveCompile(context);

    if (mState.mCompiledState->translatedSource->empty())
    {
        return 0;
    }

    return static_cast<int>(mState.mCompiledState->translatedSource->length()) + 1;
}

int Shader::getTranslatedSourceWithDebugInfoLength(const Context *context)
{
    resolveCompile(context);

    const std::string &debugInfo = mImplementation->getDebugInfo();
    if (debugInfo.empty())
    {
        return 0;
    }

    return (static_cast<int>(debugInfo.length()) + 1);
}

void Shader::getSource(GLsizei bufSize, GLsizei *length, char *buffer) const
{
    GetSourceImpl(*mState.mSource, bufSize, length, buffer);
}

void Shader::getTranslatedSource(const Context *context,
                                 GLsizei bufSize,
                                 GLsizei *length,
                                 char *buffer)
{
    resolveCompile(context);
    GetSourceImpl(*mState.mCompiledState->translatedSource, bufSize, length, buffer);
}

const std::string &Shader::getTranslatedSource(const Context *context)
{
    resolveCompile(context);
    return *mState.mCompiledState->translatedSource;
}

size_t Shader::getSourceHash() const
{
    return mState.mSourceHash;
}

void Shader::getTranslatedSourceWithDebugInfo(const Context *context,
                                              GLsizei bufSize,
                                              GLsizei *length,
                                              char *buffer)
{
    resolveCompile(context);
    const std::string &debugInfo = mImplementation->getDebugInfo();
    GetSourceImpl(debugInfo, bufSize, length, buffer);
}

void Shader::compile(const Context *context, angle::JobResultExpectancy resultExpectancy)
{
    resolveCompile(context);

    // Create a new compiled shader state.  If any programs are currently linking using this shader,
    // they would use the old compiled state, and this shader is free to recompile in the meantime.
    mState.mCompiledState = std::make_shared<CompiledShaderState>(mState.getShaderType());

    mInfoLog.clear();

    ShCompileOptions options = {};
    options.objectCode       = true;
    options.emulateGLDrawID  = true;

    // Add default options to WebGL shaders to prevent unexpected behavior during compilation.
    // Similarly protect hardened contexts.
    if (context->isHardenedContext())
    {
        options.initGLPosition             = true;
        options.limitCallStackDepth        = true;
        options.limitExpressionComplexity  = true;
        options.initSharedVariables        = true;
        options.rejectWebglShadersWithLargeVariables    = true;
        options.rejectWebglShadersWithUndefinedBehavior = true;
        options.expandFragmentOutputsToVec4             = true;
        options.rejectCollidingLongNames                = true;

        if (context->getFrontendFeatures().allowExtensionDisableAfterNonPpTokens.enabled)
        {
            options.allowExtensionDisableAfterNonPPTokensInWebGL = true;
        }
    }
    else if (!context->isWebGL())
    {
        // Per https://github.com/KhronosGroup/WebGL/pull/3278 gl_BaseVertex/gl_BaseInstance are
        // removed from WebGL
        options.emulateGLBaseVertexBaseInstance = true;
    }

    if (context->getFrontendFeatures().useIr.enabled)
    {
        options.useIR = true;
    }

    if (context->getFrontendFeatures().forceInitShaderVariables.enabled)
    {
        options.initOutputVariables           = true;
        options.initializeUninitializedLocals = true;
    }

    if (context->getFrontendFeatures().ensureLoopForwardProgress.enabled)
    {
        options.ensureLoopForwardProgress = true;
    }

    if (context->getFrontendFeatures().limitShaderIdentifierLength.enabled)
    {
        options.limitIdentifierLength = true;
    }

#if defined(ANGLE_ENABLE_ASSERTS)
    options.validateAST = true;
#endif

    // For text-based outputs, it's easy for transformations to mix up shadowed variables during AST
    // transformations.  Retaining debug info (in AST generators, not IR) is off by default, but can
    // be enabled with this debug feature.
    if (context->getFrontendFeatures().retainShaderDebugInfo.enabled)
    {
        options.outputDebugInfo = true;
    }

    // Find a shader in Blob Cache
    Compiler *compiler = context->getCompiler();
    setShaderKey(context, options, compiler->getShaderOutputType(),
                 compiler->getBuiltInResources());
    ASSERT(!mShaderHash.empty());
    MemoryShaderCache *shaderCache = context->getMemoryShaderCache();
    if (shaderCache != nullptr)
    {
        egl::CacheGetResult result =
            shaderCache->getShader(context, this, mShaderHash, resultExpectancy);
        switch (result)
        {
            case egl::CacheGetResult::Success:
                return;
            case egl::CacheGetResult::Rejected:
                // Reset the state
                mState.mCompiledState =
                    std::make_shared<CompiledShaderState>(mState.getShaderType());
                break;
            case egl::CacheGetResult::NotFound:
            default:
                break;
        }
    }

    if (context->getState().usesPassthroughShaders())
    {
        // Note: the passthrough compile path is only supported for the GL backend, and it doesn't
        // actually compile the shader by ANGLE's translator; it behaves as if the shader binary is
        // loaded.
        passthroughCompile(context, resultExpectancy);
        return;
    }

    mBoundCompiler.set(context, compiler);
    ASSERT(mBoundCompiler.get());

    ShCompilerInstance compilerInstance = mBoundCompiler->getInstance(mState.getShaderType());
    ShHandle compilerHandle             = compilerInstance.getHandle();
    ASSERT(compilerHandle);

    // Cache load failed, fall through normal compiling.
    mState.mCompileStatus = CompileStatus::COMPILE_REQUESTED;

    // Ask the backend to prepare the translate task
    std::shared_ptr<rx::ShaderTranslateTask> translateTask =
        mImplementation->compile(context, &options);

    // Prepare the complete compile task
    const size_t maxComputeWorkGroupInvocations =
        static_cast<size_t>(context->getCaps().maxComputeWorkGroupInvocations);
    const size_t maxComputeSharedMemory = context->getCaps().maxComputeSharedMemorySize;

    std::shared_ptr<CompileTask> compileTask(
        new CompileTask(context->getFrontendFeatures(), compilerInstance.getHandle(),
                        compilerInstance.getShaderOutputType(), options, mState.mSource,
                        mState.mSourceHash, mState.mCompiledState, maxComputeWorkGroupInvocations,
                        maxComputeSharedMemory, context->getCaps().maxComputeWorkGroupSize,
                        std::move(translateTask)));

    // The GL backend relies on the driver's internal parallel compilation, and thus does not use a
    // thread to compile.  A front-end feature selects whether the single-threaded pool must be
    // used.
    const angle::JobThreadSafety threadSafety =
        context->getFrontendFeatures().compileJobIsThreadSafe.enabled
            ? angle::JobThreadSafety::Safe
            : angle::JobThreadSafety::Unsafe;
    std::shared_ptr<angle::WaitableEvent> compileEvent =
        context->postCompileLinkTask(compileTask, threadSafety, resultExpectancy);

    mCompileJob                     = std::make_shared<CompileJob>();
    mCompileJob->shCompilerInstance = std::move(compilerInstance);
    mCompileJob->compileEvent       = std::make_unique<CompileEvent>(compileTask, compileEvent);
}

void Shader::resolveCompile(const Context *context)
{
    if (!mState.compilePending())
    {
        return;
    }

    ASSERT(mCompileJob.get());
    mState.mCompileStatus = CompileStatus::IS_RESOLVING;

    const bool success    = WaitCompileJobUnlocked(mCompileJob);
    mInfoLog              = std::move(mCompileJob->compileEvent->getInfoLog());
    mState.mCompileStatus = success ? CompileStatus::COMPILED : CompileStatus::NOT_COMPILED;

    // Report the compiler logs so they are more obviously visible.
    if (!mInfoLog.empty())
    {
        static std::atomic_uint32_t sLoggedMessages = 0;
        constexpr uint32_t kMaxLoggedMessages       = 4;
        bool isLastMessage                          = false;
        if (MessageCounterBelowMaxRepeat(&sLoggedMessages, kMaxLoggedMessages, &isLastMessage))
        {
            WARN() << "Compiler log: " << mInfoLog
                   << (isLastMessage ? " (No more compiler logs will be reported in logs)" : "");
        }
    }

    if (mCompileJob->shCompilerInstance.getHandle())
    {
        // Only save this shader to the cache if it was a compile from source (not load from binary)
        if (success)
        {
            MemoryShaderCache *shaderCache = context->getMemoryShaderCache();
            if (shaderCache != nullptr)
            {
                // Save to the shader cache.
                if (shaderCache->putShader(context, mShaderHash, this) != angle::Result::Continue)
                {
                    ANGLE_PERF_WARNING(context->getState().getDebug(), GL_DEBUG_SEVERITY_LOW,
                                       "Failed to save compiled shader to memory shader cache.");
                }
            }
        }

        mBoundCompiler->putInstance(std::move(mCompileJob->shCompilerInstance));
    }
    mCompileJob.reset();
}

void Shader::addRef()
{
    mRefCount++;
}

void Shader::release(const Context *context)
{
    mRefCount--;

    if (mRefCount == 0 && mDeleteStatus)
    {
        mResourceManager->deleteShader(context, mHandle);
    }
}

unsigned int Shader::getRefCount() const
{
    return mRefCount;
}

bool Shader::isFlaggedForDeletion() const
{
    return mDeleteStatus;
}

void Shader::flagForDeletion()
{
    mDeleteStatus = true;
}

bool Shader::isCompiled(const Context *context)
{
    resolveCompile(context);
    return mState.mCompileStatus == CompileStatus::COMPILED;
}

bool Shader::isCompleted()
{
    return !mState.compilePending() || !mCompileJob->compileEvent->isCompiling();
}

SharedCompileJob Shader::getCompileJob(SharedCompiledShaderState *compiledStateOut)
{
    // mState.mCompiledState is the same as the one in the current compile job, because this call is
    // made during link which expects to pick up the currently compiled (or pending compilation)
    // state.
    *compiledStateOut = mState.mCompiledState;

    if (mCompileJob)
    {
        ASSERT(mState.compilePending());
        return mCompileJob;
    }

    ASSERT(!mState.compilePending());
    ASSERT(mState.mCompileStatus == CompileStatus::COMPILED ||
           mState.mCompileStatus == CompileStatus::NOT_COMPILED);

    return std::make_shared<CompileJobDone>(mState.mCompileStatus == CompileStatus::COMPILED);
}

angle::Result Shader::serialize(const Context *context, angle::MemoryBuffer *binaryOut) const
{
    BinaryOutputStream stream;

    stream.writeInt(kShaderCacheIdentifier);
    mState.mCompiledState->serialize(stream);

    if (!binaryOut->resize(stream.size()))
    {
        ANGLE_PERF_WARNING(context->getState().getDebug(), GL_DEBUG_SEVERITY_LOW,
                           "Failed to allocate enough memory to serialize a shader. (%zu bytes)",
                           stream.size());
        return angle::Result::Stop;
    }

    angle::SpanMemcpy(binaryOut->span(), angle::Span(stream));

    return angle::Result::Continue;
}

bool Shader::deserialize(BinaryInputStream &stream)
{
    mState.mCompiledState->deserialize(stream);

    if (stream.error())
    {
        // Error while deserializing binary stream
        return false;
    }

    // Note: Currently, shader binaries are only supported on backends that don't happen to have any
    // additional state used at link time.  If other backends implement this functionality, this
    // function should call into the backend object to deserialize their part.

    return true;
}

bool Shader::loadBinary(const Context *context,
                        const void *binary,
                        GLsizei length,
                        angle::JobResultExpectancy resultExpectancy)
{
    return loadBinaryImpl(context, binary, length, resultExpectancy, false);
}

bool Shader::loadShaderBinary(const Context *context,
                              const void *binary,
                              GLsizei length,
                              angle::JobResultExpectancy resultExpectancy)
{
    return loadBinaryImpl(context, binary, length, resultExpectancy, true);
}

bool Shader::loadBinaryImpl(const Context *context,
                            const void *binary,
                            GLsizei length,
                            angle::JobResultExpectancy resultExpectancy,
                            bool generatedWithOfflineCompiler)
{
    BinaryInputStream stream(
        ANGLE_UNSAFE_TODO(angle::Span(static_cast<const uint8_t *>(binary), length)));

    mState.mCompiledState = std::make_shared<CompiledShaderState>(mState.getShaderType());

    // Shader binaries generated with offline compiler have additional fields
    if (generatedWithOfflineCompiler)
    {
        // Load binary from a glShaderBinary call.
        // Validation layer should have already verified that the shader program version and shader
        // type match
        std::vector<uint8_t> commitString(angle::GetANGLEShaderProgramVersionHashSize(), 0);
        stream.readBytes(commitString);
        ANGLE_UNSAFE_TODO(ASSERT(memcmp(commitString.data(), angle::GetANGLEShaderProgramVersion(),
                                        commitString.size()) == 0));

        gl::ShaderType shaderType;
        stream.readEnum(&shaderType);
        ASSERT(mState.getShaderType() == shaderType);

        // Get fields needed to generate the key for memory caches.
        ShShaderOutput outputType;
        stream.readEnum<ShShaderOutput>(&outputType);

        // Get the shader's source string.
        mState.mSource = std::make_shared<std::string>(stream.readString());

        // In the absence of element-by-element serialize/deserialize functions, read
        // ShCompileOptions and ShBuiltInResources as raw binary blobs.
        ShCompileOptions compileOptions;
        stream.readBytes(angle::byte_span_from_ref(compileOptions));

        ShBuiltInResources resources;
        stream.readBytes(angle::byte_span_from_ref(resources));

        setShaderKey(context, compileOptions, outputType, resources);
    }
    else
    {
        // Load binary from shader cache.
        if (stream.readInt<uint32_t>() != kShaderCacheIdentifier)
        {
            return false;
        }
    }

    if (!deserialize(stream))
    {
        return false;
    }

    mState.mCompileStatus = CompileStatus::COMPILE_REQUESTED;

    // Ask the backend to prepare the translate task
    std::shared_ptr<rx::ShaderTranslateTask> translateTask =
        mImplementation->load(context, &stream);

    std::shared_ptr<CompileTask> compileTask(new CompileTask(
        context->getFrontendFeatures(), mState.mCompiledState, std::move(translateTask)));

    const angle::JobThreadSafety threadSafety = GetTranslateTaskThreadSafety(context);
    std::shared_ptr<angle::WaitableEvent> compileEvent =
        context->postCompileLinkTask(compileTask, threadSafety, resultExpectancy);

    mCompileJob               = std::make_shared<CompileJob>();
    mCompileJob->compileEvent = std::make_unique<CompileEvent>(compileTask, compileEvent);

    return true;
}

void Shader::passthroughCompile(const Context *context,
                                angle::JobResultExpectancy resultExpectancy)
{
    mState.mCompiledState = std::make_shared<CompiledShaderState>(mState.getShaderType());
    mState.mCompiledState->buildPassthroughCompiledShaderState(mState.mSource);

    mState.mCompileStatus = CompileStatus::COMPILE_REQUESTED;

    // Ask the backend to prepare the translate task.  Note that only the GL backend is supported in
    // this path, and ultimately only the load() function of the translate task will be used.
    ShCompileOptions unusedOptions = {};
    std::shared_ptr<rx::ShaderTranslateTask> translateTask =
        mImplementation->compile(context, &unusedOptions);

    std::shared_ptr<CompileTask> compileTask(new CompileTask(
        context->getFrontendFeatures(), mState.mCompiledState, std::move(translateTask)));

    const angle::JobThreadSafety threadSafety = GetTranslateTaskThreadSafety(context);
    std::shared_ptr<angle::WaitableEvent> compileEvent =
        context->postCompileLinkTask(compileTask, threadSafety, resultExpectancy);

    mCompileJob               = std::make_shared<CompileJob>();
    mCompileJob->compileEvent = std::make_unique<CompileEvent>(compileTask, compileEvent);
}

void Shader::setShaderKey(const Context *context,
                          const ShCompileOptions &compileOptions,
                          const ShShaderOutput &outputType,
                          const ShBuiltInResources &resources)
{
    // Compute shader key.
    angle::BlobCacheHasher hasher;
    hasher.Init();

    // Start with the shader type and source.
    angle::UpdateHashWithValue(hasher, mState.getShaderType());
    hasher.Update(mState.getSource().data(), mState.getSource().size());

    // Include the shader program version hash.
    hasher.Update(angle::GetANGLEShaderProgramVersion(),
                  angle::GetANGLEShaderProgramVersionHashSize());

    angle::UpdateHashWithValue(hasher, Compiler::SelectShaderSpec(context->getState()));
    // If using passthrough shaders, use SH_NULL_OUTPUT as key just to differentiate between them
    // and non-passthrough shaders.
    angle::UpdateHashWithValue(
        hasher, context->getState().usesPassthroughShaders() ? SH_NULL_OUTPUT : outputType);
    hasher.Update(reinterpret_cast<const uint8_t *>(&compileOptions), sizeof(compileOptions));

    // Include the ShBuiltInResources, which represent the extensions and constants used by the
    // shader.
    hasher.Update(reinterpret_cast<const uint8_t *>(&resources), sizeof(resources));

    // Get the hash.
    hasher.Final();
    ANGLE_UNSAFE_TODO(memcpy(mShaderHash.data(), hasher.Digest(), angle::kBlobCacheKeyLength));
}

bool WaitCompileJobUnlocked(const SharedCompileJob &compileJob)
{
    // Simply wait for the job and return whether it succeeded.  Do nothing more as this can be
    // called from multiple threads.  Caching of the shader results and compiler clean up will be
    // done in resolveCompile() when the main thread happens to call it.
    return compileJob->wait();
}
}  // namespace gl
