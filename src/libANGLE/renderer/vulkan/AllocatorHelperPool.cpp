//
// Copyright 2022 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// AllocatorHelperPool:
//    Implements the pool allocator helpers used in the command buffers.
//

#include "libANGLE/renderer/vulkan/AllocatorHelperPool.h"
#include "libANGLE/renderer/vulkan/SecondaryCommandBuffer.h"

namespace rx
{
namespace vk
{

void DedicatedCommandBlockAllocator::resetAllocator()
{
    mAllocator.reset();
}

void SharedRingBufferCommandBlockAllocator::initialize(
    angle::SharedRingBufferAllocator *sharedAllocator)
{
    mAllocator.initialize(sharedAllocator);
}

void SharedRingBufferCommandBlockAllocator::resetAllocator()
{
    mAllocator.reset();
}

template <typename AllocatorT>
void CommandBlockPool<AllocatorT>::reset(CommandBufferCommandTracker *commandBufferTracker)
{
    mCommandBuffer->clearCommands();
    mCurrentWritePointer   = nullptr;
    mCurrentBytesRemaining = 0;
    commandBufferTracker->reset();
}

// Initialize the SecondaryCommandBuffer by setting the allocator it will use
template <typename AllocatorT>
angle::Result CommandBlockPool<AllocatorT>::initialize(AllocatorT *allocator)
{
    ASSERT(allocator);
    ASSERT(mCommandBuffer->hasEmptyCommands());
    mAllocator = allocator;
    allocateNewBlock();
    // Set first command to Invalid to start
    reinterpret_cast<CommandHeaderIDType &>(*mCurrentWritePointer) = 0;

    return angle::Result::Continue;
}

template <typename AllocatorT>
bool CommandBlockPool<AllocatorT>::empty() const
{
    return mCommandBuffer->checkEmptyForPoolAlloc();
}

template <typename AllocatorT>
void CommandBlockPool<AllocatorT>::allocateNewBlock(size_t blockSize)
{
    ASSERT(mAllocator);
    mCurrentWritePointer   = mAllocator->fastAllocate(blockSize);
    mCurrentBytesRemaining = blockSize;
    mCommandBuffer->pushToCommands(mCurrentWritePointer);
}

template <typename AllocatorT>
void CommandBlockPool<AllocatorT>::getMemoryUsageStats(size_t *usedMemoryOut,
                                                       size_t *allocatedMemoryOut) const
{
    mCommandBuffer->getMemoryUsageStatsForPoolAlloc(kBlockSize, usedMemoryOut, allocatedMemoryOut);
}

template class CommandBlockPool<DedicatedCommandMemoryAllocator>;
template class CommandBlockPool<SharedRingBufferCommandMemoryAllocator>;

}  // namespace vk
}  // namespace rx
