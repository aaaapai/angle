//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// perf_tracker: ReleaseBenchmark only lightweight performance tracker.
//

#include "common/perf_tracker.h"

#include "common/string_utils.h"

#if defined(ANGLE_ENABLE_PERF_BENCHMARK)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#    include <dirent.h>
#    include <sys/resource.h>
#elif defined(__unix__) || defined(__APPLE__)
#    include <sys/resource.h>
#endif

#if defined(ANGLE_PLATFORM_ANDROID)
#    include <android/log.h>
#endif

namespace angle
{
namespace perf
{
namespace
{

constexpr int kMaxScopeDepth = 64;

struct Frame
{
    uint64_t startNs;
    uint64_t childNs;
    Site *site;
};

thread_local Frame tFrames[kMaxScopeDepth];
thread_local int tDepth = 0;

std::atomic<Site *> gSites{nullptr};
std::atomic<Counter *> gCounters{nullptr};
std::atomic<bool> gEnabled{false};
std::once_flag gInitFlag;

// Report() can be triggered by the periodic reporter, Display::terminate() and atexit.  It must
// not be a once-only dump: a transient display can terminate early (e.g. during renderer
// probing), and a one-shot guard would swallow the summary for the real application display
// later.  Instead remember the last reported snapshot signature and only skip truly unchanged
// reports.
std::atomic<bool> gShuttingDown{false};
bool gHasReported       = false;
uint64_t gLastReportSig = 0;

// Intentionally leaked so the periodic reporter can still use it during process teardown.
std::mutex &ReportMutex()
{
    static std::mutex *mutex = new std::mutex();
    return *mutex;
}

struct CpuTimes
{
    uint64_t userNs = 0;
    uint64_t sysNs  = 0;
};

struct MemoryStats
{
    uint64_t rssBytes     = 0;
    uint64_t peakRssBytes = 0;
    uint64_t vmSizeBytes  = 0;
    uint64_t threads      = 0;
};

struct StartStats
{
    uint64_t wallStartNs = 0;
    CpuTimes cpu;
    MemoryStats mem;
    uint64_t gpuBusyNs = 0;
};

StartStats gStart;

uint64_t NowNs()
{
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

CpuTimes ReadCpuTimes()
{
    CpuTimes result;
#if defined(__unix__) || defined(__APPLE__)
    struct rusage usage = {};
    if (getrusage(RUSAGE_SELF, &usage) == 0)
    {
        result.userNs = static_cast<uint64_t>(usage.ru_utime.tv_sec) * 1000000000ull +
                        static_cast<uint64_t>(usage.ru_utime.tv_usec) * 1000ull;
        result.sysNs = static_cast<uint64_t>(usage.ru_stime.tv_sec) * 1000000000ull +
                       static_cast<uint64_t>(usage.ru_stime.tv_usec) * 1000ull;
    }
#endif
    return result;
}

uint64_t ParseStatusValueKb(const char *line, const char *key)
{
    const size_t keyLen = strlen(key);
    if (strncmp(line, key, keyLen) != 0)
    {
        return 0;
    }
    return strtoull(line + keyLen, nullptr, 10);
}

MemoryStats ReadMemoryStats()
{
    MemoryStats result;
#if defined(__linux__) || defined(__ANDROID__)
    FILE *file = fopen("/proc/self/status", "r");
    if (file == nullptr)
    {
        return result;
    }
    char line[256];
    while (fgets(line, sizeof(line), file) != nullptr)
    {
        if (strncmp(line, "VmRSS:", 6) == 0)
        {
            result.rssBytes = ParseStatusValueKb(line, "VmRSS:") * 1024ull;
        }
        else if (strncmp(line, "VmHWM:", 6) == 0)
        {
            result.peakRssBytes = ParseStatusValueKb(line, "VmHWM:") * 1024ull;
        }
        else if (strncmp(line, "VmSize:", 7) == 0)
        {
            result.vmSizeBytes = ParseStatusValueKb(line, "VmSize:") * 1024ull;
        }
        else if (strncmp(line, "Threads:", 8) == 0)
        {
            result.threads = ParseStatusValueKb(line, "Threads:");
        }
    }
    fclose(file);
#endif
    return result;
}

// Linux 内核通过 /proc/<pid>/fdinfo/<fd> 的 drm-engine-* 字段报告 GPU 引擎忙碌时间。
// 在 Intel/AMD 等使用 DRM 的驱动上可以直接拿到真实的 GPU busy 时间。
uint64_t ReadGpuBusyNs()
{
    uint64_t busyNs = 0;
#if defined(__linux__) || defined(__ANDROID__)
    DIR *dir = opendir("/proc/self/fdinfo");
    if (dir == nullptr)
    {
        return 0;
    }
    while (struct dirent *entry = readdir(dir))
    {
        if (entry->d_name[0] == '.')
        {
            continue;
        }
        char path[64];
        snprintf(path, sizeof(path), "/proc/self/fdinfo/%s", entry->d_name);
        FILE *file = fopen(path, "r");
        if (file == nullptr)
        {
            continue;
        }
        char line[256];
        while (fgets(line, sizeof(line), file) != nullptr)
        {
            if (strncmp(line, "drm-engine-", 11) != 0 ||
                strncmp(line, "drm-engine-capacity", 19) == 0)
            {
                continue;
            }
            const char *colon = strchr(line, ':');
            if (colon == nullptr)
            {
                continue;
            }
            unsigned long long value = strtoull(colon + 1, nullptr, 10);
            const char *unit         = strstr(colon + 1, "ns");
            const char *usUnit       = strstr(colon + 1, "us");
            if (unit == nullptr && usUnit != nullptr)
            {
                value *= 1000ull;
            }
            busyNs += static_cast<uint64_t>(value);
        }
        fclose(file);
    }
    closedir(dir);
#endif
    return busyNs;
}

bool EnvEnabled()
{
    const char *env = getenv("ANGLE_PERF_ENABLE");
    return env != nullptr && IsTruthyString(env);
}

void ReportAtExit()
{
    gShuttingDown.store(true, std::memory_order_relaxed);
    Report();
}

uint64_t PeriodicIntervalMs()
{
    const char *env = getenv("ANGLE_PERF_INTERVAL");
    if (env == nullptr || env[0] == '\0')
    {
        return 5000;
    }
    const long seconds = strtol(env, nullptr, 10);
    if (seconds <= 0)
    {
        return 0;
    }
    return static_cast<uint64_t>(seconds) * 1000ull;
}

void PeriodicReportLoop(uint64_t intervalMs)
{
    while (!gShuttingDown.load(std::memory_order_relaxed))
    {
        // Sleep in short slices so teardown is not delayed by the full interval.
        uint64_t remainingMs = intervalMs;
        while (remainingMs > 0 && !gShuttingDown.load(std::memory_order_relaxed))
        {
            const uint64_t sliceMs = remainingMs < 200 ? remainingMs : 200;
            std::this_thread::sleep_for(std::chrono::milliseconds(sliceMs));
            remainingMs -= sliceMs;
        }
        if (gShuttingDown.load(std::memory_order_relaxed))
        {
            break;
        }
        Report();
    }
}

void EnsureInit()
{
    std::call_once(gInitFlag, []() {
        const bool enabled = EnvEnabled();
        gEnabled.store(enabled, std::memory_order_relaxed);
        if (!enabled)
        {
            return;
        }
        gStart.wallStartNs = NowNs();
        gStart.cpu         = ReadCpuTimes();
        gStart.mem         = ReadMemoryStats();
        gStart.gpuBusyNs   = ReadGpuBusyNs();
        std::atexit(ReportAtExit);

        const uint64_t intervalMs = PeriodicIntervalMs();
        if (gEnabled.load(std::memory_order_relaxed) && intervalMs > 0)
        {
            std::thread(PeriodicReportLoop, intervalMs).detach();
        }
    });
}

#if defined(__GNUC__) || defined(__clang__)
// Run at library load time; constructor attribute is used instead of a static object so that
// --gc-sections cannot drop the initializer.
__attribute__((constructor)) void PerfTrackerInitOnLoad()
{
    EnsureInit();
}
#endif

double Ms(uint64_t ns)
{
    return static_cast<double>(ns) / 1e6;
}

void FormatBytes(uint64_t bytes, char *buffer, size_t bufferSize)
{
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    snprintf(buffer, bufferSize, "%.2f MB (%llu bytes)", mb,
             static_cast<unsigned long long>(bytes));
}

struct ReportOut
{
    FILE *file = nullptr;
};

// On Android, stderr is usually /dev/null for applications, so route the report through the
// platform logging API (__android_log_print, see common/log_stub.cpp) unless an explicit output
// file is requested with ANGLE_PERF_REPORT.
void ReportPrint(ReportOut &out, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
#if defined(ANGLE_PLATFORM_ANDROID)
    if (out.file == nullptr)
    {
        char buffer[1024];
        vsnprintf(buffer, sizeof(buffer), fmt, args);
        __android_log_print(ANDROID_LOG_INFO, "ANGLE_PERF", "%s", buffer);
        va_end(args);
        return;
    }
#endif
    FILE *target = out.file != nullptr ? out.file : stderr;
    vfprintf(target, fmt, args);
    va_end(args);
}

struct Aggregate
{
    std::string category;
    std::string name;
    uint64_t calls       = 0;
    uint64_t inclusiveNs = 0;
    uint64_t selfNs      = 0;
};

}  // namespace

Site *GetSite(const char *category, const char *name)
{
    EnsureInit();
    if (!gEnabled.load(std::memory_order_relaxed))
    {
        return nullptr;
    }
    Site *site   = new Site();
    site->category = category;
    site->name     = name;
    Site *oldHead  = gSites.load(std::memory_order_relaxed);
    do
    {
        site->next = oldHead;
    } while (!gSites.compare_exchange_weak(oldHead, site, std::memory_order_release,
                                           std::memory_order_relaxed));
    return site;
}

Counter *GetCounter(const char *name)
{
    EnsureInit();
    if (!gEnabled.load(std::memory_order_relaxed))
    {
        return nullptr;
    }
    Counter *counter = new Counter();
    counter->name    = name;
    Counter *oldHead = gCounters.load(std::memory_order_relaxed);
    do
    {
        counter->next = oldHead;
    } while (!gCounters.compare_exchange_weak(oldHead, counter, std::memory_order_release,
                                              std::memory_order_relaxed));
    return counter;
}

ScopedTimer::ScopedTimer(Site *site) : mSite(site), mToken(-1)
{
    if (mSite == nullptr || !gEnabled.load(std::memory_order_relaxed))
    {
        return;
    }
    if (tDepth < kMaxScopeDepth)
    {
        Frame &frame = tFrames[tDepth];
        frame.startNs = NowNs();
        frame.childNs = 0;
        frame.site    = mSite;
        mToken        = tDepth;
        ++tDepth;
    }
}

ScopedTimer::~ScopedTimer()
{
    if (mToken < 0)
    {
        return;
    }
    const uint64_t endNs = NowNs();
    Frame &frame         = tFrames[mToken];
    const uint64_t inclNs = endNs - frame.startNs;
    const uint64_t selfNs = inclNs >= frame.childNs ? inclNs - frame.childNs : 0;
    Site *site            = frame.site;

    site->calls.fetch_add(1, std::memory_order_relaxed);
    site->inclusiveNs.fetch_add(inclNs, std::memory_order_relaxed);
    site->selfNs.fetch_add(selfNs, std::memory_order_relaxed);

    if (mToken > 0)
    {
        tFrames[mToken - 1].childNs += inclNs;
    }
    tDepth = mToken;
}

uint64_t SnapshotSignature()
{
    uint64_t hash = 1469598103934665603ull;
    for (Site *site = gSites.load(std::memory_order_acquire); site != nullptr; site = site->next)
    {
        hash ^= site->calls.load(std::memory_order_relaxed);
        hash *= 1099511628211ull;
        hash ^= site->inclusiveNs.load(std::memory_order_relaxed);
        hash *= 1099511628211ull;
        hash ^= site->selfNs.load(std::memory_order_relaxed);
        hash *= 1099511628211ull;
    }
    for (Counter *counter = gCounters.load(std::memory_order_acquire); counter != nullptr;
         counter = counter->next)
    {
        hash ^= counter->value.load(std::memory_order_relaxed);
        hash *= 1099511628211ull;
    }
    return hash;
}

void Report()
{
    std::lock_guard<std::mutex> lock(ReportMutex());
    if (!gEnabled.load(std::memory_order_relaxed))
    {
        return;
    }

    const uint64_t signature = SnapshotSignature();
    if (gHasReported && signature == gLastReportSig)
    {
        return;
    }
    gHasReported       = true;
    gLastReportSig     = signature;

    const uint64_t endNs = NowNs();
    CpuTimes endCpu      = ReadCpuTimes();
    MemoryStats endMem   = ReadMemoryStats();
    const uint64_t endGpuBusyNs = ReadGpuBusyNs();

    const uint64_t wallNs = endNs > gStart.wallStartNs ? endNs - gStart.wallStartNs : 0;
    const uint64_t userNs = endCpu.userNs > gStart.cpu.userNs ? endCpu.userNs - gStart.cpu.userNs : 0;
    const uint64_t sysNs  = endCpu.sysNs > gStart.cpu.sysNs ? endCpu.sysNs - gStart.cpu.sysNs : 0;
    const uint64_t cpuNs  = userNs + sysNs;
    const uint64_t gpuBusyNs =
        endGpuBusyNs > gStart.gpuBusyNs ? endGpuBusyNs - gStart.gpuBusyNs : 0;

    std::unordered_map<std::string, Aggregate> merged;
    for (Site *site = gSites.load(std::memory_order_acquire); site != nullptr; site = site->next)
    {
        const std::string key = std::string(site->category) + "\x1f" + site->name;
        Aggregate &agg        = merged[key];
        agg.category          = site->category;
        agg.name              = site->name;
        agg.calls += site->calls.load(std::memory_order_relaxed);
        agg.inclusiveNs += site->inclusiveNs.load(std::memory_order_relaxed);
        agg.selfNs += site->selfNs.load(std::memory_order_relaxed);
    }

    std::vector<Aggregate> aggregates;
    aggregates.reserve(merged.size());
    for (auto &it : merged)
    {
        if (it.second.calls > 0)
        {
            aggregates.push_back(it.second);
        }
    }

    // 按 self 时间汇总每个类别（exclusive 归属，避免嵌套重复计算）。
    std::unordered_map<std::string, uint64_t> categorySelfNs;
    for (const Aggregate &agg : aggregates)
    {
        categorySelfNs[agg.category] += agg.selfNs;
    }

    int topCount = 40;
    if (const char *topEnv = getenv("ANGLE_PERF_TOP"))
    {
        const int parsed = atoi(topEnv);
        if (parsed > 0)
        {
            topCount = parsed;
        }
    }

    ReportOut out;
    const char *path = getenv("ANGLE_PERF_REPORT");
    if (path != nullptr && path[0] != '\0' && strcmp(path, "1") != 0 && strcmp(path, "stderr") != 0)
    {
        out.file = fopen(path, "w");
    }

    const double wallMs = Ms(wallNs);
    const auto pct = [](uint64_t part, uint64_t total) -> double {
        return total == 0 ? 0.0 : 100.0 * static_cast<double>(part) / static_cast<double>(total);
    };

    ReportPrint(out, "\n========== ANGLE ReleaseBenchmark summary ==========\n");
    ReportPrint(out, "Wall time : %.3f ms (%.3f s)\n", wallMs, wallMs / 1000.0);
    ReportPrint(out, "CPU time  : user %.3f ms, sys %.3f ms, total %.3f ms (%.1f%% of wall)\n",
            Ms(userNs), Ms(sysNs), Ms(cpuNs), pct(cpuNs, wallNs));
    char rssBuf[64], peakBuf[64], vmBuf[64];
    FormatBytes(endMem.rssBytes, rssBuf, sizeof(rssBuf));
    FormatBytes(endMem.peakRssBytes, peakBuf, sizeof(peakBuf));
    FormatBytes(endMem.vmSizeBytes, vmBuf, sizeof(vmBuf));
    ReportPrint(out, "Memory    : RSS %s, peak(VmHWM) %s, VmSize %s, threads %llu\n", rssBuf, peakBuf,
            vmBuf, static_cast<unsigned long long>(endMem.threads));
    ReportPrint(out, "GPU       : busy %.3f ms (%.1f%% of wall, drm fdinfo)\n", Ms(gpuBusyNs),
            pct(gpuBusyNs, wallNs));

    // GPU 同步等待耗时（Vulkan fence/staging buffer 等阻塞，来自 VulkanSync 类别）。
    uint64_t syncWaitNs = 0;
    for (const Aggregate &agg : aggregates)
    {
        if (agg.category == std::string("VulkanSync"))
        {
            syncWaitNs += agg.inclusiveNs;
        }
    }
    ReportPrint(out, "GPU sync  : wait %.3f ms (%.1f%% of wall)\n", Ms(syncWaitNs), pct(syncWaitNs, wallNs));

    ReportPrint(out, "\n--- Counters ---\n");
    std::unordered_map<std::string, uint64_t> counterSums;
    for (Counter *counter = gCounters.load(std::memory_order_acquire); counter != nullptr;
         counter = counter->next)
    {
        counterSums[counter->name] += counter->value.load(std::memory_order_relaxed);
    }
    std::vector<std::pair<std::string, uint64_t>> counters(counterSums.begin(), counterSums.end());
    std::sort(counters.begin(), counters.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    if (counters.empty())
    {
        ReportPrint(out, "  (none)\n");
    }
    else
    {
        for (const auto &it : counters)
        {
            ReportPrint(out, "  %-36s %llu\n", it.first.c_str(),
                    static_cast<unsigned long long>(it.second));
        }
    }

    ReportPrint(out, "\n--- Category breakdown (self/exclusive time) ---\n");
    std::vector<std::pair<std::string, uint64_t>> categoryList;
    for (const auto &it : categorySelfNs)
    {
        categoryList.push_back(it);
    }
    std::sort(categoryList.begin(), categoryList.end(),
              [](const auto &a, const auto &b) { return a.second > b.second; });
    for (const auto &it : categoryList)
    {
        ReportPrint(out, "  %-14s self %10.3f ms (%5.1f%% of wall)\n", it.first.c_str(),
                Ms(it.second), pct(it.second, wallNs));
    }

    std::sort(aggregates.begin(), aggregates.end(), [](const Aggregate &a, const Aggregate &b) {
        return a.inclusiveNs > b.inclusiveNs;
    });
    ReportPrint(out, "\n--- Top scopes by inclusive time (top %d) ---\n", topCount);
    ReportPrint(out, "  %-11s %-44s %10s %12s %12s %8s\n", "Category", "Scope", "Calls", "Incl(ms)",
            "Self(ms)", "Incl%");
    const size_t limit = std::min<size_t>(aggregates.size(), static_cast<size_t>(topCount));
    for (size_t i = 0; i < limit; ++i)
    {
        const Aggregate &agg = aggregates[i];
        ReportPrint(out, "  %-11s %-44s %10llu %12.3f %12.3f %7.1f%%\n", agg.category.c_str(),
                agg.name.c_str(), static_cast<unsigned long long>(agg.calls), Ms(agg.inclusiveNs),
                Ms(agg.selfNs), pct(agg.inclusiveNs, wallNs));
    }

    std::sort(aggregates.begin(), aggregates.end(), [](const Aggregate &a, const Aggregate &b) {
        return a.selfNs > b.selfNs;
    });
    ReportPrint(out, "\n--- Top scopes by self time (top %d) ---\n", topCount);
    ReportPrint(out, "  %-11s %-44s %10s %12s %12s\n", "Category", "Scope", "Calls", "Self(ms)",
            "Per call(us)");
    for (size_t i = 0; i < limit; ++i)
    {
        const Aggregate &agg = aggregates[i];
        const double perCallUs =
            agg.calls == 0 ? 0.0 : Ms(agg.selfNs) * 1000.0 / static_cast<double>(agg.calls);
        ReportPrint(out, "  %-11s %-44s %10llu %12.3f %12.2f\n", agg.category.c_str(),
                agg.name.c_str(), static_cast<unsigned long long>(agg.calls), Ms(agg.selfNs),
                perCallUs);
    }
    ReportPrint(out, "====================================================\n");
    if (out.file != nullptr)
    {
        fflush(out.file);
        fclose(out.file);
    }
    else
    {
        fflush(stderr);
    }
}

}  // namespace perf
}  // namespace angle

#endif  // defined(ANGLE_ENABLE_PERF_BENCHMARK)
