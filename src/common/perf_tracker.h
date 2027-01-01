//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// perf_tracker:
//   PERF_TRACK only lightweight performance tracker (dlopen dispatch layer).
//   The real implementation lives in libANGLE_perfTracker.so and is loaded lazily
//   by libGLESv2_angle.so; this header only exposes the macros and thin proxies
//   compiled into ANGLE when ANGLE_ENABLE_PERF_TRACK is defined.
//
//   环境变量：
//     ANGLE_PERF_ENABLE=0|1       是否启用追踪（默认启用）
//     ANGLE_PERF_REPORT=<path>    报告输出路径（目录则写 angle_perf_report.txt 与
//                                 angle_perfetto_trace.pftrace；文件则 perfetto 写同目录同名
//                                 .pftrace；未设置时在 Android 默认写 $HOME/angle_perf_report.txt
//                                 （FCL 下即 /storage/emulated/0/FCL/log/），其它平台输出到 stderr）
//     ANGLE_PERF_TOP=<N>          按耗时排序输出的作用域条数（默认 40）
//     ANGLE_PERF_INTERVAL=<N>     每隔 N 秒输出一次累计汇总（默认 5；<=0 关闭定时输出）
//     ANGLE_PERF_PERFETTO=0|1     是否生成 perfetto trace（默认关闭；仅 1/on/true 开启）
//     ANGLE_PERF_RENDERDOC=0|1    是否尝试通过 RenderDoc in-app API 捕获帧（默认关闭）
//     ANGLE_PERF_RENDERDOC_FRAME=<N> 每 N 帧触发一次 RenderDoc 捕获（默认 120）
//     ANGLE_PERF_RENDERDOC_PATH=<template> RenderDoc 捕获文件路径模板（可选）
//       Android 需通过 qrenderdoc/renderdoccmd 启动或已注入 libVkLayer_GLES_RenderDoc.so
//

#ifndef COMMON_PERF_TRACKER_H_
#define COMMON_PERF_TRACKER_H_

#include <atomic>
#include <cstdint>

#include "common/perf_tracker_api.h"
#include "common/platform.h"

namespace angle
{
namespace perf
{

struct Site
{
    const char *category;
    const char *name;
    uint8_t group = 0;
    std::atomic<uint32_t> slot{UINT32_MAX};
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> inclusiveNs{0};
    std::atomic<uint64_t> selfNs{0};
    Site *next = nullptr;
};

struct Counter
{
    const char *name;
    std::atomic<uint64_t> value{0};
    Counter *next = nullptr;
};

#if defined(ANGLE_ENABLE_PERF_TRACK)

// Called by libGLESv2's loader after dlopen("libANGLE_perfTracker.so").
void SetTrackerApi(const ::AnglePerfApi *api);

Site *GetSite(const char *category, const char *name);
Counter *GetCounter(const char *name);
void AddCounter(Counter *counter, uint64_t delta);
void Report();

class ScopedTimer final
{
  public:
    explicit ScopedTimer(Site *site);
    ~ScopedTimer();

    ScopedTimer(const ScopedTimer &)            = delete;
    ScopedTimer &operator=(const ScopedTimer &) = delete;

  private:
    int mToken;
};

class FrameBoundaryTimer final
{
  public:
    explicit FrameBoundaryTimer(const char *backendTag);
    ~FrameBoundaryTimer();

    FrameBoundaryTimer(const FrameBoundaryTimer &)            = delete;
    FrameBoundaryTimer &operator=(const FrameBoundaryTimer &) = delete;

  private:
    bool mActive;
};

#endif  // defined(ANGLE_ENABLE_PERF_TRACK)

}  // namespace perf
}  // namespace angle

#if defined(ANGLE_ENABLE_PERF_TRACK)

#define ANGLE_PERF_CONCAT_IMPL(a, b) a##b
#define ANGLE_PERF_CONCAT(a, b) ANGLE_PERF_CONCAT_IMPL(a, b)

#define ANGLE_PERF_SCOPE(category, name)                                                     \
    static ::angle::perf::Site *const ANGLE_PERF_CONCAT(_anglePerfSite, __LINE__) =          \
        ::angle::perf::GetSite(category, name);                                              \
    ::angle::perf::ScopedTimer ANGLE_PERF_CONCAT(_anglePerfTimer, __LINE__)(                 \
        ANGLE_PERF_CONCAT(_anglePerfSite, __LINE__))

#define ANGLE_PERF_COUNTER(name)                                                              \
    do                                                                                        \
    {                                                                                         \
        static ::angle::perf::Counter *const ANGLE_PERF_CONCAT(_anglePerfCounter, __LINE__) = \
            ::angle::perf::GetCounter(name);                                                  \
        ::angle::perf::AddCounter(ANGLE_PERF_CONCAT(_anglePerfCounter, __LINE__), 1);         \
    } while (0)

#define ANGLE_PERF_ADD_COUNTER(name, delta)                                                   \
    do                                                                                        \
    {                                                                                         \
        static ::angle::perf::Counter *const ANGLE_PERF_CONCAT(_anglePerfCounter, __LINE__) = \
            ::angle::perf::GetCounter(name);                                                  \
        ::angle::perf::AddCounter(ANGLE_PERF_CONCAT(_anglePerfCounter, __LINE__),             \
                                  static_cast<uint64_t>(delta));                              \
    } while (0)

#define ANGLE_PERF_FRAME_BOUNDARY(backendTag)                                             \
    ::angle::perf::FrameBoundaryTimer ANGLE_PERF_CONCAT(_anglePerfFrame, __LINE__)(       \
        backendTag)

#else  // !defined(ANGLE_ENABLE_PERF_TRACK)

#define ANGLE_PERF_SCOPE(category, name) ((void)0)
#define ANGLE_PERF_COUNTER(name) ((void)0)
#define ANGLE_PERF_ADD_COUNTER(name, delta) ((void)0)
#define ANGLE_PERF_FRAME_BOUNDARY(backendTag) ((void)0)

#endif  // defined(ANGLE_ENABLE_PERF_TRACK)

#endif  // COMMON_PERF_TRACKER_H_
