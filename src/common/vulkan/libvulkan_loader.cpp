//
// Copyright 2021 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// libvulkan_loader.cpp:
//    Helper functions for the loading Vulkan libraries.
//

#include "common/vulkan/libvulkan_loader.h"

#include "common/system_utils.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>

#if defined(ANGLE_PLATFORM_ANDROID)
#    include <dlfcn.h>
#    include <charconv>
#    include <format>
#endif

static void print_message(std::string_view msg)
{
    fwrite(msg.data(), 1, msg.size(), stdout);
}

#if defined(ANGLE_PLATFORM_ANDROID)
// ---------------------------------------------------------------------------------------------
// Android launchers do not ship a system libvulkan.so that is usable from inside an app
// namespace, so the Vulkan driver is normally already loaded by the launcher and ANGLE is given
// a way to reach it.  Three mechanisms exist, tried in this order:
//
//   1. libpojavexec / libpgw (Pojav / Zalith launchers) export `maybe_load_vulkan()`, which
//      returns an already-loaded driver handle.
//   2. VULKAN_PTR + ANGLE_LOAD_VULKAN_FROM_ENV: the launcher passes the address of the driver's
//      vkGetInstanceProcAddr (or of the library base) as a hexadecimal string.
//   3. The built-in driver helper (ANGLE_LOAD_VULKAN_WITH_BUILTIN_DRIVER_HELPER): ANGLE creates
//      its own linker namespace and dlopens the driver from /system/lib64.
//
// All three hand back a library that is *already resident* in the process.  None of them gives
// ANGLE an extra reference to that library, so the returned handle must never be closed.
// ---------------------------------------------------------------------------------------------

// Mechanism 2.  The env var is named VULKAN_PTR because that is the name every launcher already
// sets; ANGLE_LOAD_VULKAN_FROM_ENV is the opt-in switch, so that a stale VULKAN_PTR left in the
// environment by an unrelated tool cannot silently redirect ANGLE to a random address.
static void *vulkan_load_from_env()
{
    const char *vulkanPtrEnv = std::getenv("VULKAN_PTR");
    const char *enableEnv    = std::getenv("ANGLE_LOAD_VULKAN_FROM_ENV");

    if (vulkanPtrEnv == nullptr || enableEnv == nullptr || std::string_view(enableEnv) != "true")
    {
        return nullptr;
    }

    // Accept both "0x7f..." and "7f..." forms.  std::from_chars with base 16 does not understand
    // a "0x" prefix, so strip it manually.
    const char *begin = vulkanPtrEnv;
    const char *end   = vulkanPtrEnv + std::strlen(vulkanPtrEnv);
    if (end - begin > 2 && begin[0] == '0' && (begin[1] == 'x' || begin[1] == 'X'))
    {
        begin += 2;
    }

    unsigned long long value = 0;
    auto [parseEnd, ec]      = std::from_chars(begin, end, value, 16);
    if (ec != std::errc() || value == 0 || parseEnd != end)
    {
        print_message("[ANGLE] VULKAN_PTR is not a valid hexadecimal address, ignoring it.\n");
        return nullptr;
    }

    std::string msg = std::format("[ANGLE] Using VULKAN_PTR = {:#x}\n", value);
    print_message(msg);
    return reinterpret_cast<void *>(static_cast<uintptr_t>(value));
}

// Mechanism 1.
static void *vulkan_load_from_pojavexec()
{
    const char *enableEnv = std::getenv("ANGLE_LOAD_VULKAN_FROM_POJAVEXEC");
    if (enableEnv == nullptr || std::string_view(enableEnv) != "true")
    {
        return nullptr;
    }

    // Prefer a library that is already loaded; falling back to a plain dlopen only matters when
    // the launcher loaded it into a different (but visible) namespace.
    void *libHandle = dlopen("libpojavexec.so", RTLD_NOLOAD);
    if (libHandle == nullptr)
    {
        libHandle = dlopen("libpojavexec.so", RTLD_LOCAL | RTLD_LAZY);
    }
    if (libHandle == nullptr)
    {
        libHandle = dlopen("libpgw.so", RTLD_NOLOAD);
    }
    if (libHandle == nullptr)
    {
        libHandle = dlopen("libpgw.so", RTLD_LOCAL | RTLD_LAZY);
    }
    if (libHandle == nullptr)
    {
        print_message("[ANGLE] ANGLE_LOAD_VULKAN_FROM_POJAVEXEC is set but neither libpojavexec.so "
                      "nor libpgw.so could be loaded.\n");
        return nullptr;
    }

    using LoadVulkanFunc = void *(*)();
    auto loadVulkanFunc  = reinterpret_cast<LoadVulkanFunc>(dlsym(libHandle, "maybe_load_vulkan"));
    if (loadVulkanFunc == nullptr)
    {
        print_message("[ANGLE] libpojavexec/libpgw does not export maybe_load_vulkan().\n");
        return nullptr;
    }

    void *result = loadVulkanFunc();
    if (result != nullptr)
    {
        print_message("[ANGLE] Using libpojavexec/libpgw maybe_load_vulkan().\n");
    }
    return result;
}

extern "C" void *load_vulkan_with_driver_helper();

#endif  // defined(ANGLE_PLATFORM_ANDROID)

namespace
{
#if defined(ANGLE_PLATFORM_WINDOWS)
constexpr const char *kLibVulkanNames[] = {
    "vulkan-1.dll",
};
#elif defined(ANGLE_PLATFORM_APPLE)
#    if defined(ANGLE_PLATFORM_IOS_FAMILY)
// iOS apps bundle their shared libraries inside the app and cannot rely on
// dyld's default search paths, so every candidate is resolved next to the
// executable.  MoltenVK is distributed both as a plain dylib and as a
// framework, and embedders use different names for each, so try all of them.
constexpr const char *kLibVulkanNames[] = {
    "libvulkan.dylib",
    "libMoltenVK.dylib",
    "libvulkan.1.dylib",
    "libMoltenVK.1.dylib",
    "vulkan.framework/vulkan",
    "MoltenVK.framework/MoltenVK",
    "libvulkan.framework/libvulkan",
    "libMoltenVK.framework/libMoltenVK",
};
#    else
constexpr const char *kLibVulkanNames[] = {
    "libvulkan.dylib",
    "libMoltenVK.dylib",
    "libvulkan.1.dylib",
    "libMoltenVK.1.dylib",
    // Fallback paths for static macOS builds where the Vulkan loader is bundled
    // in the "Libraries/" subdirectory but the host module (containing ANGLE)
    // is in the parent directory.
    "Libraries/libvulkan.dylib",
    "Libraries/libvulkan.1.dylib",
    "Libraries/libMoltenVK.dylib",
    "Libraries/libMoltenVK.1.dylib",
};
#    endif
#else
constexpr const char *kLibVulkanNames[] = {
    "libvulkan.so",
    "libvulkan.so.1",
};
#endif

#if defined(ANGLE_PLATFORM_IOS_FAMILY)
// Resolves a Vulkan library bundled with the app.  Absolute paths (for example
// one supplied through ANGLE_LIBVULKAN_NAME) are used verbatim; relative names
// are resolved against the executable's Frameworks directory.
void *OpenVulkanLibraryOnIOS(const char *libraryName)
{
    const std::string frameworksDir =
        angle::ConcatenatePath(angle::GetExecutableDirectory(), "Frameworks");
    const std::string libraryPath = angle::ConcatenatePath(frameworksDir, libraryName);

    void *library = angle::OpenSystemLibraryFromPath(libraryPath.c_str());
    if (library != nullptr)
    {
        std::string message = "[ANGLE] Loaded Vulkan library: ";
        message += libraryPath;
        message += '\n';
        print_message(message);
    }
    return library;
}
#endif
}  // namespace

namespace angle
{
namespace vk
{
void *OpenLibVulkan()
{
#if defined(ANGLE_PLATFORM_ANDROID)
    if (void *driverHelperResult = load_vulkan_with_driver_helper())
    {
        return driverHelperResult;
    }

    if (void *envResult = vulkan_load_from_env())
    {
        return envResult;
    }

    if (void *pojavResult = vulkan_load_from_pojavexec())
    {
        return pojavResult;
    }

    print_message("[ANGLE] No launcher-provided Vulkan driver; falling back to the system "
                  "libvulkan.so.\n");
#endif  // defined(ANGLE_PLATFORM_ANDROID)

    const char *libraryNameOverride = std::getenv("ANGLE_LIBVULKAN_NAME");

    void *library = nullptr;

#if defined(ANGLE_PLATFORM_IOS_FAMILY)
    if (libraryNameOverride != nullptr)
    {
        library = OpenVulkanLibraryOnIOS(libraryNameOverride);
    }

    for (size_t index = 0; library == nullptr && index < std::size(kLibVulkanNames); ++index)
    {
        library = OpenVulkanLibraryOnIOS(kLibVulkanNames[index]);
    }
#else
    constexpr SearchType kSearchTypes[] = {
// On Android and Fuchsia we use the system libvulkan.
#    if defined(ANGLE_USE_CUSTOM_LIBVULKAN)
        SearchType::ModuleDir,
#    else
        SearchType::SystemDir,
#    endif  // defined(ANGLE_USE_CUSTOM_LIBVULKAN)
    };

    for (angle::SearchType searchType : kSearchTypes)
    {
        for (const char *libraryName : kLibVulkanNames)
        {
            const char *name = libraryNameOverride ? libraryNameOverride : libraryName;
            library          = angle::OpenSystemLibraryWithExtension(name, searchType);
            if (library != nullptr)
            {
                break;
            }
        }
        if (library != nullptr)
        {
            break;
        }
    }
#endif  // defined(ANGLE_PLATFORM_IOS_FAMILY)

    if (library == nullptr)
    {
        print_message("[ANGLE] ERROR: failed to load libvulkan or libMoltenVK.\n");
        return nullptr;
    }

    return library;
}
}  // namespace vk
}  // namespace angle
