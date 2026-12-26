//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// SharedRingBufferAllocator:
//    A fixed-size ring buffer shared by independent allocation streams. Each stream allocates
//    variable-sized blocks and releases all of them at once through reset(). Allocations are
//    rounded up to whole blocks so the ring can be scanned with a small occupancy map.
//

#ifndef COMMON_SHAREDRINGBUFFERALLOCATOR_H_
#define COMMON_SHAREDRINGBUFFERALLOCATOR_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "common/PoolAlloc.h"
#include "common/angleutils.h"

namespace angle
{
class SharedRingBufferAllocator final : angle::NonCopyable
{
  private:
    struct State;

  public:
    // A contiguous range of blocks in the ring. The range never wraps around the end of the
    // backing buffer so the returned pointer is always contiguous.
    struct BlockRange
    {
        uint32_t firstBlock = 0;
        uint32_t blockCount = 0;
    };

    // Independent allocation stream. A Handle is used by one thread at a time and releases its
    // ring allocations when reset() is called. If the shared ring is full, allocations fall back
    // to a private pool so recording can continue without failing.
    class Handle final : angle::NonCopyable
    {
      public:
        Handle() = default;
        ~Handle();

        // The allocator and its Handles share ownership of the backing state, so destroying the
        // allocator while a Handle is still alive is safe. Re-initializing an existing Handle
        // releases its previous allocations first.
        void initialize(SharedRingBufferAllocator *sharedAllocator);
        void reset();

        uint8_t *fastAllocate(size_t numBytes);

        bool valid() const { return mState != nullptr; }

      private:
        static constexpr int kOverflowPoolPageSize = 16 * 1024;

        std::shared_ptr<State> mState;
        std::vector<BlockRange> mBlockRanges;
        PoolAllocator mOverflowAllocator{kOverflowPoolPageSize, 1};
    };

    // The default backing storage is 64 * 1360 bytes (~85 KiB) per renderer.
    static constexpr size_t kDefaultBlockSize  = 1360;
    static constexpr size_t kDefaultBlockCount = 64;

    explicit SharedRingBufferAllocator(size_t blockSize  = kDefaultBlockSize,
                                       size_t blockCount = kDefaultBlockCount);
    ~SharedRingBufferAllocator();

    // Allocates a contiguous run of blocks. Returns nullptr if the request cannot fit in the
    // ring; |rangeOut| is only written on success.
    uint8_t *tryAllocate(size_t numBytes, BlockRange *rangeOut);

    // Releases the given block ranges. All ranges must come from tryAllocate() on this instance.
    void freeBlocks(const BlockRange *ranges, size_t rangeCount);

    // Frees the backing storage. All handles must have been reset before this is called.
    void release();

    size_t getBlockSize() const;
    size_t getBlockCount() const;
    size_t getCapacity() const;

    // Returns the number of blocks currently allocated from the ring. Intended for diagnostics
    // and tests; internal allocations are protected by the ring mutex.
    size_t getUsedBlockCount();

  private:
    std::shared_ptr<State> mState;
};
}  // namespace angle

#endif  // COMMON_SHAREDRINGBUFFERALLOCATOR_H_
