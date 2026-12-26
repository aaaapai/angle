//
// Copyright 2023 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// SecondaryCommandPool:
//    A class for allocating Command Buffers for VulkanSecondaryCommandBuffer.
//

#include "libANGLE/renderer/vulkan/SecondaryCommandPool.h"

#include "common/debug.h"
#include "libANGLE/renderer/vulkan/vk_renderer.h"
#include "libANGLE/renderer/vulkan/vk_utils.h"

namespace rx
{
namespace vk
{

SecondaryCommandPool::SecondaryCommandPool() : mCollectedBuffers(kFixedQueueLimit)
{
    mRecycledBuffers.reserve(kMaxRecycledBuffers);
}

SecondaryCommandPool::~SecondaryCommandPool()
{
    ASSERT(mCollectedBuffers.empty());
    ASSERT(mCollectedBuffersOverflow.empty());
    ASSERT(mRecycledBuffers.empty());
    ASSERT(mBuffersToFree.empty());
}

angle::Result SecondaryCommandPool::init(ErrorContext *context,
                                         uint32_t queueFamilyIndex,
                                         ProtectionType protectionType)
{
    VkCommandPoolCreateInfo poolInfo = {};
    poolInfo.sType                   = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags                   = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    poolInfo.queueFamilyIndex        = queueFamilyIndex;

    const bool canRecycle =
        context->getFeatures().useResetCommandBufferBitForSecondaryPools.enabled;
    if (canRecycle)
    {
        poolInfo.flags |= VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    }
    ASSERT(protectionType == ProtectionType::Unprotected ||
           protectionType == ProtectionType::Protected);
    if (protectionType == ProtectionType::Protected)
    {
        poolInfo.flags |= VK_COMMAND_POOL_CREATE_PROTECTED_BIT;
    }
    ANGLE_VK_TRY(context, mCommandPool.init(context->getDevice(), poolInfo));
    mCanRecycle = canRecycle;
    return angle::Result::Continue;
}

void SecondaryCommandPool::destroy(VkDevice device)
{
    // Command buffers will be destroyed with the Pool. Avoid possible slowdown during cleanup.
    mCollectedBuffers.clear();
    mCollectedBuffersOverflow.clear();
    mRecycledBuffers.clear();
    mBuffersToFree.clear();
    mHasOverflow.store(false, std::memory_order_relaxed);
    mCanRecycle = false;
    mCommandPool.destroy(device);
}

angle::Result SecondaryCommandPool::allocate(ErrorContext *context,
                                             VulkanSecondaryCommandBuffer *buffer)
{
    ASSERT(valid());
    ASSERT(!buffer->valid());

    VkDevice device = context->getDevice();

    recycleCollectedBuffers(device);

    if (!mRecycledBuffers.empty())
    {
        VkCommandBuffer commandBuffer = mRecycledBuffers.back();
        mRecycledBuffers.pop_back();

        angle::Result result = buffer->reinitialize(context, commandBuffer);
        if (ANGLE_UNLIKELY(result != angle::Result::Continue))
        {
            mCommandPool.freeCommandBuffers(device, 1, &commandBuffer);
        }
        return result;
    }

    VkCommandBufferAllocateInfo allocInfo = {};
    allocInfo.sType                       = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.level                       = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    allocInfo.commandBufferCount          = 1;
    allocInfo.commandPool                 = mCommandPool.getHandle();

    ANGLE_VK_TRY(context, buffer->init(device, allocInfo));

    return angle::Result::Continue;
}

void SecondaryCommandPool::collect(VulkanSecondaryCommandBuffer *buffer)
{
    ASSERT(valid());
    ASSERT(buffer->valid());

    VkCommandBuffer bufferHandle = buffer->releaseHandle();

    if (!mCollectedBuffers.full())
    {
        mCollectedBuffers.push(bufferHandle);
    }
    else
    {
        std::lock_guard<angle::SimpleMutex> lock(mOverflowMutex);
        mCollectedBuffersOverflow.emplace_back(bufferHandle);
        mHasOverflow.store(true, std::memory_order_relaxed);
    }
}

void SecondaryCommandPool::recycleCollectedBuffers(VkDevice device)
{
    ANGLE_TRACE_EVENT0("gpu.angle", "SecondaryCommandPool::recycleCollectedBuffers");

    mBuffersToFree.clear();

    auto handleCollectedBuffer = [this](VkCommandBuffer bufferHandle) {
        if (mCanRecycle && mRecycledBuffers.size() < kMaxRecycledBuffers)
        {
            mRecycledBuffers.emplace_back(bufferHandle);
        }
        else
        {
            mBuffersToFree.emplace_back(bufferHandle);
        }
    };

    while (!mCollectedBuffers.empty())
    {
        handleCollectedBuffer(mCollectedBuffers.front());
        mCollectedBuffers.pop();
    }

    if (ANGLE_UNLIKELY(mHasOverflow.load(std::memory_order_relaxed)))
    {
        std::vector<VkCommandBuffer> overflowBuffers;
        {
            std::lock_guard<angle::SimpleMutex> lock(mOverflowMutex);
            overflowBuffers = std::move(mCollectedBuffersOverflow);
            mHasOverflow.store(false, std::memory_order_relaxed);
        }
        for (VkCommandBuffer bufferHandle : overflowBuffers)
        {
            handleCollectedBuffer(bufferHandle);
        }
    }

    if (!mBuffersToFree.empty())
    {
        mCommandPool.freeCommandBuffers(device, static_cast<uint32_t>(mBuffersToFree.size()),
                                        mBuffersToFree.data());
        mBuffersToFree.clear();
    }
}

}  // namespace vk
}  // namespace rx
