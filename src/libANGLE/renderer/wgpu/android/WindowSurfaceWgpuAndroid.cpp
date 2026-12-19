//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// WindowSurfaceWgpuAndroid.cpp:
//    Implements the class methods for WindowSurfaceWgpuAndroid.
//

#include "libANGLE/renderer/wgpu/android/WindowSurfaceWgpuAndroid.h"

#include <android/native_window.h>

#include "common/debug.h"
#include "libANGLE/Display.h"
#include "libANGLE/renderer/wgpu/DisplayWgpu.h"
#include "libANGLE/renderer/wgpu/wgpu_utils.h"

namespace rx
{

WindowSurfaceWgpuAndroid::WindowSurfaceWgpuAndroid(const egl::SurfaceState &surfaceState,
                                                   EGLNativeWindowType window)
    : WindowSurfaceWgpu(surfaceState, window)
{}

angle::Result WindowSurfaceWgpuAndroid::createWgpuSurface(const egl::Display *display,
                                                          webgpu::SurfaceHandle *outSurface)
{
    DisplayWgpu *displayWgpu        = webgpu::GetImpl(display);
    const DawnProcTable *wgpu       = displayWgpu->getProcs();
    webgpu::InstanceHandle instance = displayWgpu->getInstance();

    ANativeWindow *nativeWindow = getNativeWindow();
    if (nativeWindow == nullptr || !instance)
    {
        ERR() << "Cannot create a WebGPU surface without an Android native window and instance.";
        return angle::Result::Stop;
    }

    WGPUSurfaceSourceAndroidNativeWindow androidDesc =
        WGPU_SURFACE_SOURCE_ANDROID_NATIVE_WINDOW_INIT;
    androidDesc.window = nativeWindow;

    WGPUSurfaceDescriptor surfaceDesc = WGPU_SURFACE_DESCRIPTOR_INIT;
    surfaceDesc.nextInChain           = &androidDesc.chain;

    webgpu::SurfaceHandle surface = webgpu::SurfaceHandle::Acquire(
        wgpu, wgpu->instanceCreateSurface(instance.get(), &surfaceDesc));
    if (!surface)
    {
        ERR() << "Failed to create a WebGPU surface for an Android native window.";
        return angle::Result::Stop;
    }

    *outSurface = surface;
    return angle::Result::Continue;
}

angle::Result WindowSurfaceWgpuAndroid::getCurrentWindowSize(const egl::Display *display,
                                                             gl::Extents *outSize)
{
    ANativeWindow *nativeWindow = getNativeWindow();
    if (nativeWindow == nullptr)
    {
        ERR() << "Cannot query the size of a null Android native window.";
        return angle::Result::Stop;
    }

    const int32_t width  = ANativeWindow_getWidth(nativeWindow);
    const int32_t height = ANativeWindow_getHeight(nativeWindow);
    if (width <= 0 || height <= 0)
    {
        ERR() << "Invalid Android native window size: " << width << "x" << height;
        return angle::Result::Stop;
    }

    *outSize = gl::Extents(width, height, 1);
    return angle::Result::Continue;
}

WindowSurfaceWgpu *CreateWgpuWindowSurface(const egl::SurfaceState &surfaceState,
                                           EGLNativeWindowType window)
{
    return new WindowSurfaceWgpuAndroid(surfaceState, window);
}

}  // namespace rx
