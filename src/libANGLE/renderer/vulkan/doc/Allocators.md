# Allocators

Allocator helpers are used in the command buffer objects as a means to allocate memory for the
latter. Two memory backends are available: a dedicated pool allocator per command buffer helper and
a shared ring buffer allocator.

### Common interface

`CommandMemoryAllocator` is the runtime-selectable allocator used by `CommandBlockPool` (aliased as
`SecondaryCommandBlockPool`). `CommandBlockAllocator` (aliased as
`SecondaryCommandBlockAllocator`) owns one `CommandMemoryAllocator` per
`CommandBufferHelperCommon` and chooses the active memory backend when the helper is initialized.

### Dedicated pool allocator

When the shared ring buffer is disabled, each `CommandBufferHelperCommon` uses its own
`angle::PoolAllocator` (16 KiB pages), so there is no cross-helper synchronization on allocation.

### Shared ring buffer allocator

_Files: `SharedRingBufferAllocator.cpp`, `SharedRingBufferAllocator.h`, and
`AllocatorHelperPool.cpp` / `AllocatorHelperPool.h`_

The shared ring buffer is owned by the Vulkan renderer and is shared by all command buffer helpers in
that renderer. Its default backing storage is 64 blocks of 1360 bytes (~85 KiB) per renderer. Each
helper gets a `Handle` that records its ring allocations and releases all of them when the helper is
reset. The backing state is reference counted between the allocator and its handles. If the ring is
temporarily full or fragmented, the handle falls back to a private pool allocator, which also
supports multi-page allocations for large commands, so command recording does not fail.

The feature is built when `ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC=1` is defined (enabled
by default via the `angle_enable_vulkan_shared_ring_buffer_cmd_alloc` GN arg / CMake property). When
built in, it is disabled by default at runtime and can be enabled without rebuilding by setting:

```
ANGLE_ENABLE_VULKAN_SHARED_RING_BUFFER_CMD_ALLOC=1
```

On Android the equivalent debug property is
`debug.angle.enable_vulkan_shared_ring_buffer_cmd_alloc=1`. Values `1`, `true`, and `on` enable the
shared ring; leaving the variable unset or setting any other value uses the dedicated pool
allocator. The switch is sampled when the renderer is initialized, so it affects all command buffer
helpers created by that renderer consistently.
