//
// Copyright 2016 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//

// WindowSurfaceEGL.h: EGL implementation of egl::Surface for windows

#include "libANGLE/renderer/gl/egl/WindowSurfaceEGL.h"

#include "libANGLE/Surface.h"
#include "libANGLE/renderer/gl/egl/egl_utils.h"

#include <sstream>

namespace rx
{

WindowSurfaceEGL::WindowSurfaceEGL(const egl::SurfaceState &state,
                                   const FunctionsEGL *egl,
                                   EGLConfig config,
                                   EGLNativeWindowType window)
    : SurfaceEGL(state, egl, config), mWindow(window)
{}

WindowSurfaceEGL::~WindowSurfaceEGL() {}

egl::Error WindowSurfaceEGL::initialize(const egl::ThreadSafeDisplay *display)
{
    constexpr EGLint kForwardedWindowSurfaceAttributes[] = {
        EGL_RENDER_BUFFER, EGL_POST_SUB_BUFFER_SUPPORTED_NV, EGL_GL_COLORSPACE,
        EGL_COLOR_COMPONENT_TYPE_EXT};

    native_egl::AttributeVector nativeAttribs =
        native_egl::TrimAttributeMap(mState.attributes, kForwardedWindowSurfaceAttributes);
    native_egl::FinalizeAttributeVector(&nativeAttribs);

    mSurface = mEGL->createWindowSurface(mConfig, mWindow, nativeAttribs.data());
    if (mSurface == EGL_NO_SURFACE)
    {
        // eglGetError() is allowed to report EGL_SUCCESS here: drivers do not set an error on every
        // internal failure, and a config that does not match the window is a common way to get a
        // NO_SURFACE with a clean error state.  egl::Error(EGL_SUCCESS) is not an error, so passing
        // it up would make the frontend keep a surface whose native handle is EGL_NO_SURFACE - the
        // context silently becomes surfaceless, the default framebuffer is incomplete, and the
        // application only finds out when nothing is drawn.  Synthesize a failure code instead.
        EGLint nativeError = mEGL->getError();
        std::ostringstream message;
        message << "eglCreateWindowSurface failed";
        if (nativeError == EGL_SUCCESS)
        {
            nativeError = EGL_BAD_ALLOC;
            message << " without the driver setting an EGL error, reporting EGL_BAD_ALLOC";
        }
        return egl::Error(nativeError, message.str());
    }

    return egl::NoError();
}

egl::Error WindowSurfaceEGL::getBufferAge(const gl::Context *context, EGLint *age)
{
    ANGLE_UNUSED_VARIABLE(context);
    EGLBoolean result = mEGL->querySurface(mSurface, EGL_BUFFER_AGE_EXT, age);
    if (result == EGL_FALSE)
    {
        return egl::Error(mEGL->getError(), "eglQuerySurface for EGL_BUFFER_AGE_EXT failed");
    }
    return egl::NoError();
}

}  // namespace rx
