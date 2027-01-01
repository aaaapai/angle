//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// perf_tracker_loader:
//   libGLESv2_angle.so dynamically opens libANGLE_perfTracker.so when PERF_TRACK
//   is enabled. The tracker library statically links perfetto and talks to
//   RenderDoc via its in-app API; when PERF_TRACK is disabled this file and the
//   tracker library are not built at all.
//

#include "common/platform.h"

#if defined(ANGLE_ENABLE_PERF_TRACK)

#    include <dlfcn.h>

#    include "common/perf_tracker.h"
#    include "common/perf_tracker_api.h"

namespace
{

constexpr char kPerfTrackerLibraryName[] = "libANGLE_perfTracker.so";

__attribute__((constructor)) void LoadPerfTrackerLibrary()
{
    void *handle = dlopen(kPerfTrackerLibraryName, RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr)
    {
        return;
    }

    using GetApiFn = const AnglePerfApi *(*)(uint32_t);
    GetApiFn getApi   = reinterpret_cast<GetApiFn>(dlsym(handle, "anglePerfGetApi"));
    if (getApi == nullptr)
    {
        return;
    }

    const AnglePerfApi *api = getApi(static_cast<uint32_t>(sizeof(AnglePerfApi)));
    if (api == nullptr)
    {
        return;
    }

    angle::perf::SetTrackerApi(api);
    // Do not call api->init() here: this runs from a shared-library constructor while the
    // dynamic loader is still initializing libraries.  The tracker initializes lazily on the
    // first perf scope/counter/frame use instead.
}

}  // namespace

#endif  // defined(ANGLE_ENABLE_PERF_TRACK)
