//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// perf_tracker_api:
//   C ABI between libGLESv2/libANGLE and the dlopen()ed libANGLE_perfTracker.so.
//   Only built/used when the CMake PERF_TRACK option is enabled.
//

#ifndef COMMON_PERF_TRACKER_API_H_
#define COMMON_PERF_TRACKER_API_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct AnglePerfSite AnglePerfSite;
typedef struct AnglePerfCounter AnglePerfCounter;

typedef struct AnglePerfApi
{
    uint32_t structSize;
    void (*init)(void);
    void (*report)(void);
    void (*shutdown)(void);
    AnglePerfSite *(*get_site)(const char *category, const char *name);
    AnglePerfCounter *(*get_counter)(const char *name);
    int (*scope_begin)(AnglePerfSite *site);
    void (*scope_end)(int token);
    void (*counter_add)(AnglePerfCounter *counter, uint64_t delta);
    void (*frame_begin)(const char *backendTag);
    void (*frame_end)(void);
} AnglePerfApi;

typedef const AnglePerfApi *(*AnglePerfGetApiFn)(uint32_t callerSize);

// Implemented in libANGLE_perfTracker.so.
const AnglePerfApi *anglePerfGetApi(uint32_t callerSize);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // COMMON_PERF_TRACKER_API_H_
