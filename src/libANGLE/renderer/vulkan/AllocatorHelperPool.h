//
// Copyright 2022 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// AllocatorHelperPool:
//    Manages the pool allocators used in the command buffers.
//

#ifndef LIBANGLE_RENDERER_VULKAN_ALLOCATORHELPERPOOL_H_
#define LIBANGLE_RENDERER_VULKAN_ALLOCATORHELPERPOOL_H_

#include "common/PoolAlloc.h"
#include "common/SharedRingBufferAllocator.h"
#include "common/unsafe_buffers.h"
#include "common/vulkan/vk_headers.h"
#include "libANGLE/renderer/vulkan/vk_command_buffer_utils.h"
#include "libANGLE/renderer/vulkan/vk_wrapper.h"

namespace rx
{
namespace vk
{
namespace priv
{
class SecondaryCommandBuffer;
}  // namespace priv

// Runtime-selectable command memory allocator used by SecondaryCommandBuffer.
class CommandMemoryAllocator final : angle::NonCopyable
{
  public:
    CommandMemoryAllocator() = default;

    // Passing nullptr selects the dedicated pool allocator instead of the shared ring buffer.
    void initialize(angle::SharedRingBufferAllocator *sharedAllocator);
    void reset();

    uint8_t *fastAllocate(size_t numBytes);

  private:
    static constexpr size_t kDefaultPoolAllocatorPageSize = 16 * 1024;

    angle::PoolAllocator mDedicatedAllocator{kDefaultPoolAllocatorPageSize, 1};
#if defined(ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC)
    angle::SharedRingBufferAllocator::Handle mSharedAllocator;
    bool mUseSharedAllocator = false;
#endif
};

// Used in CommandBufferHelperCommon. Selects the active command memory allocator when initialized.
class CommandBlockAllocator final : angle::NonCopyable
{
  public:
    CommandBlockAllocator() = default;

    // Selects the shared ring buffer or dedicated pool allocator based on the runtime switch.
    void initialize(angle::SharedRingBufferAllocator *sharedAllocator);
    void resetAllocator();

    CommandMemoryAllocator *getAllocator() { return &mAllocator; }

  private:
    CommandMemoryAllocator mAllocator;
};

// Used in SecondaryCommandBuffer.
class CommandBlockPool final
{
  public:
    CommandBlockPool()
        : mAllocator(nullptr),
          mCurrentWritePointer(nullptr),
          mCurrentBytesRemaining(0),
          mCommandBuffer(nullptr)
    {}

    static constexpr size_t kCommandHeaderSize = 4;
    using CommandHeaderIDType                  = uint16_t;
    // Make sure the size of command header ID type is less than total command header size.
    static_assert(sizeof(CommandHeaderIDType) < kCommandHeaderSize, "Check size of CommandHeader");
    // Pool Alloc uses 16kB pages w/ 16byte header = 16368bytes. To minimize waste
    //  using a 16368/12 = 1364. Also better perf than 1024 due to fewer block allocations
    static constexpr size_t kBlockSize = 1360;
    // Make sure block size is 8-byte aligned to avoid ASAN errors.
    static_assert((kBlockSize % 8) == 0, "Check kBlockSize alignment");

    void setCommandBuffer(priv::SecondaryCommandBuffer *commandBuffer)
    {
        mCommandBuffer = commandBuffer;
    }
    void resetCommandBuffer() { mCommandBuffer = nullptr; }

    void reset(CommandBufferCommandTracker *commandBufferTracker);

    // Initialize the SecondaryCommandBuffer by setting the allocator it will use
    angle::Result initialize(CommandMemoryAllocator *allocator);

    bool valid() const { return mAllocator != nullptr; }
    bool empty() const;

    void getMemoryUsageStats(size_t *usedMemoryOut, size_t *allocatedMemoryOut) const;

    void onNewVariableSizedCommand(const size_t requiredSize,
                                   const size_t allocationSize,
                                   uint8_t **headerOut)
    {
        if (mCurrentBytesRemaining < requiredSize)
        {
            // variable size command can potentially exceed default cmd allocation blockSize
            if (requiredSize <= kBlockSize)
            {
                allocateNewBlock();
            }
            else
            {
                // Make sure allocation is 4-byte aligned
                const size_t alignedSize = roundUpPow2<size_t>(requiredSize, 4);
                ASSERT((alignedSize % 4) == 0);
                allocateNewBlock(alignedSize);
            }
        }

        *headerOut = updateHeaderAndAllocatorParams(allocationSize);
    }

    void onNewCommand(const size_t requiredSize, const size_t allocationSize, uint8_t **headerOut)
    {
        if (mCurrentBytesRemaining < requiredSize)
        {
            ASSERT(requiredSize <= kBlockSize);
            allocateNewBlock();
        }

        *headerOut = updateHeaderAndAllocatorParams(allocationSize);
    }

  private:
    void allocateNewBlock(size_t blockSize = kBlockSize);

    uint8_t *updateHeaderAndAllocatorParams(size_t allocationSize)
    {
        mCurrentBytesRemaining -= allocationSize;
        uint8_t *headerPointer = mCurrentWritePointer;
        ANGLE_UNSAFE_TODO(mCurrentWritePointer += allocationSize);
        // Set next cmd header to Invalid (0) so cmd sequence will be terminated
        reinterpret_cast<CommandHeaderIDType &>(*mCurrentWritePointer) = 0;

        return headerPointer;
    }

    // Allocator backing this command stream.
    CommandMemoryAllocator *mAllocator;
    uint8_t *mCurrentWritePointer;
    size_t mCurrentBytesRemaining;

    // Points to the parent command buffer.
    priv::SecondaryCommandBuffer *mCommandBuffer;
};

using SecondaryCommandMemoryAllocator = CommandMemoryAllocator;
using SecondaryCommandBlockPool       = CommandBlockPool;
using SecondaryCommandBlockAllocator  = CommandBlockAllocator;

}  // namespace vk
}  // namespace rx

#endif  // LIBANGLE_RENDERER_VULKAN_ALLOCATORHELPERPOOL_H_
