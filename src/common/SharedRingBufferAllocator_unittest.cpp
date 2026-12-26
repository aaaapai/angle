//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// SharedRingBufferAllocator_unittest:
//   Tests of the SharedRingBufferAllocator class.
//

#include "common/SharedRingBufferAllocator.h"

#include <cstdint>
#include <cstring>
#include <memory>

#include "common/unsafe_buffers.h"
#include "gtest/gtest.h"

namespace angle
{
namespace
{
constexpr size_t kTestBlockSize  = 64;
constexpr size_t kTestBlockCount = 4;
}  // namespace

TEST(SharedRingBufferAllocatorTest, AllocateAndReset)
{
    SharedRingBufferAllocator allocator(kTestBlockSize, kTestBlockCount);
    SharedRingBufferAllocator::Handle handle;
    handle.initialize(&allocator);

    uint8_t *memory = handle.fastAllocate(kTestBlockSize);
    ASSERT_NE(memory, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(memory) % alignof(std::max_align_t), 0u);
    EXPECT_EQ(allocator.getUsedBlockCount(), 1u);

    handle.reset();
    EXPECT_EQ(allocator.getUsedBlockCount(), 0u);
}

TEST(SharedRingBufferAllocatorTest, HandleDestructorReleasesBlocks)
{
    SharedRingBufferAllocator allocator(kTestBlockSize, kTestBlockCount);
    {
        SharedRingBufferAllocator::Handle handle;
        handle.initialize(&allocator);
        ASSERT_NE(handle.fastAllocate(kTestBlockSize * 2), nullptr);
        EXPECT_EQ(allocator.getUsedBlockCount(), 2u);
    }
    EXPECT_EQ(allocator.getUsedBlockCount(), 0u);
}

TEST(SharedRingBufferAllocatorTest, HandlesReleaseIndependently)
{
    SharedRingBufferAllocator allocator(kTestBlockSize, kTestBlockCount);
    SharedRingBufferAllocator::Handle first;
    SharedRingBufferAllocator::Handle second;
    first.initialize(&allocator);
    second.initialize(&allocator);

    uint8_t *firstBlock  = first.fastAllocate(kTestBlockSize);
    uint8_t *secondBlock = second.fastAllocate(kTestBlockSize * 2);
    uint8_t *thirdBlock  = first.fastAllocate(kTestBlockSize);
    ASSERT_NE(firstBlock, nullptr);
    ASSERT_NE(secondBlock, nullptr);
    ASSERT_NE(thirdBlock, nullptr);
    EXPECT_EQ(allocator.getUsedBlockCount(), kTestBlockCount);

    first.reset();
    EXPECT_EQ(allocator.getUsedBlockCount(), 2u);

    // The ring wraps around and reuses the freed block at the start of the buffer.
    uint8_t *reusedBlock = second.fastAllocate(kTestBlockSize);
    ASSERT_NE(reusedBlock, nullptr);
    EXPECT_EQ(reusedBlock, firstBlock);
    EXPECT_EQ(allocator.getUsedBlockCount(), 3u);

    second.reset();
    EXPECT_EQ(allocator.getUsedBlockCount(), 0u);
}

TEST(SharedRingBufferAllocatorTest, MultiBlockAllocationDoesNotWrap)
{
    SharedRingBufferAllocator allocator(kTestBlockSize, kTestBlockCount);
    SharedRingBufferAllocator::Handle first;
    SharedRingBufferAllocator::Handle second;
    SharedRingBufferAllocator::Handle third;
    SharedRingBufferAllocator::Handle fourth;
    first.initialize(&allocator);
    second.initialize(&allocator);
    third.initialize(&allocator);
    fourth.initialize(&allocator);

    // Leave blocks 0 and 3 free. A two-block allocation must not return a range that wraps
    // around the end of the ring, so it has to use the fallback pool.
    ASSERT_NE(first.fastAllocate(kTestBlockSize), nullptr);
    ASSERT_NE(second.fastAllocate(kTestBlockSize * 2), nullptr);
    ASSERT_NE(third.fastAllocate(kTestBlockSize), nullptr);
    first.reset();
    third.reset();
    EXPECT_EQ(allocator.getUsedBlockCount(), 2u);

    uint8_t *overflow = fourth.fastAllocate(kTestBlockSize * 2);
    ASSERT_NE(overflow, nullptr);
    EXPECT_EQ(allocator.getUsedBlockCount(), 2u);

    fourth.reset();
    EXPECT_EQ(allocator.getUsedBlockCount(), 2u);
    second.reset();
    EXPECT_EQ(allocator.getUsedBlockCount(), 0u);
}

TEST(SharedRingBufferAllocatorTest, FullRingFallsBackAndRecovers)
{
    SharedRingBufferAllocator allocator(kTestBlockSize, 2);
    SharedRingBufferAllocator::Handle handle;
    handle.initialize(&allocator);

    ASSERT_NE(handle.fastAllocate(kTestBlockSize * 2), nullptr);
    EXPECT_EQ(allocator.getUsedBlockCount(), 2u);

    uint8_t *overflow = handle.fastAllocate(kTestBlockSize);
    ASSERT_NE(overflow, nullptr);
    EXPECT_EQ(allocator.getUsedBlockCount(), 2u);

    handle.reset();
    EXPECT_EQ(allocator.getUsedBlockCount(), 0u);

    uint8_t *recovered = handle.fastAllocate(kTestBlockSize);
    ASSERT_NE(recovered, nullptr);
    EXPECT_EQ(allocator.getUsedBlockCount(), 1u);
    handle.reset();
}

TEST(SharedRingBufferAllocatorTest, LargeOverflowAllocation)
{
    SharedRingBufferAllocator allocator(kTestBlockSize, 1);
    SharedRingBufferAllocator::Handle handle;
    handle.initialize(&allocator);

    ASSERT_NE(handle.fastAllocate(kTestBlockSize), nullptr);
    EXPECT_EQ(allocator.getUsedBlockCount(), 1u);

    // The ring is full, so this request uses the private overflow allocator. It is larger than
    // one overflow page and must not be truncated to a single page.
    constexpr size_t kLargeSize = 32 * 1024;
    uint8_t *large = handle.fastAllocate(kLargeSize);
    ASSERT_NE(large, nullptr);
    EXPECT_EQ(allocator.getUsedBlockCount(), 1u);
    ANGLE_UNSAFE_TODO(memset(large, 0x5a, kLargeSize));

    handle.reset();
    EXPECT_EQ(allocator.getUsedBlockCount(), 0u);
}

TEST(SharedRingBufferAllocatorTest, HandleOutlivesAllocator)
{
    auto allocator = std::make_unique<SharedRingBufferAllocator>(kTestBlockSize, kTestBlockCount);
    SharedRingBufferAllocator::Handle handle;
    handle.initialize(allocator.get());

    uint8_t *memory = handle.fastAllocate(kTestBlockSize);
    ASSERT_NE(memory, nullptr);
    memory[0] = 0x5a;

    allocator.reset();
    EXPECT_EQ(memory[0], 0x5a);

    handle.reset();
}

TEST(SharedRingBufferAllocatorTest, ReinitializeHandleReleasesPreviousAllocations)
{
    SharedRingBufferAllocator firstAllocator(kTestBlockSize, kTestBlockCount);
    SharedRingBufferAllocator secondAllocator(kTestBlockSize, kTestBlockCount);
    SharedRingBufferAllocator::Handle handle;
    handle.initialize(&firstAllocator);

    ASSERT_NE(handle.fastAllocate(kTestBlockSize), nullptr);
    EXPECT_EQ(firstAllocator.getUsedBlockCount(), 1u);

    handle.initialize(&secondAllocator);
    EXPECT_EQ(firstAllocator.getUsedBlockCount(), 0u);

    ASSERT_NE(handle.fastAllocate(kTestBlockSize), nullptr);
    EXPECT_EQ(secondAllocator.getUsedBlockCount(), 1u);

    handle.reset();
    EXPECT_EQ(secondAllocator.getUsedBlockCount(), 0u);
}

TEST(SharedRingBufferAllocatorTest, ReleaseAndReuseStorage)
{
    SharedRingBufferAllocator allocator(kTestBlockSize, kTestBlockCount);
    SharedRingBufferAllocator::Handle handle;
    handle.initialize(&allocator);
    ASSERT_NE(handle.fastAllocate(kTestBlockSize), nullptr);
    handle.reset();
    allocator.release();
    EXPECT_EQ(allocator.getUsedBlockCount(), 0u);

    SharedRingBufferAllocator::BlockRange range;
    uint8_t *memory = allocator.tryAllocate(kTestBlockSize, &range);
    ASSERT_NE(memory, nullptr);
    EXPECT_EQ(allocator.getUsedBlockCount(), 1u);
    allocator.freeBlocks(&range, 1);
    EXPECT_EQ(allocator.getUsedBlockCount(), 0u);
    allocator.release();
}
}  // namespace angle
