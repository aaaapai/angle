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

#include "common/system_utils.h"

namespace rx
{
namespace vk
{
#if defined(ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC)
namespace
{
constexpr char kSharedRingBufferEnvVarName[] = "ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC";
constexpr char kSharedRingBufferAndroidPropertyName[] =
    "debug.angle.enable_vulkan_shared_ring_buffer_cmd_alloc";

// Runtime opt-in: only explicit truthy values enable the shared ring allocator.
bool IsSharedRingBufferAllocatorEnabled()
{
    const std::string value = angle::GetEnvironmentVarOrAndroidProperty(
        kSharedRingBufferEnvVarName, kSharedRingBufferAndroidPropertyName);
    return value == "1" || value == "true" || value == "on";
}
}  // namespace
#endif  // defined(ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC)

void CommandMemoryAllocator::initialize(angle::SharedRingBufferAllocator *sharedAllocator)
{
#if defined(ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC)
    mUseSharedAllocator = sharedAllocator != nullptr;
    if (mUseSharedAllocator)
    {
        mSharedAllocator.initialize(sharedAllocator);
    }
#else
    (void)sharedAllocator;
#endif
}

void CommandMemoryAllocator::reset()
{
#if defined(ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC)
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
#if defined(ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC)
    if (mUseSharedAllocator)
    {
        return mSharedAllocator.fastAllocate(numBytes);
    }
#endif
    return mDedicatedAllocator.fastAllocate(numBytes);
}

void CommandBlockAllocator::initialize(angle::SharedRingBufferAllocator *sharedAllocator)
{
#if defined(ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC)
    mAllocator.initialize(IsSharedRingBufferAllocatorEnabled() ? sharedAllocator : nullptr);
#else
    mAllocator.initialize(sharedAllocator);
#endif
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
