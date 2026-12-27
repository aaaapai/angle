//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// perf_tracker:
//   轻量级性能追踪器，仅在 ReleaseBenchmark 构建（定义 ANGLE_ENABLE_PERF_BENCHMARK）中生效。
//   通过作用域计时（ANGLE_PERF_SCOPE）和计数器（ANGLE_PERF_COUNTER / ANGLE_PERF_ADD_COUNTER）
//   统计前端、校验、翻译器、Vulkan/GL 后端各阶段开销，进程退出时输出汇总报告：
//     - 墙钟时间、CPU 时间（user/sys/getrusage）、线程数
//     - 进程内存占用（VmRSS/VmHWM，Linux/Android /proc）
//     - GPU 忙碌时间（Linux DRM fdinfo drm-engine-*）以及 GPU 同步等待时间
//     - 各函数作用域 inclusive/self 耗时、调用次数，按类别汇总
//     - 事件计数（draw call、submit、render pass、shader 编译等）与内存分配计数
//
//   运行时可通过环境变量控制：
//     ANGLE_PERF_ENABLE=0|1     是否启用追踪（默认启用）
//     ANGLE_PERF_REPORT=<path>  报告输出文件（默认输出到 stderr；"1"/"stderr" 也输出到 stderr）
//     ANGLE_PERF_TOP=<N>        按耗时排序输出的作用域条数（默认 40）
//     ANGLE_PERF_INTERVAL=<N>   每隔 N 秒输出一次累计汇总（默认 5；<=0 关闭定时输出）
//

#ifndef COMMON_PERF_TRACKER_H_
#define COMMON_PERF_TRACKER_H_

#include <atomic>
#include <cstdint>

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

// 注册（或复用）一个计时点。线程安全，可在函数内静态局部变量中调用。
Site *GetSite(const char *category, const char *name);
Counter *GetCounter(const char *name);

// 立即输出当前汇总报告（由 Display::terminate 与进程退出时的 atexit 自动调用；
// 若自上次输出后没有新的统计活动则跳过，避免重复输出）。
void Report();

#if defined(ANGLE_ENABLE_PERF_BENCHMARK)

// 作用域计时器。构造时入栈，析构时出栈并把 inclusive/self 时间累加到对应的 Site，
// self 时间会自动扣除嵌套子作用域的耗时。
class ScopedTimer final
{
  public:
    explicit ScopedTimer(Site *site);
    ~ScopedTimer();

    ScopedTimer(const ScopedTimer &)            = delete;
    ScopedTimer &operator=(const ScopedTimer &) = delete;

  private:
    Site *mSite;
    int mToken;
};

// 帧边界计时器：放在后端 swap 入口（如 WindowSurfaceVk::swap / SurfaceEGL::swap）首行。
// 在调用 swap 的线程上统计帧间隔（FPS、P50/P90/P99、帧时分布），以及每个帧间隔内
// 该线程落在各逻辑分组（前端/校验/VK后端/GL后端/同步等待/present等）的 self 时间与未插桩残余。
class FrameBoundaryTimer final
{
  public:
    explicit FrameBoundaryTimer(const char *backendTag);
    ~FrameBoundaryTimer();

    FrameBoundaryTimer(const FrameBoundaryTimer &)            = delete;
    FrameBoundaryTimer &operator=(const FrameBoundaryTimer &) = delete;

  private:
    uint64_t mStartNs;
    bool mActive;
};

#endif  // defined(ANGLE_ENABLE_PERF_BENCHMARK)

}  // namespace perf
}  // namespace angle

#if defined(ANGLE_ENABLE_PERF_BENCHMARK)

#define ANGLE_PERF_CONCAT_IMPL(a, b) a##b
#define ANGLE_PERF_CONCAT(a, b) ANGLE_PERF_CONCAT_IMPL(a, b)

#define ANGLE_PERF_SCOPE(category, name)                                                     \
    static ::angle::perf::Site *const ANGLE_PERF_CONCAT(_anglePerfSite, __LINE__) =          \
        ::angle::perf::GetSite(category, name);                                              \
    ::angle::perf::ScopedTimer ANGLE_PERF_CONCAT(_anglePerfTimer, __LINE__)(                 \
        ANGLE_PERF_CONCAT(_anglePerfSite, __LINE__))

#define ANGLE_PERF_COUNTER(name)                                                          \
    do                                                                                    \
    {                                                                                     \
        static ::angle::perf::Counter *const ANGLE_PERF_CONCAT(_anglePerfCounter,         \
                                                                __LINE__) =               \
            ::angle::perf::GetCounter(name);                                              \
        ::angle::perf::Counter *const _anglePerfCounterPtr =                              \
            ANGLE_PERF_CONCAT(_anglePerfCounter, __LINE__);                               \
        if (_anglePerfCounterPtr != nullptr)                                              \
        {                                                                                 \
            _anglePerfCounterPtr->value.fetch_add(1, std::memory_order_relaxed);          \
        }                                                                                 \
    } while (0)

#define ANGLE_PERF_ADD_COUNTER(name, delta)                                               \
    do                                                                                    \
    {                                                                                     \
        static ::angle::perf::Counter *const ANGLE_PERF_CONCAT(_anglePerfCounter,         \
                                                                __LINE__) =               \
            ::angle::perf::GetCounter(name);                                              \
        ::angle::perf::Counter *const _anglePerfCounterPtr =                              \
            ANGLE_PERF_CONCAT(_anglePerfCounter, __LINE__);                               \
        if (_anglePerfCounterPtr != nullptr)                                              \
        {                                                                                 \
            _anglePerfCounterPtr->value.fetch_add(                                        \
                static_cast<uint64_t>(delta), std::memory_order_relaxed);                 \
        }                                                                                 \
    } while (0)

#define ANGLE_PERF_FRAME_BOUNDARY(backendTag)                                             \
    ::angle::perf::FrameBoundaryTimer ANGLE_PERF_CONCAT(_anglePerfFrame, __LINE__)(       \
        backendTag)

#else  // !defined(ANGLE_ENABLE_PERF_BENCHMARK)

#define ANGLE_PERF_SCOPE(category, name) ((void)0)
#define ANGLE_PERF_COUNTER(name) ((void)0)
#define ANGLE_PERF_ADD_COUNTER(name, delta) ((void)0)
#define ANGLE_PERF_FRAME_BOUNDARY(backendTag) ((void)0)

#endif  // defined(ANGLE_ENABLE_PERF_BENCHMARK)

#endif  // COMMON_PERF_TRACKER_H_
