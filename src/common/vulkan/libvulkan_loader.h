//
// Copyright 2021 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// libvulkan_loader.h:
//    Helper functions for the loading Vulkan libraries.
//

#include <memory>

#ifndef LIBANGLE_COMMON_VULKAN_LIBVULKAN_LOADER_H_
#    define LIBANGLE_COMMON_VULKAN_LIBVULKAN_LOADER_H_

namespace angle
{
namespace vk
{
// Loads libvulkan/libMoltenVK and returns the library handle.
//
// On Android the handle may instead come from the launcher (VULKAN_PTR, or
// libpojavexec/libpgw's maybe_load_vulkan()), in which case the library is already resident in the
// process and the caller must not close it.  Callers decide that from the same environment
// variables the loader looks at; see Renderer::onDestroy.
void *OpenLibVulkan();
}  // namespace vk
}  // namespace angle

#endif  // LIBANGLE_COMMON_VULKAN_LIBVULKAN_LOADER_H_
