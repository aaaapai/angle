//
// Copyright 2023 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// ProgramExecutableMtl.cpp: Implementation of ProgramExecutableMtl.
//

#include "libANGLE/renderer/metal/ProgramExecutableMtl.h"

#include <array>
#include <limits>

#include "common/span_util.h"
#include "common/unsafe_buffers.h"
#include "libANGLE/renderer/metal/BufferMtl.h"
#include "libANGLE/renderer/metal/ContextMtl.h"
#include "libANGLE/renderer/metal/TextureMtl.h"
#include "libANGLE/renderer/metal/blocklayoutMetal.h"
#include "libANGLE/renderer/metal/renderermtl_utils.h"
#include "common/hash_containers.h"

namespace rx
{
namespace
{
#define SHADER_ENTRY_NAME @"main0"

Serial GenerateProgramSerialId()
{
    static AtomicSerialFactory gProgramSerialFactory;
    return gProgramSerialFactory.generate();
}

bool CompareBlockInfo(const sh::BlockMemberInfo &a, const sh::BlockMemberInfo &b)
{
    return a.offset < b.offset;
}

MTLSize GetThreadsPerThreadgroup(const gl::ProgramExecutable &executable)
{
    const sh::WorkGroupSize &localSize = executable.getComputeShaderLocalSize();
    return MTLSizeMake(localSize[0], localSize[1], localSize[2]);
}

template <typename BindFunction>
void BindDiscreteUniformBuffers(const gl::ProgramExecutable &executable,
                                const gl::State &glState,
                                const std::vector<gl::InterfaceBlock> &blocks,
                                const std::vector<mtl::BufferSlice> &legalizedBuffers,
                                gl::ShaderType shaderType,
                                const mtl::TranslatedShaderInfo &shaderInfo,
                                BindFunction &&bind)
{
    for (uint32_t bufferIndex = 0; bufferIndex < blocks.size(); ++bufferIndex)
    {
        const gl::InterfaceBlock &block = blocks[bufferIndex];
        if (!block.activeShaders().test(shaderType))
        {
            continue;
        }
        const gl::OffsetBindingPointer<gl::Buffer> &bufferBinding =
            glState.getIndexedUniformBuffer(executable.getUniformBlockBinding(bufferIndex));
        if (bufferBinding.get() == nullptr)
        {
            continue;
        }
        const uint32_t actualBufferIdx = shaderInfo.actualUBOBindings[bufferIndex];
        if (actualBufferIdx >= mtl::kMaxShaderBuffers)
        {
            continue;
        }
        bind(legalizedBuffers[bufferIndex], actualBufferIdx);
    }
}

uint32_t GetShaderStorageArrayLength(const gl::InterfaceBlock &block,
                                     const std::vector<gl::BufferVariable> &bufferVariables,
                                     const gl::OffsetBindingPointer<gl::Buffer> &bufferBinding,
                                     size_t bufferSize)
{
    if (bufferBinding.get() == nullptr || bufferBinding.getOffset() > bufferSize)
    {
        return 0;
    }

    const size_t rangeOffset = static_cast<size_t>(bufferBinding.getOffset());
    const GLsizeiptr bound   = bufferBinding.getSize();
    const size_t boundSize =
        bound <= 0 ? bufferSize - rangeOffset
                   : std::min<size_t>(static_cast<size_t>(bound), bufferSize - rangeOffset);

    for (uint32_t memberIndex : block.memberIndexes)
    {
        if (memberIndex >= bufferVariables.size())
        {
            continue;
        }
        const gl::BufferVariable &variable = bufferVariables[memberIndex];
        // Unsized array members are represented with an element count of zero. Their stride is
        // the std430 array stride computed by the front-end layout pass.
        if (variable.getBasicTypeElementCount() != 0 || variable.pod.blockInfo.arrayStride <= 0)
        {
            continue;
        }
        const size_t fieldOffset = static_cast<size_t>(variable.pod.blockInfo.offset);
        if (boundSize <= fieldOffset)
        {
            return 0;
        }
        const size_t elementCount =
            (boundSize - fieldOffset) / static_cast<size_t>(variable.pod.blockInfo.arrayStride);
        return static_cast<uint32_t>(
            std::min<size_t>(elementCount, std::numeric_limits<uint32_t>::max()));
    }
    return 0;
}

size_t GetAlignmentOfUniformGroup(sh::BlockLayoutMap *blockLayoutMap)
{
    size_t align = 1;
    for (const auto &layoutEntry : *blockLayoutMap)
    {
        align = std::max(mtl::GetMetalAlignmentForGLType(layoutEntry.second.type), align);
    }
    return align;
}

void InitDefaultUniformBlock(const std::vector<sh::Uniform> &uniforms,
                             sh::BlockLayoutMap *blockLayoutMapOut,
                             size_t *blockSizeOut)
{
    if (uniforms.empty())
    {
        *blockSizeOut = 0;
        return;
    }

    mtl::BlockLayoutEncoderMTL blockEncoder;
    sh::GetActiveUniformBlockInfo(uniforms, "", &blockEncoder, blockLayoutMapOut);
    size_t blockAlign = GetAlignmentOfUniformGroup(blockLayoutMapOut);
    size_t blockSize  = roundUp(blockEncoder.getCurrentOffset(), blockAlign);

    // TODO(jmadill): I think we still need a valid block for the pipeline even if zero sized.
    if (blockSize == 0)
    {
        *blockSizeOut = 0;
        return;
    }

    *blockSizeOut = blockSize;
    return;
}

template <typename T>
class [[nodiscard]] ScopedAutoClearVector
{
  public:
    ScopedAutoClearVector(std::vector<T> *array) : mArray(*array) {}
    ~ScopedAutoClearVector() { mArray.clear(); }

  private:
    std::vector<T> &mArray;
};

inline void memcpy_guarded(void *dst, const void *src, const void *maxSrcPtr, size_t size)
{
    size_t bytesAvailable = maxSrcPtr > src ? (const uint8_t *)maxSrcPtr - (const uint8_t *)src : 0;
    size_t bytesToCopy    = std::min(size, bytesAvailable);
    size_t bytesToZero    = size - bytesToCopy;

    if (bytesToCopy)
        ANGLE_UNSAFE_TODO(memcpy(dst, src, bytesToCopy));
    if (bytesToZero)
        ANGLE_UNSAFE_TODO(memset((uint8_t *)dst + bytesToCopy, 0, bytesToZero));
}

// Copy matrix one column at a time
inline void copy_matrix(void *dst,
                        const void *src,
                        const void *maxSrcPtr,
                        size_t srcStride,
                        size_t dstStride,
                        GLenum type)
{
    size_t elemSize      = mtl::GetMetalSizeForGLType(gl::VariableComponentType(type));
    const size_t dstRows = gl::VariableRowCount(type);
    const size_t dstCols = gl::VariableColumnCount(type);

    for (size_t col = 0; col < dstCols; col++)
    {
        size_t srcOffset = col * srcStride;
        ANGLE_UNSAFE_TODO(memcpy_guarded(((uint8_t *)dst) + dstStride * col,
                                         (const uint8_t *)src + srcOffset, maxSrcPtr,
                                         elemSize * dstRows));
    }
}

// Copy matrix one element at a time to transpose.
inline void copy_matrix_row_major(void *dst,
                                  const void *src,
                                  const void *maxSrcPtr,
                                  size_t srcStride,
                                  size_t dstStride,
                                  GLenum type)
{
    size_t elemSize      = mtl::GetMetalSizeForGLType(gl::VariableComponentType(type));
    const size_t dstRows = gl::VariableRowCount(type);
    const size_t dstCols = gl::VariableColumnCount(type);

    for (size_t col = 0; col < dstCols; col++)
    {
        for (size_t row = 0; row < dstRows; row++)
        {
            size_t srcOffset = row * srcStride + col * elemSize;
            ANGLE_UNSAFE_TODO(memcpy_guarded((uint8_t *)dst + dstStride * col + row * elemSize,
                                             (const uint8_t *)src + srcOffset, maxSrcPtr,
                                             elemSize));
        }
    }
}
// TODO(http://anglebug.com/42266442) Upgrade ANGLE Uniform buffer remapper to compute shaders
angle::Result ConvertUniformBufferData(ContextMtl *contextMtl,
                                       const UBOConversionInfo &blockConversionInfo,
                                       mtl::BufferPool *dynamicBuffer,
                                       const uint8_t *sourceData,
                                       size_t sizeToCopy,
                                       mtl::BufferSlice *outBuffer)
{
    const uint8_t *maxSrcPtr = ANGLE_UNSAFE_TODO(sourceData + sizeToCopy);
    dynamicBuffer->releaseInFlightBuffers(contextMtl);

    // When converting a UBO buffer, we convert all of the data
    // supplied in a buffer at once (sizeToCopy = bufferMtl->size() - initial offset).
    // It's possible that a buffer could represent multiple instances of
    // a uniform block, so we loop over the number of block conversions we intend
    // to do.
    size_t numBlocksToCopy =
        (sizeToCopy + blockConversionInfo.stdSize() - 1) / blockConversionInfo.stdSize();
    size_t bytesToAllocate = numBlocksToCopy * blockConversionInfo.metalSize();
    angle::Span<uint8_t> dst;
    ANGLE_TRY(dynamicBuffer->allocateAndMap(contextMtl, bytesToAllocate, &dst, outBuffer));

    const std::vector<sh::BlockMemberInfo> &stdConversions = blockConversionInfo.stdInfo();
    const std::vector<sh::BlockMemberInfo> &mtlConversions = blockConversionInfo.metalInfo();
    for (size_t i = 0; i < numBlocksToCopy; ++i)
    {
        auto stdIterator = stdConversions.begin();
        auto mtlIterator = mtlConversions.begin();

        while (stdIterator != stdConversions.end())
        {
            for (int arraySize = 0; arraySize < stdIterator->arraySize; ++arraySize)
            {
                // For every entry in an array, calculate the offset based off of the
                // array element size.

                // Offset of a single entry is
                // blockIndex*blockSize + arrayOffset*arraySize + offset of field in base struct.
                // Fields are copied per block, per member, per array entry of member.

                size_t stdArrayOffset = stdIterator->arrayStride * arraySize;
                size_t mtlArrayOffset = mtlIterator->arrayStride * arraySize;

                if (gl::IsMatrixType(mtlIterator->type))
                {

                    void *dstMat = dst.subspan(mtlIterator->offset + mtlArrayOffset +
                                               blockConversionInfo.metalSize() * i)
                                       .data();
                    const void *srcMat =
                        ANGLE_UNSAFE_TODO(sourceData + stdIterator->offset + stdArrayOffset +
                                          blockConversionInfo.stdSize() * i);
                    // Transpose matricies into column major order, if they're row major encoded.
                    if (stdIterator->isRowMajorMatrix)
                    {
                        copy_matrix_row_major(dstMat, srcMat, maxSrcPtr, stdIterator->matrixStride,
                                              mtlIterator->matrixStride, mtlIterator->type);
                    }
                    else
                    {
                        copy_matrix(dstMat, srcMat, maxSrcPtr, stdIterator->matrixStride,
                                    mtlIterator->matrixStride, mtlIterator->type);
                    }
                }
                // Compress bool from four bytes to one byte because bool values in GLSL
                // are uint-sized: ES 3.0 Section 2.12.6.3 "Uniform Buffer Object Storage".
                // Bools in metal are byte-sized. (Metal shading language spec Table 2.2)
                else if (gl::VariableComponentType(mtlIterator->type) == GL_BOOL)
                {
                    for (int boolCol = 0; boolCol < gl::VariableComponentCount(mtlIterator->type);
                         boolCol++)
                    {
                        const uint8_t *srcBool =
                            ANGLE_UNSAFE_TODO((sourceData + stdIterator->offset + stdArrayOffset +
                                               blockConversionInfo.stdSize() * i +
                                               gl::VariableComponentSize(GL_BOOL) * boolCol));
                        unsigned int srcValue =
                            srcBool < maxSrcPtr ? *((unsigned int *)(srcBool)) : 0;
                        uint8_t *dstBool = dst.subspan(mtlIterator->offset + mtlArrayOffset +
                                                       blockConversionInfo.metalSize() * i +
                                                       sizeof(bool) * boolCol)
                                               .data();
                        *dstBool = (srcValue != 0);
                    }
                }
                else
                {
                    ANGLE_UNSAFE_TODO(
                        memcpy_guarded(dst.subspan(mtlIterator->offset + mtlArrayOffset +
                                                   blockConversionInfo.metalSize() * i)
                                           .data(),
                                       sourceData + stdIterator->offset + stdArrayOffset +
                                           blockConversionInfo.stdSize() * i,
                                       maxSrcPtr, mtl::GetMetalSizeForGLType(mtlIterator->type)));
                }
            }
            ++stdIterator;
            ++mtlIterator;
        }
    }

    ANGLE_TRY(dynamicBuffer->commit(contextMtl));
    return angle::Result::Continue;
}

constexpr size_t PipelineParametersToFragmentShaderVariantIndex(bool multisampledRendering,
                                                                bool allowFragDepthWrite)
{
    const size_t index = (allowFragDepthWrite << 1) | multisampledRendering;
    ASSERT(index < kFragmentShaderVariants);
    return index;
}

void InitArgumentBufferEncoder(mtl::Context *context,
                               id<MTLFunction> function,
                               uint32_t bufferIndex,
                               ProgramArgumentBufferEncoderMtl *encoder)
{
    encoder->metalArgBufferEncoder =
        angle::adoptObjCPtr([function newArgumentEncoderWithBufferIndex:bufferIndex]);
    if (encoder->metalArgBufferEncoder)
    {
        const NSUInteger encodedLength      = encoder->metalArgBufferEncoder.get().encodedLength;
        constexpr size_t kArgBufferPoolSize = 64 * 1024;
        const size_t poolSize = std::max(static_cast<size_t>(encodedLength), kArgBufferPoolSize);
        encoder->bufferPool.initialize(context, poolSize, mtl::kArgumentBufferOffsetAlignment, 0);
    }
}

template <typename T>
void UpdateDefaultUniformBlockWithElementSize(GLsizei count,
                                              uint32_t arrayIndex,
                                              int componentCount,
                                              const T *v,
                                              size_t baseElementSize,
                                              const sh::BlockMemberInfo &layoutInfo,
                                              angle::MemoryBuffer *uniformData)
{
    const int elementSize = (int)(baseElementSize * componentCount);

    uint8_t *dst = ANGLE_UNSAFE_TODO(uniformData->data() + layoutInfo.offset);
    if (layoutInfo.arrayStride == 0 || layoutInfo.arrayStride == elementSize)
    {
        uint32_t arrayOffset = arrayIndex * layoutInfo.arrayStride;
        uint8_t *writePtr    = ANGLE_UNSAFE_TODO(dst + arrayOffset);
        ANGLE_UNSAFE_TODO({
            ASSERT(writePtr + (elementSize * count) <= uniformData->data() + uniformData->size());
            memcpy(writePtr, v, elementSize * count);
        })
    }
    else
    {
        // Have to respect the arrayStride between each element of the array.
        int maxIndex = arrayIndex + count;
        for (int writeIndex = arrayIndex, readIndex = 0; writeIndex < maxIndex;
             writeIndex++, readIndex++)
        {
            const int arrayOffset = writeIndex * layoutInfo.arrayStride;
            uint8_t *writePtr     = ANGLE_UNSAFE_TODO(dst + arrayOffset);
            const T *readPtr      = ANGLE_UNSAFE_TODO(v + (readIndex * componentCount));
            ANGLE_UNSAFE_TODO({
                ASSERT(writePtr + elementSize <= uniformData->data() + uniformData->size());
                memcpy(writePtr, readPtr, elementSize);
            })
        }
    }
}
template <typename T>
void ReadFromDefaultUniformBlock(int componentCount,
                                 uint32_t arrayIndex,
                                 T *dst,
                                 size_t elementSize,
                                 const sh::BlockMemberInfo &layoutInfo,
                                 const angle::MemoryBuffer *uniformData)
{
    ReadFromDefaultUniformBlockWithElementSize(componentCount, arrayIndex, dst, sizeof(T),
                                               layoutInfo, uniformData);
}

void ReadFromDefaultUniformBlockWithElementSize(int componentCount,
                                                uint32_t arrayIndex,
                                                void *dst,
                                                size_t baseElementSize,
                                                const sh::BlockMemberInfo &layoutInfo,
                                                const angle::MemoryBuffer *uniformData)
{
    ASSERT(layoutInfo.offset != -1);

    const size_t elementSize = (baseElementSize * componentCount);
    const uint8_t *source    = ANGLE_UNSAFE_TODO(uniformData->data() + layoutInfo.offset);

    if (layoutInfo.arrayStride == 0 || (size_t)layoutInfo.arrayStride == elementSize)
    {
        const uint8_t *readPtr = ANGLE_UNSAFE_TODO(source + arrayIndex * layoutInfo.arrayStride);
        ANGLE_UNSAFE_TODO(memcpy(dst, readPtr, elementSize));
    }
    else
    {
        // Have to respect the arrayStride between each element of the array.
        const int arrayOffset  = arrayIndex * layoutInfo.arrayStride;
        const uint8_t *readPtr = ANGLE_UNSAFE_TODO(source + arrayOffset);
        ANGLE_UNSAFE_TODO(memcpy(dst, readPtr, elementSize));
    }
}

class Std140BlockLayoutEncoderFactory : public gl::CustomBlockLayoutEncoderFactory
{
  public:
    sh::BlockLayoutEncoder *makeEncoder() override { return new sh::Std140BlockEncoder(); }
};

class Std430BlockLayoutEncoderFactory : public gl::CustomBlockLayoutEncoderFactory
{
  public:
    sh::BlockLayoutEncoder *makeEncoder() override { return new sh::Std430BlockEncoder(); }
};

class StdMTLBLockLayoutEncoderFactory : public gl::CustomBlockLayoutEncoderFactory
{
  public:
    sh::BlockLayoutEncoder *makeEncoder() override { return new mtl::BlockLayoutEncoderMTL(); }
};
}  // anonymous namespace

angle::Result CreateMslShaderLib(mtl::Context *context,
                                 gl::InfoLog &infoLog,
                                 mtl::TranslatedShaderInfo *translatedMslInfo,
                                 const std::map<std::string, std::string> &substitutionMacros)
{
    ANGLE_MTL_OBJC_SCOPE
    {
        mtl::LibraryCache &libraryCache = context->getDisplay()->getLibraryCache();

        // Convert to actual binary shader
        angle::ObjCPtr<NSError> err;
        const bool disableFastMath      = translatedMslInfo->hasIsnanOrIsinf;
        const bool usesInvariance       = translatedMslInfo->hasInvariant;
        translatedMslInfo->metalLibrary = libraryCache.getOrCompileShaderLibrary(
            context->getDisplay(), translatedMslInfo->metalShaderSource, substitutionMacros,
            disableFastMath, usesInvariance, &err);
        if (err || !translatedMslInfo->metalLibrary)
        {
            infoLog << "Internal error while linking shader. MSL compilation error:\n"
                    << (err ? err.get().localizedDescription.UTF8String : "unknown error")
                    << ".\nTranslated source:\n"
                    << *(translatedMslInfo->metalShaderSource);
            ANGLE_MTL_CHECK(context, translatedMslInfo->metalLibrary, err);
        }
        return angle::Result::Continue;
    }
}
DefaultUniformBlockMtl::DefaultUniformBlockMtl() {}

DefaultUniformBlockMtl::~DefaultUniformBlockMtl() = default;

ProgramExecutableMtl::ProgramExecutableMtl(const gl::ProgramExecutable *executable)
    : ProgramExecutableImpl(executable),
      mProgramHasFlatAttributes(false),
      mProgramSerialId(GenerateProgramSerialId())
{
    mCurrentShaderVariants.fill(nullptr);

    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        mMslShaderTranslateInfo[shaderType].reset();
    }
    mMslXfbOnlyVertexShaderInfo.reset();
}

ProgramExecutableMtl::~ProgramExecutableMtl() {}

void ProgramExecutableMtl::destroy(const gl::Context *context)
{
    auto contextMtl = mtl::GetImpl(context);
    reset(contextMtl);
}

void ProgramExecutableMtl::reset(ContextMtl *context)
{
    mProgramHasFlatAttributes = false;

    for (auto &block : mDefaultUniformBlocks)
    {
        block.uniformLayout.clear();
    }

    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        mMslShaderTranslateInfo[shaderType].reset();
        mCurrentShaderVariants[shaderType] = nullptr;
    }
    mMslXfbOnlyVertexShaderInfo.reset();

    for (ProgramShaderObjVariantMtl &var : mVertexShaderVariants)
    {
        var.reset(context);
    }
    for (ProgramShaderObjVariantMtl &var : mFragmentShaderVariants)
    {
        var.reset(context);
    }

    mSSBOLengthBufferPool.destroy(context);
    mSSBOLengthBufferInitialized = false;
    mSSBOLengthCacheValid        = false;
    mCachedSSBOLengths.fill(0);
    mCachedSSBOLengthSlice       = mtl::BufferSlice();

    // ---- compute ----
    mComputeShaderVariant.reset(context);

    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        if (mDefaultUniformBufferPools[shaderType])
        {
            mDefaultUniformBufferPools[shaderType]->destroy(context);
            mDefaultUniformBufferPools[shaderType].reset();
        }
    }
}

angle::Result ProgramExecutableMtl::linkForProgramPipeline(
    ContextMtl *context,
    const gl::ShaderMap<gl::SharedCompiledShaderState> &attachedShaders)
{
    reset(context);

    const gl::ShaderMap<gl::SharedProgramExecutable> &stageExecutables =
        mExecutable->getPPOProgramExecutables();
    size_t samplerBindingOffset = 0;
    for (gl::ShaderType shaderType : mExecutable->getLinkedShaderStages())
    {
        const gl::SharedProgramExecutable &stageExecutable = stageExecutables[shaderType];
        if (!stageExecutable || !stageExecutable->hasLinkedShaderStage(shaderType))
        {
            continue;
        }

        const ProgramExecutableMtl *stageExecutableMtl = mtl::GetImpl(stageExecutable.get());
        mMslShaderTranslateInfo[shaderType] = stageExecutableMtl->mMslShaderTranslateInfo[shaderType];

        // Merged executable block order is the concatenation of the stage programs' blocks;
        // remap per-program UBO buffer indices to the merged block indices.
        const auto &mergedBlocks = mExecutable->getUniformBlocks();
        const auto &stageBlocks  = stageExecutable->getUniformBlocks();
        auto remapUBOBindings    = [&mergedBlocks, &stageBlocks](mtl::TranslatedShaderInfo *info) {
            if (info == nullptr)
            {
                return;
            }
            std::array<uint32_t, mtl::kMaxGLUBOBindings> remapped = {};
            const std::array<uint32_t, mtl::kMaxGLUBOBindings> &source = info->actualUBOBindings;
            for (uint32_t mergedIndex = 0; mergedIndex < mergedBlocks.size(); ++mergedIndex)
            {
                if (mergedIndex >= remapped.size())
                {
                    break;
                }
                for (uint32_t stageIndex = 0; stageIndex < stageBlocks.size(); ++stageIndex)
                {
                    if (stageBlocks[stageIndex].name == mergedBlocks[mergedIndex].name)
                    {
                        if (stageIndex < source.size())
                        {
                            remapped[mergedIndex] = source[stageIndex];
                        }
                        break;
                    }
                }
            }
            info->actualUBOBindings = remapped;
        };

        // Sampler bindings in the merged executable are the concatenation of each stage's
        // sampler bindings, in linked-stage order.
        const size_t stageSamplerCount = stageExecutable->getSamplerBindings().size();
        auto remapSamplerBindings      = [&](mtl::TranslatedShaderInfo *info) {
            if (info == nullptr)
            {
                return;
            }
            std::array<mtl::SamplerBinding, mtl::kMaxGLSamplerBindings> remapped;
            for (mtl::SamplerBinding &binding : remapped)
            {
                binding.textureBinding = mtl::kMaxShaderTextures;
                binding.samplerBinding = 0;
            }
            const size_t available =
                samplerBindingOffset < remapped.size() ? remapped.size() - samplerBindingOffset : 0;
            const size_t count = std::min(stageSamplerCount, available);
            for (size_t i = 0; i < count; ++i)
            {
                remapped[samplerBindingOffset + i] = info->actualSamplerBindings[i];
            }
            info->actualSamplerBindings = remapped;
        };

        remapUBOBindings(&mMslShaderTranslateInfo[shaderType]);
        remapSamplerBindings(&mMslShaderTranslateInfo[shaderType]);

        if (shaderType == gl::ShaderType::Vertex)
        {
            mMslXfbOnlyVertexShaderInfo = stageExecutableMtl->mMslXfbOnlyVertexShaderInfo;
            remapUBOBindings(&mMslXfbOnlyVertexShaderInfo);
            remapSamplerBindings(&mMslXfbOnlyVertexShaderInfo);
        }

        samplerBindingOffset += stageSamplerCount;
    }

    ANGLE_TRY(initDefaultUniformBlocks(context, attachedShaders));
    if (attachedShaders[gl::ShaderType::Vertex])
    {
        linkUpdateHasFlatAttributes(attachedShaders[gl::ShaderType::Vertex]);
    }

    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::getComputeShader(ContextMtl *context,
                                                     id<MTLFunction> *shaderOut)
{
    if (mComputeShaderVariant.metalShader)
    {
        *shaderOut = mComputeShaderVariant.metalShader;
        return angle::Result::Continue;
    }

    mtl::TranslatedShaderInfo &info = mMslShaderTranslateInfo[gl::ShaderType::Compute];
    ANGLE_CHECK(context, info.metalLibrary != nil, "Compute shader library is not available.",
                GL_INVALID_OPERATION);

    // Compute 没有 rasterization/fragment 变体，直接创建默认函数常量。
    angle::ObjCPtr<MTLFunctionConstantValues> fc;
    ANGLE_TRY(CreateMslShader(context, info.metalLibrary, SHADER_ENTRY_NAME, fc.get(),
                              &mComputeShaderVariant.metalShader));

    if (info.hasUBOArgumentBuffer)
    {
        InitArgumentBufferEncoder(context, mComputeShaderVariant.metalShader,
                                  mtl::kUBOArgumentBufferBindingIndex,
                                  &mComputeShaderVariant.uboArgBufferEncoder);
    }
    mComputeShaderVariant.translatedSrcInfo = &info;
    *shaderOut                              = mComputeShaderVariant.metalShader;
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::load(ContextMtl *contextMtl, gl::BinaryInputStream *stream)
{
    loadTranslatedShaders(stream);
    loadShaderInternalInfo(stream);
    ANGLE_TRY(loadDefaultUniformBlocksInfo(contextMtl, stream));
    return loadInterfaceBlockInfo(stream);
}

void ProgramExecutableMtl::save(gl::BinaryOutputStream *stream)
{
    saveTranslatedShaders(stream);
    saveShaderInternalInfo(stream);
    saveDefaultUniformBlocksInfo(stream);
    saveInterfaceBlockInfo(stream);
}

void ProgramExecutableMtl::saveInterfaceBlockInfo(gl::BinaryOutputStream *stream)
{
    // Serializes the uniformLayout data of mDefaultUniformBlocks
    // First, save the number of Ib's to process
    stream->writeInt<unsigned int>((unsigned int)mUniformBlockConversions.size());
    // Next, iterate through all of the conversions.
    for (const auto &conversion : mUniformBlockConversions)
    {
        // Write the name of the conversion
        stream->writeString(conversion.first);
        // Write the number of entries in the conversion
        const UBOConversionInfo &conversionInfo = conversion.second;
        stream->writeVector(conversionInfo.stdInfo());
        stream->writeVector(conversionInfo.metalInfo());
        stream->writeInt<size_t>(conversionInfo.stdSize());
        stream->writeInt<size_t>(conversionInfo.metalSize());
    }
}

angle::Result ProgramExecutableMtl::loadInterfaceBlockInfo(gl::BinaryInputStream *stream)
{
    mUniformBlockConversions.clear();
    // First, load the number of Ib's to process
    uint32_t numBlocks = stream->readInt<uint32_t>();
    // Next, iterate through all of the conversions.
    for (uint32_t nBlocks = 0; nBlocks < numBlocks; ++nBlocks)
    {
        // Read the name of the conversion
        std::string blockName = stream->readString();
        // Read the number of entries in the conversion
        std::vector<sh::BlockMemberInfo> stdInfo, metalInfo;
        stream->readVector(&stdInfo);
        stream->readVector(&metalInfo);
        size_t stdSize   = stream->readInt<size_t>();
        size_t metalSize = stream->readInt<size_t>();
        mUniformBlockConversions.insert(
            {blockName, UBOConversionInfo(stdInfo, metalInfo, stdSize, metalSize)});
    }
    return angle::Result::Continue;
}

void ProgramExecutableMtl::saveDefaultUniformBlocksInfo(gl::BinaryOutputStream *stream)
{
    // Serializes the uniformLayout data of mDefaultUniformBlocks
    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        stream->writeVector(mDefaultUniformBlocks[shaderType].uniformLayout);
    }

    // Serializes required uniform block memory sizes
    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        stream->writeInt(mDefaultUniformBlocks[shaderType].uniformData.size());
    }
}

angle::Result ProgramExecutableMtl::loadDefaultUniformBlocksInfo(mtl::Context *context,
                                                                 gl::BinaryInputStream *stream)
{
    gl::ShaderMap<size_t> requiredBufferSize;
    requiredBufferSize.fill(0);
    // Deserializes the uniformLayout data of mDefaultUniformBlocks
    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        stream->readVector(&mDefaultUniformBlocks[shaderType].uniformLayout);
    }

    // Deserializes required uniform block memory sizes
    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        requiredBufferSize[shaderType] = stream->readInt<size_t>();
    }

    return resizeDefaultUniformBlocksMemory(context, requiredBufferSize);
}

void ProgramExecutableMtl::saveShaderInternalInfo(gl::BinaryOutputStream *stream)
{
    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        stream->writeInt<int>(mMslShaderTranslateInfo[shaderType].hasUBOArgumentBuffer);
        for (const mtl::SamplerBinding &binding :
             mMslShaderTranslateInfo[shaderType].actualSamplerBindings)
        {
            stream->writeInt<uint32_t>(binding.textureBinding);
            stream->writeInt<uint32_t>(binding.samplerBinding);
        }
        for (int rwTextureBinding : mMslShaderTranslateInfo[shaderType].actualImageBindings)
        {
            stream->writeInt<int>(rwTextureBinding);
        }

        for (uint32_t uboBinding : mMslShaderTranslateInfo[shaderType].actualUBOBindings)
        {
            stream->writeInt<uint32_t>(uboBinding);
        }
        stream->writeBool(mMslShaderTranslateInfo[shaderType].hasInvariant);
    }
    for (size_t xfbBindIndex = 0; xfbBindIndex < mtl::kMaxShaderXFBs; xfbBindIndex++)
    {
        stream->writeInt(
            mMslShaderTranslateInfo[gl::ShaderType::Vertex].actualXFBBindings[xfbBindIndex]);
    }

    // Write out XFB info.
    {
        stream->writeInt<int>(mMslXfbOnlyVertexShaderInfo.hasUBOArgumentBuffer);
        for (mtl::SamplerBinding &binding : mMslXfbOnlyVertexShaderInfo.actualSamplerBindings)
        {
            stream->writeInt<uint32_t>(binding.textureBinding);
            stream->writeInt<uint32_t>(binding.samplerBinding);
        }
        for (int rwTextureBinding : mMslXfbOnlyVertexShaderInfo.actualImageBindings)
        {
            stream->writeInt<int>(rwTextureBinding);
        }

        for (uint32_t &uboBinding : mMslXfbOnlyVertexShaderInfo.actualUBOBindings)
        {
            stream->writeInt<uint32_t>(uboBinding);
        }
        for (size_t xfbBindIndex = 0; xfbBindIndex < mtl::kMaxShaderXFBs; xfbBindIndex++)
        {
            stream->writeInt(mMslXfbOnlyVertexShaderInfo.actualXFBBindings[xfbBindIndex]);
        }
    }

    stream->writeBool(mProgramHasFlatAttributes);
}

void ProgramExecutableMtl::loadShaderInternalInfo(gl::BinaryInputStream *stream)
{
    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        mMslShaderTranslateInfo[shaderType].hasUBOArgumentBuffer = stream->readInt<int>() != 0;
        for (mtl::SamplerBinding &binding :
             mMslShaderTranslateInfo[shaderType].actualSamplerBindings)
        {
            binding.textureBinding = stream->readInt<uint32_t>();
            binding.samplerBinding = stream->readInt<uint32_t>();
        }
        for (int &rwTextureBinding : mMslShaderTranslateInfo[shaderType].actualImageBindings)
        {
            rwTextureBinding = stream->readInt<int>();
        }

        for (uint32_t &uboBinding : mMslShaderTranslateInfo[shaderType].actualUBOBindings)
        {
            uboBinding = stream->readInt<uint32_t>();
        }
        mMslShaderTranslateInfo[shaderType].hasInvariant = stream->readBool();
    }

    for (size_t xfbBindIndex = 0; xfbBindIndex < mtl::kMaxShaderXFBs; xfbBindIndex++)
    {
        stream->readInt(
            &mMslShaderTranslateInfo[gl::ShaderType::Vertex].actualXFBBindings[xfbBindIndex]);
    }
    // Load Transform Feedback info
    {
        mMslXfbOnlyVertexShaderInfo.hasUBOArgumentBuffer = stream->readInt<int>() != 0;
        for (mtl::SamplerBinding &binding : mMslXfbOnlyVertexShaderInfo.actualSamplerBindings)
        {
            binding.textureBinding = stream->readInt<uint32_t>();
            binding.samplerBinding = stream->readInt<uint32_t>();
        }
        for (int &rwTextureBinding : mMslXfbOnlyVertexShaderInfo.actualImageBindings)
        {
            rwTextureBinding = stream->readInt<int>();
        }

        for (uint32_t &uboBinding : mMslXfbOnlyVertexShaderInfo.actualUBOBindings)
        {
            uboBinding = stream->readInt<uint32_t>();
        }
        for (size_t xfbBindIndex = 0; xfbBindIndex < mtl::kMaxShaderXFBs; xfbBindIndex++)
        {
            stream->readInt(&mMslXfbOnlyVertexShaderInfo.actualXFBBindings[xfbBindIndex]);
        }
        mMslXfbOnlyVertexShaderInfo.metalLibrary = nullptr;
    }

    mProgramHasFlatAttributes = stream->readBool();
}

void ProgramExecutableMtl::saveTranslatedShaders(gl::BinaryOutputStream *stream)
{
    auto writeTranslatedSource = [](gl::BinaryOutputStream *stream,
                                    const mtl::TranslatedShaderInfo &shaderInfo) {
        const std::string &source =
            shaderInfo.metalShaderSource ? *shaderInfo.metalShaderSource : std::string();
        stream->writeString(source);
    };

    // Write out shader sources for all shader types
    for (const gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        writeTranslatedSource(stream, mMslShaderTranslateInfo[shaderType]);
    }
    writeTranslatedSource(stream, mMslXfbOnlyVertexShaderInfo);
}

void ProgramExecutableMtl::loadTranslatedShaders(gl::BinaryInputStream *stream)
{
    auto readTranslatedSource = [](gl::BinaryInputStream *stream,
                                   mtl::TranslatedShaderInfo &shaderInfo) {
        std::string source = stream->readString();
        if (!source.empty())
        {
            shaderInfo.metalShaderSource = std::make_shared<const std::string>(std::move(source));
        }
        else
        {
            shaderInfo.metalShaderSource = nullptr;
        }
    };

    // Read in shader sources for all shader types
    for (const gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        readTranslatedSource(stream, mMslShaderTranslateInfo[shaderType]);
    }
    readTranslatedSource(stream, mMslXfbOnlyVertexShaderInfo);
}

void ProgramExecutableMtl::linkUpdateHasFlatAttributes(
    const gl::SharedCompiledShaderState &vertexShader)
{
    mProgramHasFlatAttributes = false;

    const auto &programInputs = mExecutable->getProgramInputs();
    for (auto &attribute : programInputs)
    {
        if (attribute.getInterpolation() == sh::INTERPOLATION_FLAT)
        {
            mProgramHasFlatAttributes = true;
            return;
        }
    }

    const auto &flatVaryings = vertexShader->outputVaryings;
    for (auto &attribute : flatVaryings)
    {
        if (attribute.interpolation == sh::INTERPOLATION_FLAT)
        {
            mProgramHasFlatAttributes = true;
            return;
        }
    }
}

angle::Result ProgramExecutableMtl::initDefaultUniformBlocks(
    mtl::Context *context,
    const gl::ShaderMap<gl::SharedCompiledShaderState> &shaders)
{
    // Process vertex and fragment uniforms into std140 packing.
    gl::ShaderMap<sh::BlockLayoutMap> layoutMap;
    gl::ShaderMap<size_t> requiredBufferSize;
    requiredBufferSize.fill(0);

    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        const gl::SharedCompiledShaderState &shader = shaders[shaderType];
        if (shader)
        {
            const std::vector<sh::Uniform> &uniforms = shader->uniforms;
            InitDefaultUniformBlock(uniforms, &layoutMap[shaderType],
                                    &requiredBufferSize[shaderType]);
            // Set up block conversion buffer
            initUniformBlocksRemapper(shader);
        }
    }

    // Init the default block layout info.
    const auto &uniforms         = mExecutable->getUniforms();
    const auto &uniformNames     = mExecutable->getUniformNames();
    const auto &uniformLocations = mExecutable->getUniformLocations();
    for (const gl::VariableLocation &location : uniformLocations)
    {
        gl::ShaderMap<sh::BlockMemberInfo> layoutInfo;

        if (location.used() && !location.ignored)
        {
            const gl::LinkedUniform &uniform = uniforms[location.index];
            if (uniform.isInDefaultBlock() && !uniform.isSampler() && !uniform.isImage())
            {
                std::string uniformName = uniformNames[location.index];
                if (uniform.isArray())
                {
                    // Gets the uniform name without the [0] at the end.
                    uniformName = gl::ParseResourceName(uniformName, nullptr);
                }

                bool found = false;

                for (gl::ShaderType shaderType : gl::AllShaderTypes())
                {
                    auto it = layoutMap[shaderType].find(uniformName);
                    if (it != layoutMap[shaderType].end())
                    {
                        found                  = true;
                        layoutInfo[shaderType] = it->second;
                    }
                }

                ASSERT(found);
            }
        }

        for (gl::ShaderType shaderType : gl::AllShaderTypes())
        {
            mDefaultUniformBlocks[shaderType].uniformLayout.push_back(layoutInfo[shaderType]);
        }
    }

    return resizeDefaultUniformBlocksMemory(context, requiredBufferSize);
}

angle::Result ProgramExecutableMtl::resizeDefaultUniformBlocksMemory(
    mtl::Context *context,
    const gl::ShaderMap<size_t> &requiredBufferSize)
{
    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        if (requiredBufferSize[shaderType] > 0)
        {
            ASSERT(requiredBufferSize[shaderType] <= mtl::kDefaultUniformsMaxSize);

            ANGLE_CHECK_GL_ALLOC(context, mDefaultUniformBlocks[shaderType].uniformData.resize(
                                              requiredBufferSize[shaderType]));
            // Initialize uniform buffer memory to zero by default.
            mDefaultUniformBlocks[shaderType].uniformData.fill(0);
            mDefaultUniformBlocksDirty.set(shaderType);
        }
    }

    return angle::Result::Continue;
}

// TODO(http://anglebug.com/42266442) Upgrade ANGLE Uniform buffer remapper to compute shaders
void ProgramExecutableMtl::initUniformBlocksRemapper(const gl::SharedCompiledShaderState &shader)
{
    angle::HashMap<std::string, UBOConversionInfo> conversionMap;
    const std::vector<sh::InterfaceBlock> ibs = shader->uniformBlocks;
    for (const sh::InterfaceBlock &ib : ibs)
    {

        if (mUniformBlockConversions.find(ib.name) == mUniformBlockConversions.end())
        {
            mtl::BlockLayoutEncoderMTL metalEncoder;
            sh::BlockLayoutEncoder *encoder;
            switch (ib.layout)
            {
                case sh::BLOCKLAYOUT_PACKED:
                case sh::BLOCKLAYOUT_SHARED:
                case sh::BLOCKLAYOUT_STD140:
                {
                    Std140BlockLayoutEncoderFactory factory;
                    encoder = factory.makeEncoder();
                }
                break;
                case sh::BLOCKLAYOUT_STD430:
                {
                    Std430BlockLayoutEncoderFactory factory;
                    encoder = factory.makeEncoder();
                }
                break;
            }
            sh::BlockLayoutMap blockLayoutMapOut, stdMapOut;

            sh::GetInterfaceBlockInfo(ib.fields, "", &metalEncoder, &blockLayoutMapOut);
            sh::GetInterfaceBlockInfo(ib.fields, "", encoder, &stdMapOut);

            auto stdIterator = stdMapOut.begin();
            auto mtlIterator = blockLayoutMapOut.begin();

            std::vector<sh::BlockMemberInfo> stdConversions, mtlConversions;
            while (stdIterator != stdMapOut.end())
            {
                stdConversions.push_back(stdIterator->second);
                mtlConversions.push_back(mtlIterator->second);
                stdIterator++;
                mtlIterator++;
            }
            std::sort(stdConversions.begin(), stdConversions.end(), CompareBlockInfo);
            std::sort(mtlConversions.begin(), mtlConversions.end(), CompareBlockInfo);

            size_t stdSize    = encoder->getCurrentOffset();
            size_t metalAlign = GetAlignmentOfUniformGroup(&blockLayoutMapOut);
            size_t metalSize  = roundUp(metalEncoder.getCurrentOffset(), metalAlign);

            conversionMap.insert(
                {ib.name, UBOConversionInfo(stdConversions, mtlConversions, stdSize, metalSize)});
            SafeDelete(encoder);
        }
    }
    mUniformBlockConversions.insert(conversionMap.begin(), conversionMap.end());
}

mtl::BufferPool *ProgramExecutableMtl::getBufferPool(ContextMtl *context, gl::ShaderType shaderType)
{
    auto &pool = mDefaultUniformBufferPools[shaderType];
    if (pool == nullptr)
    {
        DefaultUniformBlockMtl &uniformBlock = mDefaultUniformBlocks[shaderType];

        // Size each buffer to hold 10 draw calls worth of uniform updates before creating extra
        // buffers. This number was chosen loosely to balance the size of buffers versus the total
        // number allocated. Without any sub-allocation, the total buffer count can reach the
        // thousands when many draw calls are issued with the same program.
        size_t bufferSize =
            std::max(uniformBlock.uniformData.size() * 10, mtl::kDefaultUniformsMaxSize * 2);

        pool.reset(new mtl::BufferPool(false));

        // Allow unbounded growth of the buffer count. Doing a full CPU/GPU sync waiting for new
        // uniform uploads has catastrophic performance cost.
        pool->initialize(context, bufferSize, mtl::kUniformBufferSettingOffsetMinAlignment, 0);
    }
    return pool.get();
}

angle::Result ProgramExecutableMtl::setupDraw(const gl::Context *glContext,
                                              mtl::RenderCommandEncoder *cmdEncoder,
                                              const mtl::RenderPipelineDesc &pipelineDesc,
                                              bool pipelineDescChanged,
                                              bool forceTexturesSetting,
                                              bool uniformBuffersDirty)
{
    ContextMtl *context = mtl::GetImpl(glContext);

    if (pipelineDescChanged)
    {
        id<MTLFunction> vertexShader = nil;
        ANGLE_TRY(
            getSpecializedShader(context, gl::ShaderType::Vertex, pipelineDesc, &vertexShader));

        id<MTLFunction> fragmentShader = nil;
        ANGLE_TRY(
            getSpecializedShader(context, gl::ShaderType::Fragment, pipelineDesc, &fragmentShader));

        angle::ObjCPtr<id<MTLRenderPipelineState>> pipelineState;
        ANGLE_TRY(context->getPipelineCache().getRenderPipeline(
            context, vertexShader, fragmentShader, pipelineDesc, &pipelineState));

        cmdEncoder->setRenderPipelineState(pipelineState);

        // We need to rebind uniform buffers & textures also
        mDefaultUniformBlocksDirty.set();
        mSamplerBindingsDirty.set();

        // Cache current shader variant references for easier querying.
        mCurrentShaderVariants[gl::ShaderType::Vertex] =
            &mVertexShaderVariants[pipelineDesc.getRasterizationType()];

        const bool multisampledRendering = pipelineDesc.outputDescriptor.getRasterSampleCount() > 1;
        const bool allowFragDepthWrite =
            pipelineDesc.outputDescriptor.getDepthAttachmentPixelFormat() != MTLPixelFormatInvalid;
        mCurrentShaderVariants[gl::ShaderType::Fragment] =
            pipelineDesc.rasterizationEnabled()
                ? &mFragmentShaderVariants[PipelineParametersToFragmentShaderVariantIndex(
                      multisampledRendering, allowFragDepthWrite)]
                : nullptr;
    }

    ANGLE_TRY(commitUniforms(context, cmdEncoder));
    ANGLE_TRY(updateTextures(glContext, cmdEncoder, forceTexturesSetting));

    if (uniformBuffersDirty || pipelineDescChanged)
    {
        ANGLE_TRY(updateUniformBuffers(context, cmdEncoder, pipelineDesc));
    }

    ANGLE_TRY(bindShaderStorageBuffers(context, cmdEncoder));

    if (pipelineDescChanged)
    {
        ANGLE_TRY(updateXfbBuffers(context, cmdEncoder, pipelineDesc));
    }

    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::setupDispatch(const gl::Context *glContext,
                                                  mtl::ComputeCommandEncoder *cmdEncoder,
                                                  GLuint numGroupsX,
                                                  GLuint numGroupsY,
                                                  GLuint numGroupsZ)
{
    ContextMtl *context = mtl::GetImpl(glContext);
    id<MTLFunction> cs = nil;
    ANGLE_TRY(getComputeShader(context, &cs));

    angle::ObjCPtr<id<MTLComputePipelineState>> ps;
    ANGLE_TRY(context->getPipelineCache().getComputePipeline(context, cs, &ps));
    cmdEncoder->setComputePipelineState(ps);

    ANGLE_TRY(commitUniforms(context, cmdEncoder));
    ANGLE_TRY(updateComputeUniformBuffers(context, cmdEncoder));

    ANGLE_TRY(bindShaderStorageBuffers(context, cmdEncoder));
    ANGLE_TRY(bindAtomicCounterBuffer(context, cmdEncoder));
    ANGLE_TRY(updateComputeTextures(glContext, cmdEncoder));

    const MTLSize groups = MTLSizeMake(numGroupsX, numGroupsY, numGroupsZ);

    const MTLSize per = GetThreadsPerThreadgroup(*mExecutable);

    cmdEncoder->dispatch(groups, per);
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::setupDispatchIndirect(
    const gl::Context *glContext,
    mtl::ComputeCommandEncoder *cmdEncoder,
    const mtl::BufferRef &indirectBuffer,
    size_t indirectBufferOffset)
{
    ContextMtl *context = mtl::GetImpl(glContext);
    id<MTLFunction> cs = nil;
    ANGLE_TRY(getComputeShader(context, &cs));

    angle::ObjCPtr<id<MTLComputePipelineState>> ps;
    ANGLE_TRY(context->getPipelineCache().getComputePipeline(context, cs, &ps));
    cmdEncoder->setComputePipelineState(ps);

    ANGLE_TRY(commitUniforms(context, cmdEncoder));
    ANGLE_TRY(updateComputeUniformBuffers(context, cmdEncoder));

    ANGLE_TRY(bindShaderStorageBuffers(context, cmdEncoder));
    ANGLE_TRY(bindAtomicCounterBuffer(context, cmdEncoder));
    ANGLE_TRY(updateComputeTextures(glContext, cmdEncoder));

    const MTLSize per = GetThreadsPerThreadgroup(*mExecutable);

    cmdEncoder->dispatchThreadgroupsIndirect(indirectBuffer, indirectBufferOffset, per);
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::bindShaderStorageBuffers(
    ContextMtl *context,
    mtl::ComputeCommandEncoder *cmdEncoder)
{
    const std::vector<gl::InterfaceBlock> &blocks = mExecutable->getShaderStorageBlocks();
    if (blocks.empty() && !mExecutable->hasAtomicCounterBuffers())
    {
        return angle::Result::Continue;
    }

    mtl::BufferSlice lengthSlice;
    ANGLE_TRY(prepareShaderStorageLengths(context, &lengthSlice));
    cmdEncoder->setBuffer(lengthSlice.buffer(), lengthSlice.offset(), mtl::kSSBOLengthBindingIndex);

    const gl::State &glState = context->getState();
    for (uint32_t i = 0; i < blocks.size(); ++i)
    {
        if (!blocks[i].activeShaders().test(gl::ShaderType::Compute))
        {
            continue;
        }
        // GLES has no glShaderStorageBlockBinding; the shader-declared binding is the
        // buffer binding point and matches the MSL slot emitted by the translator.
        const GLuint binding = mExecutable->getShaderStorageBlockBinding(i);
        if (binding >= mtl::kMaxShaderStorageBuffers)
        {
            continue;
        }
        const uint32_t slot = mtl::kSSBOBindingIndexStart + binding;
        const gl::OffsetBindingPointer<gl::Buffer> &buf =
            glState.getIndexedShaderStorageBuffer(binding);
        if (buf.get() == nullptr)
        {
            cmdEncoder->setBuffer(mtl::BufferRef(), 0, slot);
            continue;
        }

        const mtl::BufferRef &bufferRef = mtl::GetImpl(buf.get())->getCurrentBuffer();
        if (!bufferRef)
        {
            cmdEncoder->setBuffer(mtl::BufferRef(), 0, slot);
            continue;
        }

        const size_t offset = std::min<size_t>(buf.getOffset(), bufferRef->size());
        cmdEncoder->setBufferForWrite(bufferRef, offset, slot);
    }
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::bindShaderStorageBuffers(ContextMtl *context,
                                                             mtl::RenderCommandEncoder *cmdEncoder)
{
    const std::vector<gl::InterfaceBlock> &blocks = mExecutable->getShaderStorageBlocks();
    if (blocks.empty())
    {
        return angle::Result::Continue;
    }

    mtl::BufferSlice lengthSlice;
    ANGLE_TRY(prepareShaderStorageLengths(context, &lengthSlice));

    const gl::State &glState = context->getState();
    for (gl::ShaderType shaderType : gl::kAllGLES2ShaderTypes)
    {
        if (!mCurrentShaderVariants[shaderType] ||
            !mCurrentShaderVariants[shaderType]->translatedSrcInfo)
        {
            continue;
        }

        bool stageHasShaderStorage = false;
        for (const gl::InterfaceBlock &block : blocks)
        {
            stageHasShaderStorage = stageHasShaderStorage || block.activeShaders().test(shaderType);
        }
        if (!stageHasShaderStorage)
        {
            continue;
        }

        cmdEncoder->setBuffer(shaderType, lengthSlice.buffer(), lengthSlice.offset(),
                              mtl::kSSBOLengthBindingIndex);
        for (uint32_t i = 0; i < blocks.size(); ++i)
        {
            if (!blocks[i].activeShaders().test(shaderType))
            {
                continue;
            }
            const GLuint binding = mExecutable->getShaderStorageBlockBinding(i);
            if (binding >= mtl::kMaxShaderStorageBuffers)
            {
                continue;
            }
            const uint32_t slot = mtl::kSSBOBindingIndexStart + binding;
            const gl::OffsetBindingPointer<gl::Buffer> &buf =
                glState.getIndexedShaderStorageBuffer(binding);
            if (buf.get() == nullptr)
            {
                cmdEncoder->setBuffer(shaderType, mtl::BufferRef(), 0, slot);
                continue;
            }

            const mtl::BufferRef &bufferRef = mtl::GetImpl(buf.get())->getCurrentBuffer();
            if (!bufferRef)
            {
                cmdEncoder->setBuffer(shaderType, mtl::BufferRef(), 0, slot);
                continue;
            }

            const size_t offset = std::min<size_t>(buf.getOffset(), bufferRef->size());
            cmdEncoder->setBufferForWrite(shaderType, bufferRef, offset, slot);
        }
    }
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::prepareShaderStorageLengths(ContextMtl *context,
                                                                mtl::BufferSlice *sliceOut)
{
    const std::vector<gl::InterfaceBlock> &blocks          = mExecutable->getShaderStorageBlocks();
    const gl::State &glState                               = context->getState();
    const std::vector<gl::BufferVariable> &bufferVariables = mExecutable->getBufferVariables();

    std::array<uint32_t, mtl::kMaxShaderStorageBuffers> lengths = {};
    for (uint32_t blockIndex = 0; blockIndex < blocks.size(); ++blockIndex)
    {
        const GLuint binding = mExecutable->getShaderStorageBlockBinding(blockIndex);
        if (binding >= mtl::kMaxShaderStorageBuffers)
        {
            continue;
        }
        const gl::OffsetBindingPointer<gl::Buffer> &bufferBinding =
            glState.getIndexedShaderStorageBuffer(binding);
        if (bufferBinding.get() == nullptr)
        {
            continue;
        }
        lengths[binding] =
            GetShaderStorageArrayLength(blocks[blockIndex], bufferVariables, bufferBinding,
                                        mtl::GetImpl(bufferBinding.get())->size());
    }

    if (mSSBOLengthCacheValid && lengths == mCachedSSBOLengths)
    {
        *sliceOut = mCachedSSBOLengthSlice;
        return angle::Result::Continue;
    }

    if (!mSSBOLengthBufferInitialized)
    {
        mSSBOLengthBufferPool.initialize(context, mtl::kMaxShaderStorageBuffers * sizeof(uint32_t),
                                         mtl::kUniformBufferSettingOffsetMinAlignment, 0);
        mSSBOLengthBufferInitialized = true;
    }

    mSSBOLengthBufferPool.releaseInFlightBuffers(context);
    mtl::BufferSlice lengthSlice;
    angle::Span<uint8_t> mapped;
    ANGLE_TRY(mSSBOLengthBufferPool.allocateAndMap(
        context, static_cast<size_t>(lengths.size() * sizeof(uint32_t)), &mapped, &lengthSlice));
    angle::SpanMemcpy(mapped,
                      angle::Span<const uint8_t>(reinterpret_cast<const uint8_t *>(lengths.data()),
                                                 lengths.size() * sizeof(uint32_t)));
    ANGLE_TRY(mSSBOLengthBufferPool.commit(context));

    mCachedSSBOLengths     = lengths;
    mCachedSSBOLengthSlice = lengthSlice;
    mSSBOLengthCacheValid  = true;
    *sliceOut              = lengthSlice;
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::bindAtomicCounterBuffer(
    ContextMtl *context,
    mtl::ComputeCommandEncoder *cmdEncoder)
{
    if (!mExecutable->hasAtomicCounterBuffers())
    {
        return angle::Result::Continue;
    }

    const gl::State &glState = context->getState();
    if (glState.getAtomicCounterBufferCount() == 0)
    {
        cmdEncoder->setBuffer(mtl::BufferRef(), 0, mtl::kAtomicCounterBindingIndex);
        return angle::Result::Continue;
    }

    const gl::OffsetBindingPointer<gl::Buffer> &buf = glState.getIndexedAtomicCounterBuffer(0);
    if (buf.get() == nullptr)
    {
        cmdEncoder->setBuffer(mtl::BufferRef(), 0, mtl::kAtomicCounterBindingIndex);
        return angle::Result::Continue;
    }

    const mtl::BufferRef &bufferRef = mtl::GetImpl(buf.get())->getCurrentBuffer();
    if (!bufferRef)
    {
        cmdEncoder->setBuffer(mtl::BufferRef(), 0, mtl::kAtomicCounterBindingIndex);
        return angle::Result::Continue;
    }

    const size_t offset = std::min<size_t>(buf.getOffset(), bufferRef->size());
    cmdEncoder->setBufferForWrite(bufferRef, offset, mtl::kAtomicCounterBindingIndex);
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::getSpecializedShader(
    ContextMtl *context,
    gl::ShaderType shaderType,
    const mtl::RenderPipelineDesc &renderPipelineDesc,
    id<MTLFunction> *shaderOut)
{
    static_assert(YES == 1, "YES should have value of 1");

    mtl::TranslatedShaderInfo *translatedMslInfo = &mMslShaderTranslateInfo[shaderType];
    ProgramShaderObjVariantMtl *shaderVariant;
    angle::ObjCPtr<MTLFunctionConstantValues> funcConstants;

    if (shaderType == gl::ShaderType::Vertex)
    {
        // For vertex shader, we need to create 3 variants, one with emulated rasterization
        // discard, one with true rasterization discard and one without.
        shaderVariant = &mVertexShaderVariants[renderPipelineDesc.getRasterizationType()];
        if (shaderVariant->metalShader)
        {
            // Already created.
            *shaderOut = shaderVariant->metalShader;
            return angle::Result::Continue;
        }

        if (renderPipelineDesc.getRasterizationType() == mtl::RenderPipelineRasterization::Disabled)
        {
            // Special case: XFB output only vertex shader.
            ASSERT(!mExecutable->getLinkedTransformFeedbackVaryings().empty());
            translatedMslInfo = &mMslXfbOnlyVertexShaderInfo;
            if (!translatedMslInfo->metalLibrary)
            {
                // Lazily compile XFB only shader
                gl::InfoLog infoLog;
                ANGLE_TRY(CreateMslShaderLib(context, infoLog, &mMslXfbOnlyVertexShaderInfo,
                                             {{"TRANSFORM_FEEDBACK_ENABLED", "1"}}));
                translatedMslInfo->metalLibrary.get().label = @"TransformFeedback";
            }
        }

        ANGLE_MTL_OBJC_SCOPE
        {
            BOOL emulateDiscard = renderPipelineDesc.getRasterizationType() ==
                                  mtl::RenderPipelineRasterization::EmulatedDiscard;

            NSString *discardEnabledStr =
                [NSString stringWithUTF8String:sh::mtl::kRasterizerDiscardEnabledConstName];

            funcConstants = angle::adoptObjCPtr([[MTLFunctionConstantValues alloc] init]);
            [funcConstants setConstantValue:&emulateDiscard
                                       type:MTLDataTypeBool
                                   withName:discardEnabledStr];
        }
    }  // if (shaderType == gl::ShaderType::Vertex)
    else if (shaderType == gl::ShaderType::Fragment)
    {
        // For fragment shader, we need to create 4 variants,
        // combining multisampled rendering and depth write enabled states.
        const bool multisampledRendering =
            renderPipelineDesc.outputDescriptor.getRasterSampleCount() > 1;
        const bool allowFragDepthWrite =
            renderPipelineDesc.outputDescriptor.getDepthAttachmentPixelFormat() !=
            MTLPixelFormatInvalid;
        shaderVariant = &mFragmentShaderVariants[PipelineParametersToFragmentShaderVariantIndex(
            multisampledRendering, allowFragDepthWrite)];
        if (shaderVariant->metalShader)
        {
            // Already created.
            *shaderOut = shaderVariant->metalShader;
            return angle::Result::Continue;
        }

        ANGLE_MTL_OBJC_SCOPE
        {
            NSString *multisampledRenderingStr =
                [NSString stringWithUTF8String:sh::mtl::kMultisampledRenderingConstName];

            NSString *depthWriteEnabledStr =
                [NSString stringWithUTF8String:sh::mtl::kDepthWriteEnabledConstName];

            funcConstants = angle::adoptObjCPtr([[MTLFunctionConstantValues alloc] init]);
            [funcConstants setConstantValue:&multisampledRendering
                                       type:MTLDataTypeBool
                                   withName:multisampledRenderingStr];
            [funcConstants setConstantValue:&allowFragDepthWrite
                                       type:MTLDataTypeBool
                                   withName:depthWriteEnabledStr];
        }

    }  // gl::ShaderType::Fragment
    else
    {
        UNREACHABLE();
        return angle::Result::Continue;
    }
    ANGLE_TRY(CreateMslShader(context, translatedMslInfo->metalLibrary, SHADER_ENTRY_NAME,
                              funcConstants.get(), &shaderVariant->metalShader));

    // Store reference to the translated source for easily querying mapped bindings later.
    shaderVariant->translatedSrcInfo = translatedMslInfo;

    // Initialize argument buffer encoder if required
    if (translatedMslInfo->hasUBOArgumentBuffer)
    {
        InitArgumentBufferEncoder(context, shaderVariant->metalShader,
                                  mtl::kUBOArgumentBufferBindingIndex,
                                  &shaderVariant->uboArgBufferEncoder);
    }

    *shaderOut = shaderVariant->metalShader;

    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::commitUniforms(ContextMtl *context,
                                                   mtl::RenderCommandEncoder *cmdEncoder)
{
    for (gl::ShaderType shaderType : gl::kAllGLES2ShaderTypes)
    {
        if (!mDefaultUniformBlocksDirty[shaderType] || !mCurrentShaderVariants[shaderType])
        {
            continue;
        }
        DefaultUniformBlockMtl &uniformBlock = mDefaultUniformBlocks[shaderType];

        if (!uniformBlock.uniformData.size())
        {
            continue;
        }

        // If we exceed the default inline max size, try to allocate a buffer
        bool needsCommitUniform = true;
        if (needsCommitUniform && uniformBlock.uniformData.size() <= mtl::kInlineConstDataMaxSize)
        {
            ASSERT(uniformBlock.uniformData.size() <= mtl::kInlineConstDataMaxSize);
            cmdEncoder->setBytes(shaderType, uniformBlock.uniformData.data(),
                                 uniformBlock.uniformData.size(),
                                 mtl::kDefaultUniformsBindingIndex);
        }
        else if (needsCommitUniform)
        {
            mtl::BufferPool *bufferPool = getBufferPool(context, shaderType);
            bufferPool->releaseInFlightBuffers(context);

            ASSERT(uniformBlock.uniformData.size() <= mtl::kDefaultUniformsMaxSize);
            mtl::BufferSlice uniformBuffer;
            angle::Span<uint8_t> mapped;
            ANGLE_TRY(bufferPool->allocateAndMap(context, uniformBlock.uniformData.size(), &mapped,
                                                 &uniformBuffer));
            angle::SpanMemcpy(mapped, uniformBlock.uniformData.span());
            ANGLE_TRY(bufferPool->commit(context));
            cmdEncoder->setBuffer(shaderType, uniformBuffer.buffer(), uniformBuffer.offset(),
                                  mtl::kDefaultUniformsBindingIndex);
        }

        mDefaultUniformBlocksDirty.reset(shaderType);
    }
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::commitUniforms(ContextMtl *context,
                                                   mtl::ComputeCommandEncoder *cmdEncoder)
{
    const gl::ShaderType shaderType = gl::ShaderType::Compute;

    if (!mDefaultUniformBlocksDirty[shaderType] || !mComputeShaderVariant.metalShader)
    {
        return angle::Result::Continue;
    }

    DefaultUniformBlockMtl &ub = mDefaultUniformBlocks[shaderType];
    if (!ub.uniformData.size())
    {
        return angle::Result::Continue;
    }

    if (ub.uniformData.size() <= mtl::kInlineConstDataMaxSize)
    {
        // Metal setBytes 上限 4KB；compute 没有 stage 区分，binding 直接给 default uniform 槽。
        cmdEncoder->setBytes(ub.uniformData.data(), ub.uniformData.size(),
                             mtl::kDefaultUniformsBindingIndex);
    }
    else
    {
        mtl::BufferPool *pool = getBufferPool(context, shaderType);
        pool->releaseInFlightBuffers(context);

        mtl::BufferSlice slice;
        angle::Span<uint8_t> mapped;
        ANGLE_TRY(pool->allocateAndMap(context, ub.uniformData.size(), &mapped, &slice));
        angle::SpanMemcpy(mapped, ub.uniformData.span());
        ANGLE_TRY(pool->commit(context));

        cmdEncoder->setBuffer(slice.buffer(), slice.offset(), mtl::kDefaultUniformsBindingIndex);
    }

    mDefaultUniformBlocksDirty.reset(shaderType);
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::updateTextures(const gl::Context *glContext,
                                                   mtl::RenderCommandEncoder *cmdEncoder,
                                                   bool forceUpdate)
{
    ContextMtl *contextMtl                          = mtl::GetImpl(glContext);
    const auto &glState                             = glContext->getState();
    const gl::ActiveTexturesCache &completeTextures = glState.getActiveTexturesCache();

    for (gl::ShaderType shaderType : gl::kAllGLES2ShaderTypes)
    {
        if ((!mSamplerBindingsDirty[shaderType] && !forceUpdate) ||
            !mCurrentShaderVariants[shaderType])
        {
            continue;
        }

        const mtl::TranslatedShaderInfo &shaderInfo =
            mCurrentShaderVariants[shaderType]->translatedSrcInfo
                ? *mCurrentShaderVariants[shaderType]->translatedSrcInfo
                : mMslShaderTranslateInfo[shaderType];

        for (uint32_t textureIndex = 0; textureIndex < mExecutable->getSamplerBindings().size();
             ++textureIndex)
        {
            const gl::SamplerBinding &samplerBinding =
                mExecutable->getSamplerBindings()[textureIndex];
            const mtl::SamplerBinding &mslBinding = shaderInfo.actualSamplerBindings[textureIndex];
            if (mslBinding.textureBinding >= mtl::kMaxShaderTextures ||
                mslBinding.samplerBinding >= mtl::kMaxShaderSamplers)
            {
                // No binding assigned
                continue;
            }

            gl::TextureType textureType = samplerBinding.textureType;

            for (uint32_t arrayElement = 0; arrayElement < samplerBinding.textureUnitsCount;
                 ++arrayElement)
            {
                GLuint textureUnit = samplerBinding.getTextureUnit(
                    mExecutable->getSamplerBoundTextureUnits(), arrayElement);
                gl::Texture *texture = completeTextures[textureUnit];
                gl::Sampler *sampler = contextMtl->getState().getSampler(textureUnit);
                uint32_t textureSlot = mslBinding.textureBinding + arrayElement;
                uint32_t samplerSlot = mslBinding.samplerBinding + arrayElement;
                ANGLE_CHECK(
                    contextMtl,
                    textureSlot < mtl::kMaxShaderTextures && samplerSlot < mtl::kMaxShaderSamplers,
                    "Shader texture/sampler binding exceeds Metal argument limits.",
                    GL_INVALID_OPERATION);
                if (!texture)
                {
                    ANGLE_TRY(contextMtl->getIncompleteTexture(glContext, textureType,
                                                               samplerBinding.format, &texture));
                }
                TextureMtl *textureMtl = mtl::GetImpl(texture);
                ANGLE_TRY(textureMtl->bindToShader(glContext, cmdEncoder, shaderType, sampler,
                                                   textureSlot, samplerSlot));
            }  // for array elements
        }      // for sampler bindings

        ANGLE_TRY(bindShaderImages(glContext, cmdEncoder, nullptr, shaderType, shaderInfo));
    }  // for shader types

    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::bindShaderImages(
    const gl::Context *glContext,
    mtl::RenderCommandEncoder *renderCmdEncoder,
    mtl::ComputeCommandEncoder *computeCmdEncoder,
    gl::ShaderType shaderType,
    const mtl::TranslatedShaderInfo &shaderInfo)
{
    const gl::State &glState = glContext->getState();
    ContextMtl *contextMtl   = mtl::GetImpl(glContext);

    auto clearImageBinding = [&](uint32_t slot) {
        if (renderCmdEncoder)
        {
            renderCmdEncoder->setRWTexture(shaderType, mtl::TextureRef(), slot);
        }
        else
        {
            computeCmdEncoder->setTexture(mtl::TextureRef(), slot);
        }
    };

    for (const gl::ImageBinding &imageBinding : mExecutable->getImageBindings())
    {
        if (imageBinding.boundImageUnits.size() != 1)
        {
            // Array-of-images uniforms (image unit arrays) are not bound on Metal.
            WARN() << "bindShaderImages: image unit arrays are not supported on Metal";
            continue;
        }

        const int glslImageBinding = imageBinding.boundImageUnits[0];
        if (glslImageBinding < 0 ||
            glslImageBinding >= static_cast<int>(shaderInfo.actualImageBindings.size()))
        {
            continue;
        }
        const int mtlRWTextureBinding = shaderInfo.actualImageBindings[glslImageBinding];
        if (mtlRWTextureBinding < 0)
        {
            continue;  // The program does not have an image bound at this unit.
        }
        ANGLE_CHECK(contextMtl, mtlRWTextureBinding < static_cast<int>(mtl::kMaxShaderTextures),
                    "Shader image binding exceeds Metal texture argument limit.",
                    GL_INVALID_OPERATION);

        const uint32_t slot            = static_cast<uint32_t>(mtlRWTextureBinding);
        const gl::ImageUnit &imageUnit = glState.getImageUnit(glslImageBinding);
        if (imageUnit.texture.get() == nullptr)
        {
            continue;  // Unbound image unit.
        }
        TextureMtl *textureMtl = mtl::GetImpl(imageUnit.texture.get());
        if (imageUnit.layered)
        {
            // Only single-layer image bindings are supported on Metal.
            WARN() << "bindShaderImages: layered image bindings are not supported on Metal";
            continue;
        }
        GLint layer = imageUnit.layer;
        if (imageUnit.layered)
        {
            // glBindImageTexture ignores the layered flag for non-layered textures. Layered
            // 2D-array/cube image views are not supported by the emitter yet.
            if (imageUnit.texture->getType() != gl::TextureType::_2D)
            {
                WARN() << "bindShaderImages: layered image bindings require a 2D image.";
                clearImageBinding(slot);
                continue;
            }
            layer = 0;
        }
        TextureMtl *textureMtl = mtl::GetImpl(imageUnit.texture.get());
        ANGLE_TRY(textureMtl->bindToShaderImage(glContext, renderCmdEncoder, computeCmdEncoder,
                                                shaderType, slot, imageUnit.level, layer,
                                                imageUnit.format));
    }

    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::updateComputeTextures(const gl::Context *glContext,
                                                          mtl::ComputeCommandEncoder *cmdEncoder)
{
    ContextMtl *contextMtl = mtl::GetImpl(glContext);
    const gl::State &glState = glContext->getState();
    const gl::ActiveTexturesCache &completeTextures = glState.getActiveTexturesCache();
    const mtl::TranslatedShaderInfo &shaderInfo = mMslShaderTranslateInfo[gl::ShaderType::Compute];

    for (uint32_t textureIndex = 0; textureIndex < mExecutable->getSamplerBindings().size();
         ++textureIndex)
    {
        if (textureIndex >= shaderInfo.actualSamplerBindings.size())
        {
            break;
        }

        const gl::SamplerBinding &samplerBinding = mExecutable->getSamplerBindings()[textureIndex];
        const mtl::SamplerBinding &mslBinding = shaderInfo.actualSamplerBindings[textureIndex];
        if (mslBinding.textureBinding >= mtl::kMaxShaderTextures ||
            mslBinding.samplerBinding >= mtl::kMaxShaderSamplers)
        {
            // No binding assigned
            continue;
        }

        for (uint32_t arrayElement = 0; arrayElement < samplerBinding.textureUnitsCount;
             ++arrayElement)
        {
            GLuint textureUnit = samplerBinding.getTextureUnit(
                mExecutable->getSamplerBoundTextureUnits(), arrayElement);
            gl::Texture *texture = completeTextures[textureUnit];
            gl::Sampler *sampler = glState.getSampler(textureUnit);
            uint32_t textureSlot = mslBinding.textureBinding + arrayElement;
            uint32_t samplerSlot = mslBinding.samplerBinding + arrayElement;
            ANGLE_CHECK(
                contextMtl,
                textureSlot < mtl::kMaxShaderTextures && samplerSlot < mtl::kMaxShaderSamplers,
                "Shader texture/sampler binding exceeds Metal argument limits.",
                GL_INVALID_OPERATION);
            if (!texture)
            {
                ANGLE_TRY(contextMtl->getIncompleteTexture(glContext, samplerBinding.textureType,
                                                           samplerBinding.format, &texture));
            }
            TextureMtl *textureMtl = mtl::GetImpl(texture);
            ANGLE_TRY(textureMtl->bindToShaderForCompute(glContext, cmdEncoder, sampler, textureSlot,
                                                         samplerSlot));
        }
    }

    ANGLE_TRY(bindShaderImages(glContext, nullptr, cmdEncoder, gl::ShaderType::Compute,
                               shaderInfo));

    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::updateUniformBuffers(
    ContextMtl *context,
    mtl::RenderCommandEncoder *cmdEncoder,
    const mtl::RenderPipelineDesc &pipelineDesc)
{
    const std::vector<gl::InterfaceBlock> &blocks = mExecutable->getUniformBlocks();
    if (blocks.empty())
    {
        return angle::Result::Continue;
    }

    // These arrays are only used inside this function and its callees.
    ScopedAutoClearVector<uint32_t> scopeArrayClear(&mArgumentBufferRenderStageUsages);
    ScopedAutoClearVector<mtl::BufferSlice> scopeArrayClear2(&mLegalizedOffsetedUniformBuffers);
    mArgumentBufferRenderStageUsages.resize(blocks.size());

    ANGLE_TRY(prepareUniformBufferBindings(context));

    const gl::State &glState = context->getState();

    for (gl::ShaderType shaderType : gl::kAllGLES2ShaderTypes)
    {
        if (!mCurrentShaderVariants[shaderType])
        {
            continue;
        }

        if (mCurrentShaderVariants[shaderType]->translatedSrcInfo->hasUBOArgumentBuffer)
        {
            ANGLE_TRY(encodeUniformBuffersInfoArgumentBuffer(context, cmdEncoder, shaderType));
        }
        else
        {
            ANGLE_TRY(bindUniformBuffersToDiscreteSlots(context, cmdEncoder, shaderType));
        }
    }  // for shader types

    // After encode the uniform buffers into an argument buffer, we need to tell Metal that
    // the buffers are being used by what shader stages.
    for (uint32_t bufferIndex = 0; bufferIndex < blocks.size(); ++bufferIndex)
    {
        const GLuint binding = mExecutable->getUniformBlockBinding(bufferIndex);
        const gl::OffsetBindingPointer<gl::Buffer> &bufferBinding =
            glState.getIndexedUniformBuffer(binding);
        if (bufferBinding.get() == nullptr)
        {
            continue;
        }

        // Remove any other stages other than vertex and fragment.
        uint32_t stages = mArgumentBufferRenderStageUsages[bufferIndex] &
                          (MTLRenderStageVertex | MTLRenderStageFragment);

        if (stages == 0)
        {
            continue;
        }

        cmdEncoder->useResource(mLegalizedOffsetedUniformBuffers[bufferIndex].buffer(),
                                MTLResourceUsageRead, static_cast<MTLRenderStages>(stages));
    }

    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::updateComputeUniformBuffers(
    ContextMtl *context,
    mtl::ComputeCommandEncoder *cmdEncoder)
{
    const std::vector<gl::InterfaceBlock> &blocks = mExecutable->getUniformBlocks();
    if (blocks.empty() || !mComputeShaderVariant.translatedSrcInfo)
    {
        return angle::Result::Continue;
    }

    ScopedAutoClearVector<mtl::BufferSlice> scopeArrayClear(&mLegalizedOffsetedUniformBuffers);
    ANGLE_TRY(prepareUniformBufferBindings(context));

    const mtl::TranslatedShaderInfo &shaderInfo = *mComputeShaderVariant.translatedSrcInfo;
    if (!shaderInfo.hasUBOArgumentBuffer)
    {
        return bindComputeUniformBuffersToDiscreteSlots(context, cmdEncoder, shaderInfo);
    }

    ANGLE_TRY(encodeComputeUniformBuffersInfoArgumentBuffer(context, cmdEncoder, shaderInfo));

    // Only resources referenced indirectly through the argument buffer need explicit useResource;
    // discrete bindings are already registered by setBuffer().
    const gl::State &glState = context->getState();
    for (uint32_t bufferIndex = 0; bufferIndex < blocks.size(); ++bufferIndex)
    {
        const gl::InterfaceBlock &block = blocks[bufferIndex];
        if (!block.activeShaders().test(gl::ShaderType::Compute))
        {
            continue;
        }
        const gl::OffsetBindingPointer<gl::Buffer> &bufferBinding =
            glState.getIndexedUniformBuffer(mExecutable->getUniformBlockBinding(bufferIndex));
        if (bufferBinding.get() == nullptr)
        {
            continue;
        }
        cmdEncoder->useResource(mLegalizedOffsetedUniformBuffers[bufferIndex].buffer(),
                                MTLResourceUsageRead);
    }

    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::prepareUniformBufferBindings(ContextMtl *context)
{
    const std::vector<gl::InterfaceBlock> &blocks = mExecutable->getUniformBlocks();
    mLegalizedOffsetedUniformBuffers.resize(blocks.size());
    return legalizeUniformBufferOffsets(context);
}

angle::Result ProgramExecutableMtl::legalizeUniformBufferOffsets(ContextMtl *context)
{
    const gl::State &glState                      = context->getState();
    const std::vector<gl::InterfaceBlock> &blocks = mExecutable->getUniformBlocks();

    for (uint32_t bufferIndex = 0; bufferIndex < blocks.size(); ++bufferIndex)
    {
        const gl::InterfaceBlock &block = blocks[bufferIndex];
        const GLuint binding            = mExecutable->getUniformBlockBinding(bufferIndex);
        const gl::OffsetBindingPointer<gl::Buffer> &bufferBinding =
            glState.getIndexedUniformBuffer(binding);

        if (bufferBinding.get() == nullptr)
        {
            continue;
        }

        BufferMtl *bufferMtl = mtl::GetImpl(bufferBinding.get());
        size_t srcOffset     = std::min<size_t>(bufferBinding.getOffset(), bufferMtl->size());
        ASSERT(mUniformBlockConversions.find(block.name) != mUniformBlockConversions.end());
        const UBOConversionInfo &conversionInfo = mUniformBlockConversions.at(block.name);

        size_t spaceAvailable  = bufferMtl->size() - srcOffset;
        bool haveSpaceInBuffer = conversionInfo.metalSize() <= spaceAvailable;
        if (conversionInfo.needsConversion() || !haveSpaceInBuffer)
        {

            UniformConversionBufferMtl *conversion =
                (UniformConversionBufferMtl *)bufferMtl->getUniformConversionBuffer(
                    context, mProgramSerialId.getValue(),
                    std::pair<size_t, size_t>(bufferIndex, srcOffset), conversionInfo.stdSize());
            // Has the content of the buffer has changed since last conversion?
            if (conversion->dirty)
            {
                angle::Span<const uint8_t> source =
                    bufferMtl->getBufferDataReadOnly(context, conversion->initialSrcOffset());

                mtl::BufferSlice converted;
                ANGLE_TRY(ConvertUniformBufferData(context, conversionInfo, &conversion->bufferPool,
                                                   source.data(), source.size(), &converted));
                conversion->buffer = std::move(converted);
                conversion->dirty = false;
            }
            // Calculate offset in new block.
            size_t dstOffsetSource = srcOffset - conversion->initialSrcOffset();
            ASSERT(dstOffsetSource % conversionInfo.stdSize() == 0);
            unsigned int numBlocksToOffset =
                (unsigned int)(dstOffsetSource / conversionInfo.stdSize());
            size_t bytesToOffset = numBlocksToOffset * conversionInfo.metalSize();

            mLegalizedOffsetedUniformBuffers[bufferIndex] =
                conversion->buffer.subslice(bytesToOffset);
            // Ensure that the converted info can fit in the buffer.
            ASSERT(bytesToOffset + conversionInfo.metalSize() <= conversion->buffer.size());
        }
        else
        {
            mtl::BufferRef buf   = bufferMtl->getCurrentBuffer();
            size_t bindingOffset = bufferBinding.getOffset();
            mLegalizedOffsetedUniformBuffers[bufferIndex] =
                mtl::BufferSlice(buf).subslice(bindingOffset);
        }
    }
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::bindUniformBuffersToDiscreteSlots(
    ContextMtl *context,
    mtl::RenderCommandEncoder *cmdEncoder,
    gl::ShaderType shaderType)
{
    const gl::State &glState                      = context->getState();
    const std::vector<gl::InterfaceBlock> &blocks = mExecutable->getUniformBlocks();
    const mtl::TranslatedShaderInfo &shaderInfo =
        *mCurrentShaderVariants[shaderType]->translatedSrcInfo;

    BindDiscreteUniformBuffers(
        *mExecutable, glState, blocks, mLegalizedOffsetedUniformBuffers, shaderType, shaderInfo,
        [&](const mtl::BufferSlice &slice, uint32_t bufferIndex) {
            cmdEncoder->setBuffer(shaderType, slice.buffer(), slice.offset(), bufferIndex);
        });
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::bindComputeUniformBuffersToDiscreteSlots(
    ContextMtl *context,
    mtl::ComputeCommandEncoder *cmdEncoder,
    const mtl::TranslatedShaderInfo &shaderInfo)
{
    const gl::State &glState                      = context->getState();
    const std::vector<gl::InterfaceBlock> &blocks = mExecutable->getUniformBlocks();

    BindDiscreteUniformBuffers(
        *mExecutable, glState, blocks, mLegalizedOffsetedUniformBuffers, gl::ShaderType::Compute,
        shaderInfo, [&](const mtl::BufferSlice &slice, uint32_t bufferIndex) {
            cmdEncoder->setBuffer(slice.buffer(), slice.offset(), bufferIndex);
        });
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::encodeUniformBuffersInfoArgumentBuffer(
    ContextMtl *context,
    mtl::RenderCommandEncoder *cmdEncoder,
    gl::ShaderType shaderType)
{
    ASSERT(mCurrentShaderVariants[shaderType]->translatedSrcInfo);
    const mtl::TranslatedShaderInfo &shaderInfo =
        *mCurrentShaderVariants[shaderType]->translatedSrcInfo;

    mtl::BufferSlice argumentBuffer;
    ANGLE_TRY(encodeUniformBuffersIntoArgumentBuffer(
        context, shaderType, shaderInfo, mCurrentShaderVariants[shaderType]->uboArgBufferEncoder,
        /*recordRenderStage=*/true, &argumentBuffer));

    cmdEncoder->setBuffer(shaderType, argumentBuffer.buffer(), argumentBuffer.offset(),
                          mtl::kUBOArgumentBufferBindingIndex);
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::encodeComputeUniformBuffersInfoArgumentBuffer(
    ContextMtl *context,
    mtl::ComputeCommandEncoder *cmdEncoder,
    const mtl::TranslatedShaderInfo &shaderInfo)
{
    mtl::BufferSlice argumentBuffer;
    ANGLE_TRY(encodeUniformBuffersIntoArgumentBuffer(context, gl::ShaderType::Compute, shaderInfo,
                                                     mComputeShaderVariant.uboArgBufferEncoder,
                                                     /*recordRenderStage=*/false, &argumentBuffer));

    cmdEncoder->setBuffer(argumentBuffer.buffer(), argumentBuffer.offset(),
                          mtl::kUBOArgumentBufferBindingIndex);
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::encodeUniformBuffersIntoArgumentBuffer(
    ContextMtl *context,
    gl::ShaderType shaderType,
    const mtl::TranslatedShaderInfo &shaderInfo,
    ProgramArgumentBufferEncoderMtl &bufferEncoder,
    bool recordRenderStage,
    mtl::BufferSlice *argumentBufferOut)
{
    const gl::State &glState                      = context->getState();
    const std::vector<gl::InterfaceBlock> &blocks = mExecutable->getUniformBlocks();
    ProgramArgumentBufferEncoderMtl &encoder      = bufferEncoder;
    ANGLE_CHECK(context, encoder.metalArgBufferEncoder.get() != nil,
                "Uniform buffer argument encoder is unavailable.", GL_INVALID_OPERATION);
    mtl::BufferSlice argumentBuffer;
    encoder.bufferPool.releaseInFlightBuffers(context);
    ANGLE_TRY(encoder.bufferPool.allocate(
        context, encoder.metalArgBufferEncoder.get().encodedLength, &argumentBuffer));

    // MTLArgumentEncoder modifies the buffer indirectly on CPU. Map it so the changes are
    // flushed to the GPU side below. Clear recycled pool memory first so slots that are no longer
    // bound do not retain pointers from an earlier encoding.
    const size_t encodedLength = encoder.metalArgBufferEncoder.get().encodedLength;
    angle::Span<uint8_t> argumentBufferData =
        argumentBuffer.buffer()->mapNoSync(context, argumentBuffer.offset(), encodedLength);
    ANGLE_UNSAFE_TODO(memset(argumentBufferData.data(), 0, argumentBufferData.size()));
    [encoder.metalArgBufferEncoder setArgumentBuffer:argumentBuffer.buffer()->get()
                                              offset:argumentBuffer.offset()];

    constexpr gl::ShaderMap<MTLRenderStages> kShaderStageMap = {
        {gl::ShaderType::Vertex, MTLRenderStageVertex},
        {gl::ShaderType::Fragment, MTLRenderStageFragment},
    };

    for (uint32_t bufferIndex = 0; bufferIndex < blocks.size(); ++bufferIndex)
    {
        const gl::InterfaceBlock &block = blocks[bufferIndex];
        if (!block.activeShaders().test(shaderType))
        {
            continue;
        }
        const gl::OffsetBindingPointer<gl::Buffer> &bufferBinding =
            glState.getIndexedUniformBuffer(mExecutable->getUniformBlockBinding(bufferIndex));
        if (bufferBinding.get() == nullptr)
        {
            continue;
        }

        if (recordRenderStage)
        {
            mArgumentBufferRenderStageUsages[bufferIndex] |= kShaderStageMap[shaderType];
        }

        const uint32_t actualBufferIdx = shaderInfo.actualUBOBindings[bufferIndex];
        if (actualBufferIdx >= mtl::kMaxShaderBuffers)
        {
            continue;
        }

        const mtl::BufferRef mtlBuffer = mLegalizedOffsetedUniformBuffers[bufferIndex].buffer();
        const size_t offset            = mLegalizedOffsetedUniformBuffers[bufferIndex].offset();
        [encoder.metalArgBufferEncoder setBuffer:mtlBuffer->get()
                                          offset:offset
                                         atIndex:actualBufferIdx];
    }

    // Flush changes made by MTLArgumentEncoder to GPU.
    argumentBuffer.buffer()->unmapAndFlushSubset(context, argumentBuffer.offset(),
                                                 encoder.metalArgBufferEncoder.get().encodedLength);
    *argumentBufferOut = argumentBuffer;
    return angle::Result::Continue;
}

angle::Result ProgramExecutableMtl::updateXfbBuffers(ContextMtl *context,
                                                     mtl::RenderCommandEncoder *cmdEncoder,
                                                     const mtl::RenderPipelineDesc &pipelineDesc)
{
    const gl::State &glState                 = context->getState();
    gl::TransformFeedback *transformFeedback = glState.getCurrentTransformFeedback();

    if (pipelineDesc.rasterizationEnabled() || !glState.isTransformFeedbackActiveUnpaused() ||
        ANGLE_UNLIKELY(!transformFeedback))
    {
        // XFB output can only be used with rasterization disabled.
        return angle::Result::Continue;
    }

    size_t xfbBufferCount = glState.getProgramExecutable()->getTransformFeedbackBufferCount();

    ASSERT(xfbBufferCount > 0);
    ASSERT(mExecutable->getTransformFeedbackBufferMode() != GL_INTERLEAVED_ATTRIBS ||
           xfbBufferCount == 1);

    for (size_t bufferIndex = 0; bufferIndex < xfbBufferCount; ++bufferIndex)
    {
        uint32_t actualBufferIdx = mMslXfbOnlyVertexShaderInfo.actualXFBBindings[bufferIndex];

        if (actualBufferIdx >= mtl::kMaxShaderBuffers)
        {
            continue;
        }

        const gl::OffsetBindingPointer<gl::Buffer> &bufferBinding =
            transformFeedback->getIndexedBuffer(bufferIndex);
        gl::Buffer *buffer = bufferBinding.get();
        ASSERT((bufferBinding.getOffset() % 4) == 0);
        ASSERT(buffer != nullptr);

        BufferMtl *bufferMtl = mtl::GetImpl(buffer);

        // Use offset=0, actual offset will be set in Driver Uniform inside ContextMtl.
        cmdEncoder->setBufferForWrite(gl::ShaderType::Vertex, bufferMtl->getCurrentBuffer(), 0,
                                      actualBufferIdx);
    }

    return angle::Result::Continue;
}

template <typename T>
void ProgramExecutableMtl::setUniformImpl(GLint location,
                                          GLsizei count,
                                          const T *v,
                                          GLenum entryPointType)
{
    const std::vector<gl::VariableLocation> &uniformLocations = mExecutable->getUniformLocations();
    const gl::VariableLocation &locationInfo                  = uniformLocations[location];

    const std::vector<gl::LinkedUniform> &linkedUniforms = mExecutable->getUniforms();
    const gl::LinkedUniform &linkedUniform               = linkedUniforms[locationInfo.index];

    if (linkedUniform.isSampler())
    {
        // Sampler binding has changed.
        mSamplerBindingsDirty.set();
        return;
    }

    if (linkedUniform.getType() == entryPointType)
    {
        for (gl::ShaderType shaderType : gl::AllShaderTypes())
        {
            DefaultUniformBlockMtl &uniformBlock  = mDefaultUniformBlocks[shaderType];
            const sh::BlockMemberInfo &layoutInfo = uniformBlock.uniformLayout[location];

            // Assume an offset of -1 means the block is unused.
            if (layoutInfo.offset == -1)
            {
                continue;
            }

            const GLint componentCount    = (GLint)linkedUniform.getElementComponents();
            const GLint baseComponentSize = (GLint)mtl::GetMetalSizeForGLType(
                gl::VariableComponentType(linkedUniform.getType()));
            UpdateDefaultUniformBlockWithElementSize(count, locationInfo.arrayIndex, componentCount,
                                                     v, baseComponentSize, layoutInfo,
                                                     &uniformBlock.uniformData);
            mDefaultUniformBlocksDirty.set(shaderType);
        }
    }
    else
    {
        for (gl::ShaderType shaderType : gl::AllShaderTypes())
        {
            DefaultUniformBlockMtl &uniformBlock  = mDefaultUniformBlocks[shaderType];
            const sh::BlockMemberInfo &layoutInfo = uniformBlock.uniformLayout[location];

            // Assume an offset of -1 means the block is unused.
            if (layoutInfo.offset == -1)
            {
                continue;
            }

            const GLint componentCount = linkedUniform.getElementComponents();

            ASSERT(linkedUniform.getType() == gl::VariableBoolVectorType(entryPointType));

            GLint initialArrayOffset =
                locationInfo.arrayIndex * layoutInfo.arrayStride + layoutInfo.offset;
            for (GLint i = 0; i < count; i++)
            {
                GLint elementOffset = i * layoutInfo.arrayStride + initialArrayOffset;
                bool *dest          = ANGLE_UNSAFE_TODO(
                    reinterpret_cast<bool *>(uniformBlock.uniformData.data() + elementOffset));
                const T *source = ANGLE_UNSAFE_TODO(v + i * componentCount);

                for (int c = 0; c < componentCount; c++)
                {
                    ANGLE_UNSAFE_TODO(dest[c] =
                                          (source[c] == static_cast<T>(0)) ? GL_FALSE : GL_TRUE);
                }
            }

            mDefaultUniformBlocksDirty.set(shaderType);
        }
    }
}

template <typename T>
void ProgramExecutableMtl::getUniformImpl(GLint location, T *v, GLenum entryPointType) const
{
    const gl::VariableLocation &locationInfo = mExecutable->getUniformLocations()[location];
    const gl::LinkedUniform &linkedUniform   = mExecutable->getUniforms()[locationInfo.index];

    ASSERT(!linkedUniform.isSampler());

    const gl::ShaderType shaderType = linkedUniform.getFirstActiveShaderType();
    ASSERT(shaderType != gl::ShaderType::InvalidEnum);

    const DefaultUniformBlockMtl &uniformBlock = mDefaultUniformBlocks[shaderType];
    const sh::BlockMemberInfo &layoutInfo      = uniformBlock.uniformLayout[location];

    ASSERT(linkedUniform.getUniformTypeInfo().componentType == entryPointType ||
           linkedUniform.getUniformTypeInfo().componentType ==
               gl::VariableBoolVectorType(entryPointType));
    const GLint baseComponentSize =
        (GLint)mtl::GetMetalSizeForGLType(gl::VariableComponentType(linkedUniform.getType()));

    if (gl::IsMatrixType(linkedUniform.getType()))
    {
        const uint8_t *ptrToElement =
            ANGLE_UNSAFE_TODO(uniformBlock.uniformData.data() + layoutInfo.offset +
                              (locationInfo.arrayIndex * layoutInfo.arrayStride));
        mtl::GetMatrixUniformMetal(linkedUniform.getType(), v,
                                   reinterpret_cast<const T *>(ptrToElement), false);
    }
    // Decompress bool from one byte to four bytes because bool values in GLSL
    // are uint-sized: ES 3.0 Section 2.12.6.3 "Uniform Buffer Object Storage".
    else if (gl::VariableComponentType(linkedUniform.getType()) == GL_BOOL)
    {
        std::array<bool, 4> bVals = {0};
        ReadFromDefaultUniformBlockWithElementSize(
            linkedUniform.getElementComponents(), locationInfo.arrayIndex, bVals.data(),
            baseComponentSize, layoutInfo, &uniformBlock.uniformData);
        for (int bCol = 0; bCol < linkedUniform.getElementComponents(); ++bCol)
        {
            unsigned int data              = bVals[bCol];
            ANGLE_UNSAFE_TODO(*(v + bCol)) = static_cast<T>(data);
        }
    }
    else
    {

        assert(baseComponentSize == sizeof(T));
        ReadFromDefaultUniformBlockWithElementSize(linkedUniform.getElementComponents(),
                                                   locationInfo.arrayIndex, v, baseComponentSize,
                                                   layoutInfo, &uniformBlock.uniformData);
    }
}

void ProgramExecutableMtl::setUniform1fv(GLint location, GLsizei count, const GLfloat *v)
{
    setUniformImpl(location, count, v, GL_FLOAT);
}

void ProgramExecutableMtl::setUniform2fv(GLint location, GLsizei count, const GLfloat *v)
{
    setUniformImpl(location, count, v, GL_FLOAT_VEC2);
}

void ProgramExecutableMtl::setUniform3fv(GLint location, GLsizei count, const GLfloat *v)
{
    setUniformImpl(location, count, v, GL_FLOAT_VEC3);
}

void ProgramExecutableMtl::setUniform4fv(GLint location, GLsizei count, const GLfloat *v)
{
    setUniformImpl(location, count, v, GL_FLOAT_VEC4);
}

void ProgramExecutableMtl::setUniform1iv(GLint startLocation, GLsizei count, const GLint *v)
{
    setUniformImpl(startLocation, count, v, GL_INT);
}

void ProgramExecutableMtl::setUniform2iv(GLint location, GLsizei count, const GLint *v)
{
    setUniformImpl(location, count, v, GL_INT_VEC2);
}

void ProgramExecutableMtl::setUniform3iv(GLint location, GLsizei count, const GLint *v)
{
    setUniformImpl(location, count, v, GL_INT_VEC3);
}

void ProgramExecutableMtl::setUniform4iv(GLint location, GLsizei count, const GLint *v)
{
    setUniformImpl(location, count, v, GL_INT_VEC4);
}

void ProgramExecutableMtl::setUniform1uiv(GLint location, GLsizei count, const GLuint *v)
{
    setUniformImpl(location, count, v, GL_UNSIGNED_INT);
}

void ProgramExecutableMtl::setUniform2uiv(GLint location, GLsizei count, const GLuint *v)
{
    setUniformImpl(location, count, v, GL_UNSIGNED_INT_VEC2);
}

void ProgramExecutableMtl::setUniform3uiv(GLint location, GLsizei count, const GLuint *v)
{
    setUniformImpl(location, count, v, GL_UNSIGNED_INT_VEC3);
}

void ProgramExecutableMtl::setUniform4uiv(GLint location, GLsizei count, const GLuint *v)
{
    setUniformImpl(location, count, v, GL_UNSIGNED_INT_VEC4);
}

template <int cols, int rows>
void ProgramExecutableMtl::setUniformMatrixfv(GLint location,
                                              GLsizei count,
                                              GLboolean transpose,
                                              const GLfloat *value)
{
    const gl::VariableLocation &locationInfo = mExecutable->getUniformLocations()[location];
    const gl::LinkedUniform &linkedUniform   = mExecutable->getUniforms()[locationInfo.index];

    for (gl::ShaderType shaderType : gl::AllShaderTypes())
    {
        DefaultUniformBlockMtl &uniformBlock  = mDefaultUniformBlocks[shaderType];
        const sh::BlockMemberInfo &layoutInfo = uniformBlock.uniformLayout[location];

        // Assume an offset of -1 means the block is unused.
        if (layoutInfo.offset == -1)
        {
            continue;
        }

        ANGLE_UNSAFE_TODO(mtl::SetFloatUniformMatrixMetal<cols, rows>::Run(
            locationInfo.arrayIndex, linkedUniform.getBasicTypeElementCount(), count, transpose,
            value, uniformBlock.uniformData.data() + layoutInfo.offset));

        mDefaultUniformBlocksDirty.set(shaderType);
    }
}

void ProgramExecutableMtl::setUniformMatrix2fv(GLint location,
                                               GLsizei count,
                                               GLboolean transpose,
                                               const GLfloat *value)
{
    setUniformMatrixfv<2, 2>(location, count, transpose, value);
}

void ProgramExecutableMtl::setUniformMatrix3fv(GLint location,
                                               GLsizei count,
                                               GLboolean transpose,
                                               const GLfloat *value)
{
    setUniformMatrixfv<3, 3>(location, count, transpose, value);
}

void ProgramExecutableMtl::setUniformMatrix4fv(GLint location,
                                               GLsizei count,
                                               GLboolean transpose,
                                               const GLfloat *value)
{
    setUniformMatrixfv<4, 4>(location, count, transpose, value);
}

void ProgramExecutableMtl::setUniformMatrix2x3fv(GLint location,
                                                 GLsizei count,
                                                 GLboolean transpose,
                                                 const GLfloat *value)
{
    setUniformMatrixfv<2, 3>(location, count, transpose, value);
}

void ProgramExecutableMtl::setUniformMatrix3x2fv(GLint location,
                                                 GLsizei count,
                                                 GLboolean transpose,
                                                 const GLfloat *value)
{
    setUniformMatrixfv<3, 2>(location, count, transpose, value);
}

void ProgramExecutableMtl::setUniformMatrix2x4fv(GLint location,
                                                 GLsizei count,
                                                 GLboolean transpose,
                                                 const GLfloat *value)
{
    setUniformMatrixfv<2, 4>(location, count, transpose, value);
}

void ProgramExecutableMtl::setUniformMatrix4x2fv(GLint location,
                                                 GLsizei count,
                                                 GLboolean transpose,
                                                 const GLfloat *value)
{
    setUniformMatrixfv<4, 2>(location, count, transpose, value);
}

void ProgramExecutableMtl::setUniformMatrix3x4fv(GLint location,
                                                 GLsizei count,
                                                 GLboolean transpose,
                                                 const GLfloat *value)
{
    setUniformMatrixfv<3, 4>(location, count, transpose, value);
}

void ProgramExecutableMtl::setUniformMatrix4x3fv(GLint location,
                                                 GLsizei count,
                                                 GLboolean transpose,
                                                 const GLfloat *value)
{
    setUniformMatrixfv<4, 3>(location, count, transpose, value);
}

void ProgramExecutableMtl::getUniformfv(const gl::Context *context,
                                        GLint location,
                                        GLfloat *params) const
{
    getUniformImpl(location, params, GL_FLOAT);
}

void ProgramExecutableMtl::getUniformiv(const gl::Context *context,
                                        GLint location,
                                        GLint *params) const
{
    getUniformImpl(location, params, GL_INT);
}

void ProgramExecutableMtl::getUniformuiv(const gl::Context *context,
                                         GLint location,
                                         GLuint *params) const
{
    getUniformImpl(location, params, GL_UNSIGNED_INT);
}
}  // namespace rx
