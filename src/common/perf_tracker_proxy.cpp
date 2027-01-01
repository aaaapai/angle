//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// perf_tracker_proxy:
//   Thin dispatch layer compiled into libANGLE/libGLESv2. It forwards to the
//   API provided by libANGLE_perfTracker.so after libGLESv2 has dlopen()ed it.
//

#include "common/perf_tracker.h"

#if defined(ANGLE_ENABLE_PERF_TRACK)

#include <atomic>

#include "common/perf_tracker_api.h"

namespace angle
{
namespace perf
{
namespace
{

std::atomic<const AnglePerfApi *> gApi{nullptr};

const AnglePerfApi *Api()
{
    return gApi.load(std::memory_order_acquire);
}

}  // namespace

void SetTrackerApi(const AnglePerfApi *api)
{
    gApi.store(api, std::memory_order_release);
}

Site *GetSite(const char *category, const char *name)
{
    const AnglePerfApi *api = Api();
    if (api == nullptr || api->get_site == nullptr)
    {
        return nullptr;
    }
    return reinterpret_cast<Site *>(api->get_site(category, name));
}

Counter *GetCounter(const char *name)
{
    const AnglePerfApi *api = Api();
    if (api == nullptr || api->get_counter == nullptr)
    {
        return nullptr;
    }
    return reinterpret_cast<Counter *>(api->get_counter(name));
}

void AddCounter(Counter *counter, uint64_t delta)
{
    const AnglePerfApi *api = Api();
    if (api != nullptr && api->counter_add != nullptr && counter != nullptr)
    {
        api->counter_add(reinterpret_cast<AnglePerfCounter *>(counter), delta);
    }
}

void Report()
{
    const AnglePerfApi *api = Api();
    if (api != nullptr && api->report != nullptr)
    {
        api->report();
    }
}

ScopedTimer::ScopedTimer(Site *site) : mToken(-1)
{
    const AnglePerfApi *api = Api();
    if (api != nullptr && api->scope_begin != nullptr)
    {
        mToken = api->scope_begin(reinterpret_cast<AnglePerfSite *>(site));
    }
}

ScopedTimer::~ScopedTimer()
{
    if (mToken < 0)
    {
        return;
    }
    const AnglePerfApi *api = Api();
    if (api != nullptr && api->scope_end != nullptr)
    {
        api->scope_end(mToken);
    }
}

FrameBoundaryTimer::FrameBoundaryTimer(const char *backendTag) : mActive(false)
{
    const AnglePerfApi *api = Api();
    if (api != nullptr && api->frame_begin != nullptr)
    {
        api->frame_begin(backendTag);
        mActive = true;
    }
}

FrameBoundaryTimer::~FrameBoundaryTimer()
{
    if (!mActive)
    {
        return;
    }
    const AnglePerfApi *api = Api();
    if (api != nullptr && api->frame_end != nullptr)
    {
        api->frame_end();
    }
}

}  // namespace perf
}  // namespace angle

#endif  // defined(ANGLE_ENABLE_PERF_TRACK)
