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
static void* vulkan_load_from_env() {
    const char* vulkan_ptr_env = std::getenv("VULKAN_PTR");
    const char* turnipEnv = std::getenv("ANGLE_LOAD_VULKAN_FROM_ENV"); // depends on launchers....

    if (vulkan_ptr_env && turnipEnv && std::string(turnipEnv) == "true") {
        std::string msg = std::format("[ANGLE] Use VULKAN_PTR = {}\n", vulkan_ptr_env);
        print_message(msg);

        // Accept both "0x7f..." and "7f..." forms.  std::from_chars with
        // base 16 does not understand a "0x" prefix, so strip it manually.
        const char* p = vulkan_ptr_env;
        if (std::strlen(p) > 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            p += 2;
        }

        unsigned long long value = 0;
        auto [end, ec] = std::from_chars(p, p + std::strlen(p), value, 16);
        if (ec != std::errc() || value == 0 || end != p + std::strlen(p)) {
            print_message("[ANGLE] VULKAN_PTR parse failed\n");
            return nullptr;
        }
        return reinterpret_cast<void*>(static_cast<uintptr_t>(value));
    }

    return nullptr;
}

static void* vulkan_load_from_pojavexec() {
    const char* turnipEnv = std::getenv("ANGLE_LOAD_VULKAN_FROM_POJAVEXEC");

    if (!turnipEnv || std::string(turnipEnv) != "true") {
        return nullptr;
    }

    print_message("[ANGLE] Try to dlopen libpojavexec.\n");
    void* lib_handle = dlopen("libpojavexec.so", RTLD_NOLOAD);
    if (lib_handle == nullptr) {
        print_message("[ANGLE] Failed to dlopen libpojavexec, now try again.\n");
        lib_handle = dlopen("libpojavexec.so", RTLD_LOCAL | RTLD_LAZY);
        if (lib_handle == nullptr) {
            print_message("[ANGLE] Failed to dlopen libpojavexec. Are you using Pojav Glow Worm? Now try to dlopen libpgw.\n");
            lib_handle = dlopen("libpgw.so", RTLD_NOLOAD);
            if (lib_handle == nullptr) {
                print_message("[ANGLE] Failed to dlopen libpgw. Now try again.\n");
                lib_handle = dlopen("libpgw.so", RTLD_LOCAL | RTLD_LAZY);
            }
        }
    }

    if (lib_handle == nullptr) {
        print_message("[ANGLE] Failed to dlopen libpojavexec / libpgw.\n");
        return nullptr;
    }

    void *(*load_vulkan_func)() = reinterpret_cast<void*(*)()>(dlsym(lib_handle, "maybe_load_vulkan"));
    if (load_vulkan_func) {
       return load_vulkan_func();
    }

    print_message("[ANGLE] libpojavexec / libpgw does not export maybe_load_vulkan.\n");
    return nullptr;
}

extern "C" void* load_vulkan_with_driver_helper();

#endif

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
    void* vulkan_load_result = load_vulkan_with_driver_helper();
    if (vulkan_load_result == nullptr) {
        print_message("[ANGLE] driver_helper unavailable, falling back to VULKAN_PTR env.\n");
        vulkan_load_result = vulkan_load_from_env();
    }
    if (vulkan_load_result == nullptr) {
        print_message("[ANGLE] VULKAN_PTR env unavailable, falling back to pojavexec.\n");
        vulkan_load_result = vulkan_load_from_pojavexec();
    }
    if (vulkan_load_result != nullptr) {
        return vulkan_load_result;
    }

    print_message("[ANGLE] WARN: No VULKAN_PTR from pojavexec or env! vulkan_loader will load libvulkan.\n");
#endif

    const char *libraryNameOverride = std::getenv("ANGLE_LIBVULKAN_NAME");

#if defined(ANGLE_PLATFORM_IOS_FAMILY)
    if (libraryNameOverride != nullptr)
    {
        if (void *library = OpenVulkanLibraryOnIOS(libraryNameOverride))
        {
            return library;
        }
    }

    for (const char *libraryName : kLibVulkanNames)
    {
        if (void *library = OpenVulkanLibraryOnIOS(libraryName))
        {
            return library;
        }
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
            if (void *library = angle::OpenSystemLibraryWithExtension(name, searchType))
            {
                return library;
            }
        }
    }
#endif  // defined(ANGLE_PLATFORM_IOS_FAMILY)

    print_message("[ANGLE] ERROR: failed to load libvulkan or libMoltenVK.\n");
    return nullptr;
}
}  // namespace vk
}  // namespace angle
