//
// Copyright 2022 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// AllocatorHelperPool:
//    Implements the pool allocators used in the command buffers.
//

#include "libANGLE/renderer/vulkan/AllocatorHelperPool.h"
#include "libANGLE/renderer/vulkan/SecondaryCommandBuffer.h"

namespace rx
{
namespace vk
{

void CommandMemoryAllocator::initialize(angle::SharedRingBufferAllocator *sharedAllocator)
{
#if ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC
    if (sharedAllocator != nullptr)
    {
        // Handle::initialize() also releases any allocations from a previous binding.
        mSharedAllocator.initialize(sharedAllocator);
        mUseSharedAllocator = true;
    }
    else
    {
        if (mUseSharedAllocator)
        {
            mSharedAllocator.reset();
        }
        mUseSharedAllocator = false;
    }
#else
    (void)sharedAllocator;
#endif
}

void CommandMemoryAllocator::reset()
{
#if ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC
    if (mUseSharedAllocator)
    {
        mSharedAllocator.reset();
        return;
    }
#endif
    mDedicatedAllocator.reset();
}

uint8_t *CommandMemoryAllocator::fastAllocate(size_t numBytes)
{
#if ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC
    if (mUseSharedAllocator)
    {
        return mSharedAllocator.fastAllocate(numBytes);
    }
#endif
    return mDedicatedAllocator.fastAllocate(numBytes);
}

void CommandBlockAllocator::initialize(angle::SharedRingBufferAllocator *sharedAllocator)
{
    mAllocator.initialize(sharedAllocator);
}

void CommandBlockAllocator::resetAllocator()
{
    mAllocator.reset();
}

void CommandBlockPool::reset(CommandBufferCommandTracker *commandBufferTracker)
{
    mCommandBuffer->clearCommands();
    mCurrentWritePointer   = nullptr;
    mCurrentBytesRemaining = 0;
    commandBufferTracker->reset();
}

// Initialize the SecondaryCommandBuffer by setting the allocator it will use
angle::Result CommandBlockPool::initialize(CommandMemoryAllocator *allocator)
{
    ASSERT(allocator);
    ASSERT(mCommandBuffer->hasEmptyCommands());
    mAllocator = allocator;
    allocateNewBlock();
    // Set first command to Invalid to start
    reinterpret_cast<CommandHeaderIDType &>(*mCurrentWritePointer) = 0;

    return angle::Result::Continue;
}

bool CommandBlockPool::empty() const
{
    return mCommandBuffer->checkEmptyForPoolAlloc();
}

void CommandBlockPool::allocateNewBlock(size_t blockSize)
{
    ASSERT(mAllocator);
    mCurrentWritePointer   = mAllocator->fastAllocate(blockSize);
    mCurrentBytesRemaining = blockSize;
    mCommandBuffer->pushToCommands(mCurrentWritePointer);
}

void CommandBlockPool::getMemoryUsageStats(size_t *usedMemoryOut, size_t *allocatedMemoryOut) const
{
    mCommandBuffer->getMemoryUsageStatsForPoolAlloc(kBlockSize, usedMemoryOut, allocatedMemoryOut);
}

}  // namespace vk
}  // namespace rx
