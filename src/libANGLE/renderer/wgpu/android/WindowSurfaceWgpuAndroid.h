//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// WindowSurfaceWgpuAndroid.h:
//    Defines the class interface for WindowSurfaceWgpuAndroid, implementing WindowSurfaceWgpu.
//

#ifndef LIBANGLE_RENDERER_WGPU_ANDROID_WINDOWSURFACEWGPUANDROID_H_
#define LIBANGLE_RENDERER_WGPU_ANDROID_WINDOWSURFACEWGPUANDROID_H_

#include "libANGLE/renderer/wgpu/SurfaceWgpu.h"

namespace rx
{

// Android native window surface. The ANativeWindow is owned by the EGL client and must outlive
// this surface; destroying the surface releases the Dawn surface and swapchain state.
class WindowSurfaceWgpuAndroid : public WindowSurfaceWgpu
{
  public:
    WindowSurfaceWgpuAndroid(const egl::SurfaceState &surfaceState, EGLNativeWindowType window);

  private:
    angle::Result createWgpuSurface(const egl::Display *display,
                                    webgpu::SurfaceHandle *outSurface) override;
    angle::Result getCurrentWindowSize(const egl::Display *display, gl::Extents *outSize) override;
};

}  // namespace rx

#endif  // LIBANGLE_RENDERER_WGPU_ANDROID_WINDOWSURFACEWGPUANDROID_H_
