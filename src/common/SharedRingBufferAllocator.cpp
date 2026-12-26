//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// SharedRingBufferAllocator:
//    Implements a shared ring buffer allocator for command buffer memory.
//

#include "common/SharedRingBufferAllocator.h"

#include <limits>

namespace angle
{
namespace
{
constexpr size_t kBlockAlignment = alignof(std::max_align_t);
}  // namespace

SharedRingBufferAllocator::SharedRingBufferAllocator(size_t blockSize, size_t blockCount)
    : mBlockSize(blockSize == 0
                     ? kBlockAlignment
                     : (blockSize + kBlockAlignment - 1) / kBlockAlignment * kBlockAlignment),
      mBlockCount(blockCount),
      mCapacity(0)
{
    ASSERT(blockSize > 0);
    ASSERT(blockCount > 0);
    ASSERT(blockCount <= std::numeric_limits<uint32_t>::max());
    ASSERT(mBlockCount <= std::numeric_limits<size_t>::max() / mBlockSize);
    mCapacity = mBlockSize * mBlockCount;
}

SharedRingBufferAllocator::~SharedRingBufferAllocator()
{
    release();
}

SharedRingBufferAllocator::Handle::~Handle()
{
    reset();
}

void SharedRingBufferAllocator::Handle::initialize(SharedRingBufferAllocator *sharedAllocator)
{
    ASSERT(sharedAllocator != nullptr);
    ASSERT(mSharedAllocator == nullptr);
    ASSERT(mBlockRanges.empty());
    mSharedAllocator = sharedAllocator;
}

void SharedRingBufferAllocator::Handle::reset()
{
    if (mSharedAllocator != nullptr && !mBlockRanges.empty())
    {
        mSharedAllocator->freeBlocks(mBlockRanges.data(), mBlockRanges.size());
    }
    mBlockRanges.clear();
    mOverflowAllocator.reset();
}

uint8_t *SharedRingBufferAllocator::Handle::fastAllocate(size_t numBytes)
{
    if (mSharedAllocator != nullptr)
    {
        BlockRange range;
        if (uint8_t *memory = mSharedAllocator->tryAllocate(numBytes, &range))
        {
            mBlockRanges.push_back(range);
            return memory;
        }
    }

    return mOverflowAllocator.fastAllocate(numBytes);
}

bool SharedRingBufferAllocator::findFreeRange(size_t blockCount, uint32_t *firstBlockOut)
{
    if (blockCount > mBlockCount)
    {
        return false;
    }

    if (blockCount == 1u)
    {
        for (size_t offset = 0; offset < mBlockCount; ++offset)
        {
            const uint32_t block = static_cast<uint32_t>((mNextBlock + offset) % mBlockCount);
            if (mUsedBlocks[block] == 0)
            {
                *firstBlockOut = block;
                return true;
            }
        }
        return false;
    }

    const uint32_t count = static_cast<uint32_t>(blockCount);
    for (size_t offset = 0; offset < mBlockCount; ++offset)
    {
        const uint32_t start = static_cast<uint32_t>((mNextBlock + offset) % mBlockCount);
        if (static_cast<size_t>(start) + blockCount > mBlockCount)
        {
            // A multi-block allocation must stay contiguous, so don't wrap around the end.
            continue;
        }

        bool fits = true;
        for (uint32_t i = 0; i < count; ++i)
        {
            if (mUsedBlocks[start + i] != 0)
            {
                fits = false;
                break;
            }
        }

        if (fits)
        {
            *firstBlockOut = start;
            return true;
        }
    }

    return false;
}

uint8_t *SharedRingBufferAllocator::tryAllocate(size_t numBytes, BlockRange *rangeOut)
{
    ASSERT(rangeOut != nullptr);

    if (numBytes == 0)
    {
        numBytes = 1;
    }
    if (numBytes > mCapacity)
    {
        return nullptr;
    }

    const size_t blockCount = (numBytes + mBlockSize - 1) / mBlockSize;

    std::lock_guard<angle::SimpleMutex> lock(mMutex);

    if (!mBuffer)
    {
        mBuffer = std::unique_ptr<uint8_t[]>(new uint8_t[mCapacity]);
        mUsedBlocks.assign(mBlockCount, 0);
    }

    uint32_t firstBlock = 0;
    if (!findFreeRange(blockCount, &firstBlock))
    {
        return nullptr;
    }

    for (size_t i = 0; i < blockCount; ++i)
    {
        mUsedBlocks[firstBlock + i] = 1;
    }
    mUsedBlockCount += blockCount;
    mNextBlock = static_cast<uint32_t>((firstBlock + blockCount) % mBlockCount);

    rangeOut->firstBlock = firstBlock;
    rangeOut->blockCount = static_cast<uint32_t>(blockCount);

    return mBuffer.get() + static_cast<size_t>(firstBlock) * mBlockSize;
}

void SharedRingBufferAllocator::freeBlocks(const BlockRange *ranges, size_t rangeCount)
{
    if (rangeCount == 0)
    {
        return;
    }

    std::lock_guard<angle::SimpleMutex> lock(mMutex);

    for (size_t i = 0; i < rangeCount; ++i)
    {
        const BlockRange &range = ranges[i];
        ASSERT(range.blockCount > 0);
        ASSERT(range.firstBlock < mBlockCount);
        ASSERT(static_cast<size_t>(range.firstBlock) + range.blockCount <= mBlockCount);

        const uint32_t endBlock = range.firstBlock + range.blockCount;
        for (uint32_t block = range.firstBlock; block < endBlock; ++block)
        {
            ASSERT(mUsedBlocks[block] != 0);
            mUsedBlocks[block] = 0;
        }
        ASSERT(mUsedBlockCount >= range.blockCount);
        mUsedBlockCount -= range.blockCount;
    }
}

void SharedRingBufferAllocator::release()
{
    std::lock_guard<angle::SimpleMutex> lock(mMutex);
    if (mUsedBlockCount != 0)
    {
        // All handles must be reset first. In release builds keep the existing storage intact
        // instead of clearing state that outstanding handles still reference.
        ASSERT(mUsedBlockCount == 0);
        return;
    }
    mBuffer.reset();
    mUsedBlocks.clear();
    mNextBlock = 0;
}

size_t SharedRingBufferAllocator::getUsedBlockCount()
{
    std::lock_guard<angle::SimpleMutex> lock(mMutex);
    return mUsedBlockCount;
}
}  // namespace angle
