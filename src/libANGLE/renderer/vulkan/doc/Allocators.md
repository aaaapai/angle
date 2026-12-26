# Allocators

Allocator helpers are used in the command buffer objects as a means to allocate memory for the
latter. Two implementations are available: a dedicated pool allocator per command buffer helper and
a shared ring buffer allocator.

### Common interface

In `AllocatorHelperPool.h`, the helper classes related to the selected allocator type are aliased
as the following:

* `SecondaryCommandMemoryAllocator`

  * This is the main allocator object used in the allocator helper class. It is used as a type
	for some of the allocator helper's public functions.

* `SecondaryCommandBlockPool`

  * This allocator is used in `SecondaryCommandBuffer`.

* `SecondaryCommandBlockAllocator`

  * This allocator is defined in `CommandBufferHelperCommon`, and by extension, is used in its
	derived helper classes for render pass and outside render pass command buffer helpers.

### Dedicated pool allocator helpers

_Files: `AllocatorHelperPool.cpp` and `AllocatorHelperPool.h`_

- `SecondaryCommandMemoryAllocator` -> `DedicatedCommandMemoryAllocator` -> `angle::PoolAllocator`

- `SecondaryCommandBlockPool` -> `DedicatedCommandBlockPool`

- `SecondaryCommandBlockAllocator` -> `DedicatedCommandBlockAllocator`

### Shared ring buffer allocator helpers

_Files: `SharedRingBufferAllocator.cpp`, `SharedRingBufferAllocator.h`, and
`AllocatorHelperPool.cpp` / `AllocatorHelperPool.h`_

- `SecondaryCommandMemoryAllocator` -> `SharedRingBufferCommandMemoryAllocator` ->
  `angle::SharedRingBufferAllocator::Handle`

- `SecondaryCommandBlockPool` -> `SharedRingBufferCommandBlockPool`

- `SecondaryCommandBlockAllocator` -> `SharedRingBufferCommandBlockAllocator`

The shared ring buffer is owned by the Vulkan renderer and used by all command buffer helpers in
that renderer. Each helper gets a `Handle` that records its ring allocations and releases all of
them when the helper is reset. If the ring is temporarily full, the handle falls back to a private
pool allocator, so command recording does not fail. This path is enabled by the
`angle_enable_vulkan_shared_ring_buffer_cmd_alloc` GN arg / CMake property and the
`ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC` define.
