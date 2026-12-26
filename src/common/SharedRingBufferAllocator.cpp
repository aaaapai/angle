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
#include <mutex>

#include "common/SimpleMutex.h"
#include "common/debug.h"

namespace angle
{
namespace
{
constexpr size_t kBlockAlignment = alignof(std::max_align_t);
}  // namespace

struct SharedRingBufferAllocator::State
{
    State(size_t blockSizeIn, size_t blockCountIn)
        : blockSize(blockSizeIn),
          blockCount(blockCountIn),
          capacity(blockSizeIn * blockCountIn)
    {}

    bool findFreeRange(size_t requestedBlockCount, uint32_t *firstBlockOut);
    uint8_t *tryAllocate(size_t numBytes, BlockRange *rangeOut);
    void freeBlocks(const BlockRange *ranges, size_t rangeCount);
    void release();
    size_t getUsedBlockCount();

    angle::SimpleMutex mutex;
    std::unique_ptr<uint8_t[]> buffer;
    std::vector<uint8_t> usedBlocks;
    const size_t blockSize;
    const size_t blockCount;
    const size_t capacity;
    size_t usedBlockCount = 0;
    uint32_t nextBlock    = 0;
};

SharedRingBufferAllocator::SharedRingBufferAllocator(size_t blockSize, size_t blockCount)
{
    ASSERT(blockSize > 0);
    ASSERT(blockCount > 0);
    ASSERT(blockCount <= std::numeric_limits<uint32_t>::max());

    const size_t alignedBlockSize =
        blockSize == 0 ? kBlockAlignment
                       : (blockSize + kBlockAlignment - 1) / kBlockAlignment * kBlockAlignment;
    ASSERT(blockCount <= std::numeric_limits<size_t>::max() / alignedBlockSize);
    mState = std::make_shared<State>(alignedBlockSize, blockCount);
}

SharedRingBufferAllocator::~SharedRingBufferAllocator() = default;

SharedRingBufferAllocator::Handle::~Handle()
{
    reset();
}

void SharedRingBufferAllocator::Handle::initialize(SharedRingBufferAllocator *sharedAllocator)
{
    ASSERT(sharedAllocator != nullptr);
    if (sharedAllocator == nullptr)
    {
        return;
    }
    reset();
    mState = sharedAllocator->mState;
}

void SharedRingBufferAllocator::Handle::reset()
{
    if (mState != nullptr && !mBlockRanges.empty())
    {
        mState->freeBlocks(mBlockRanges.data(), mBlockRanges.size());
    }
    mBlockRanges.clear();
    mOverflowAllocator.reset();
}

uint8_t *SharedRingBufferAllocator::Handle::fastAllocate(size_t numBytes)
{
    if (mState != nullptr)
    {
        BlockRange range;
        if (uint8_t *memory = mState->tryAllocate(numBytes, &range))
        {
            mBlockRanges.push_back(range);
            return memory;
        }
    }

    return mOverflowAllocator.fastAllocate(numBytes);
}

bool SharedRingBufferAllocator::State::findFreeRange(size_t requestedBlockCount,
                                                     uint32_t *firstBlockOut)
{
    if (requestedBlockCount > blockCount)
    {
        return false;
    }

    if (requestedBlockCount == 1u)
    {
        for (size_t offset = 0; offset < blockCount; ++offset)
        {
            const uint32_t block = static_cast<uint32_t>((nextBlock + offset) % blockCount);
            if (usedBlocks[block] == 0)
            {
                *firstBlockOut = block;
                return true;
            }
        }
        return false;
    }

    const uint32_t count = static_cast<uint32_t>(requestedBlockCount);
    for (size_t offset = 0; offset < blockCount; ++offset)
    {
        const uint32_t start = static_cast<uint32_t>((nextBlock + offset) % blockCount);
        if (static_cast<size_t>(start) + requestedBlockCount > blockCount)
        {
            // A multi-block allocation must stay contiguous, so don't wrap around the end.
            continue;
        }

        bool fits = true;
        for (uint32_t i = 0; i < count; ++i)
        {
            if (usedBlocks[start + i] != 0)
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

uint8_t *SharedRingBufferAllocator::State::tryAllocate(size_t numBytes, BlockRange *rangeOut)
{
    ASSERT(rangeOut != nullptr);

    if (numBytes == 0)
    {
        numBytes = 1;
    }
    if (numBytes > capacity)
    {
        return nullptr;
    }

    const size_t requestedBlockCount = (numBytes + blockSize - 1) / blockSize;

    std::lock_guard<angle::SimpleMutex> lock(mutex);

    if (!buffer)
    {
        buffer = std::unique_ptr<uint8_t[]>(new uint8_t[capacity]);
        usedBlocks.assign(blockCount, 0);
    }

    uint32_t firstBlock = 0;
    if (!findFreeRange(requestedBlockCount, &firstBlock))
    {
        return nullptr;
    }

    for (size_t i = 0; i < requestedBlockCount; ++i)
    {
        usedBlocks[firstBlock + i] = 1;
    }
    usedBlockCount += requestedBlockCount;
    nextBlock = static_cast<uint32_t>((firstBlock + requestedBlockCount) % blockCount);

    rangeOut->firstBlock = firstBlock;
    rangeOut->blockCount = static_cast<uint32_t>(requestedBlockCount);

    return buffer.get() + static_cast<size_t>(firstBlock) * blockSize;
}

void SharedRingBufferAllocator::State::freeBlocks(const BlockRange *ranges, size_t rangeCount)
{
    if (rangeCount == 0)
    {
        return;
    }

    std::lock_guard<angle::SimpleMutex> lock(mutex);

    for (size_t i = 0; i < rangeCount; ++i)
    {
        const BlockRange &range = ranges[i];
        ASSERT(range.blockCount > 0);
        ASSERT(range.firstBlock < blockCount);
        ASSERT(static_cast<size_t>(range.firstBlock) + range.blockCount <= blockCount);

        const uint32_t endBlock = range.firstBlock + range.blockCount;
        for (uint32_t block = range.firstBlock; block < endBlock; ++block)
        {
            ASSERT(usedBlocks[block] != 0);
            usedBlocks[block] = 0;
        }
        ASSERT(usedBlockCount >= range.blockCount);
        usedBlockCount -= range.blockCount;
    }
}

void SharedRingBufferAllocator::State::release()
{
    std::lock_guard<angle::SimpleMutex> lock(mutex);
    if (usedBlockCount != 0)
    {
        // All handles must be reset first. In release builds keep the existing storage intact
        // instead of clearing state that outstanding handles still reference.
        ASSERT(usedBlockCount == 0);
        return;
    }
    buffer.reset();
    usedBlocks.clear();
    nextBlock = 0;
}

size_t SharedRingBufferAllocator::State::getUsedBlockCount()
{
    std::lock_guard<angle::SimpleMutex> lock(mutex);
    return usedBlockCount;
}

uint8_t *SharedRingBufferAllocator::tryAllocate(size_t numBytes, BlockRange *rangeOut)
{
    return mState->tryAllocate(numBytes, rangeOut);
}

void SharedRingBufferAllocator::freeBlocks(const BlockRange *ranges, size_t rangeCount)
{
    mState->freeBlocks(ranges, rangeCount);
}

void SharedRingBufferAllocator::release()
{
    mState->release();
}

size_t SharedRingBufferAllocator::getBlockSize() const
{
    return mState->blockSize;
}

size_t SharedRingBufferAllocator::getBlockCount() const
{
    return mState->blockCount;
}

size_t SharedRingBufferAllocator::getCapacity() const
{
    return mState->capacity;
}

size_t SharedRingBufferAllocator::getUsedBlockCount()
{
    return mState->getUsedBlockCount();
}
}  // namespace angle
