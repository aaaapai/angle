//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// AllocatorHelperPool_unittest:
//   Tests of the Vulkan command memory allocator helpers.
//

#include "libANGLE/renderer/vulkan/AllocatorHelperPool.h"

#include <cstdint>
#include <cstring>

#include "common/unsafe_buffers.h"
#include "gtest/gtest.h"

namespace rx
{
namespace vk
{
namespace
{
constexpr size_t kLargeAllocationSize = 32 * 1024;
}

TEST(AllocatorHelperPoolTest, DedicatedAllocatorHandlesLargeAllocation)
{
    CommandMemoryAllocator allocator;
    allocator.initialize(nullptr);

    uint8_t *memory = allocator.fastAllocate(kLargeAllocationSize);
    ASSERT_NE(memory, nullptr);
    ANGLE_UNSAFE_TODO(memset(memory, 0x5a, kLargeAllocationSize));

    allocator.reset();
}

#if ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC
TEST(AllocatorHelperPoolTest, SharedAllocatorFallsBackForLargeAllocation)
{
    constexpr size_t kTestBlockSize = 64;
    angle::SharedRingBufferAllocator sharedAllocator(kTestBlockSize, 1);
    CommandMemoryAllocator allocator;
    allocator.initialize(&sharedAllocator);

    ASSERT_NE(allocator.fastAllocate(kTestBlockSize), nullptr);
    EXPECT_EQ(sharedAllocator.getUsedBlockCount(), 1u);

    uint8_t *memory = allocator.fastAllocate(kLargeAllocationSize);
    ASSERT_NE(memory, nullptr);
    EXPECT_EQ(sharedAllocator.getUsedBlockCount(), 1u);
    ANGLE_UNSAFE_TODO(memset(memory, 0x5a, kLargeAllocationSize));

    allocator.reset();
    EXPECT_EQ(sharedAllocator.getUsedBlockCount(), 0u);
}

TEST(AllocatorHelperPoolTest, ReinitializeWithDedicatedAllocator)
{
    constexpr size_t kTestBlockSize = 64;
    angle::SharedRingBufferAllocator sharedAllocator(kTestBlockSize, 1);
    CommandMemoryAllocator allocator;
    allocator.initialize(&sharedAllocator);

    ASSERT_NE(allocator.fastAllocate(kTestBlockSize), nullptr);
    EXPECT_EQ(sharedAllocator.getUsedBlockCount(), 1u);

    allocator.initialize(nullptr);
    EXPECT_EQ(sharedAllocator.getUsedBlockCount(), 0u);

    uint8_t *memory = allocator.fastAllocate(kLargeAllocationSize);
    ASSERT_NE(memory, nullptr);
    ANGLE_UNSAFE_TODO(memset(memory, 0x5a, kLargeAllocationSize));
    allocator.reset();
}
#endif  // ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC

}  // namespace vk
}  // namespace rx
