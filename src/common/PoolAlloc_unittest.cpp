//
// Copyright 2019 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// PoolAlloc_unittest:
//   Tests of the PoolAlloc class
//

#include <cstring>

#include <gtest/gtest.h>
#include "common/unsafe_buffers.h"

#include "common/PoolAlloc.h"

namespace angle
{
// Verify the public interface of PoolAllocator class
TEST(PoolAllocatorTest, Interface)
{
    size_t numBytes               = 1024;
    constexpr uint32_t kTestValue = 0xbaadbeef;
    // Create a default pool allocator and allocate from it
    PoolAllocator poolAllocator;
    void *allocation = poolAllocator.allocate(numBytes);
    // Verify non-zero ptr returned
    EXPECT_NE(nullptr, allocation);
    // Write to allocation to check later
    uint32_t *writePtr = static_cast<uint32_t *>(allocation);
    *writePtr          = kTestValue;
    // Test other allocator creating a new allocation
    {
        PoolAllocator poolAllocator2;
        allocation = poolAllocator2.allocate(numBytes);
        EXPECT_NE(nullptr, allocation);
        // Make an allocation that spans multiple pages
        allocation = poolAllocator2.allocate(10 * 1024);
        // Free previous two allocations.
    }
    // Verify first allocation still has data
    EXPECT_EQ(kTestValue, *writePtr);
    // Make a bunch of allocations
    for (uint32_t i = 0; i < 1000; ++i)
    {
        numBytes   = (rand() % (1024 * 4)) + 1;
        allocation = poolAllocator.allocate(numBytes);
        EXPECT_NE(nullptr, allocation);
        // Write data into full allocation. In debug case if we
        //  overwrite any other allocation we get error.
        ANGLE_UNSAFE_TODO(memset(allocation, 0xb8, numBytes));
    }
}

TEST(PoolAllocatorTest, FastAllocateLarge)
{
    constexpr size_t kPageSize  = 16 * 1024;
    constexpr size_t kLargeSize = 3 * kPageSize;
    PoolAllocator poolAllocator(kPageSize, 1);

    uint8_t *small = poolAllocator.fastAllocate(1024);
    ASSERT_NE(small, nullptr);
    ANGLE_UNSAFE_TODO(memset(small, 0x11, 1024));

    uint8_t *large = poolAllocator.fastAllocate(kLargeSize);
    ASSERT_NE(large, nullptr);
    ANGLE_UNSAFE_TODO(memset(large, 0x22, kLargeSize));

    uint8_t *nearPage = poolAllocator.fastAllocate(kPageSize - 128);
    ASSERT_NE(nearPage, nullptr);
    ANGLE_UNSAFE_TODO(memset(nearPage, 0x44, kPageSize - 128));

    uint8_t *smallAfter = poolAllocator.fastAllocate(1024);
    ASSERT_NE(smallAfter, nullptr);
    ANGLE_UNSAFE_TODO(memset(smallAfter, 0x33, 1024));

    poolAllocator.reset();
}

#if !defined(ANGLE_POOL_ALLOC_GUARD_BLOCKS)
// Verify allocations are correctly aligned for different alignments
class PoolAllocatorAlignmentTest : public testing::TestWithParam<int>
{};

TEST_P(PoolAllocatorAlignmentTest, Alignment)
{
    int alignment = GetParam();
    // Create a pool allocator to allocate from
    PoolAllocator poolAllocator(4096, alignment);
    // Test a number of allocation sizes for each alignment
    for (uint32_t i = 0; i < 100; ++i)
    {
        // Vary the allocation size around 4k to hit some multi-page allocations
        const size_t numBytes = rand() % (1024 * 4) + 1;
        void *allocation      = poolAllocator.allocate(numBytes);
        // Verify alignment of allocation matches expected default
        EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(allocation) % alignment)
            << "Iteration " << i << " allocating " << numBytes;
    }
}

INSTANTIATE_TEST_SUITE_P(,
                         PoolAllocatorAlignmentTest,
                         testing::Values(2, 4, 8, 16, 32, 64, 128),
                         testing::PrintToStringParamName());
#endif
}  // namespace angle
