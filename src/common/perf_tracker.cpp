//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// perf_tracker: PERF_TRACK performance tracker implementation.
//
// Built into libANGLE_perfTracker.so, dlopen()ed by libGLESv2_angle.so.
// Statically links the Perfetto SDK and uses the RenderDoc in-app API.
//

#include "common/perf_tracker.h"

#if defined(ANGLE_ENABLE_PERF_TRACK)

#include "common/perf_tracker_api.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <time.h>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__) || defined(__ANDROID__) || defined(__APPLE__)
#    include <dlfcn.h>
#endif

#if defined(__linux__) || defined(__ANDROID__)
#    include <dirent.h>
#    include <sys/resource.h>
#elif defined(__unix__) || defined(__APPLE__)
#    include <sys/resource.h>
#endif

#if defined(ANGLE_PERF_USE_RENDERDOC) && \
    (defined(ANGLE_PLATFORM_ANDROID) || defined(ANGLE_PLATFORM_LINUX) || \
     defined(ANGLE_PLATFORM_WINDOWS))
#    include "renderdoc_app.h"
#endif

#if defined(ANGLE_PERF_USE_PERFETTO)
#    include "perfetto.h"

PERFETTO_DEFINE_CATEGORIES(perfetto::Category("angle.perf"),
                           perfetto::Category("angle.frame"));
PERFETTO_TRACK_EVENT_STATIC_STORAGE();
#endif

#if defined(ANGLE_PLATFORM_ANDROID)
#    include <android/log.h>
#endif

namespace
{

// ---- ANGLE_PERF_REPORT path resolution (text report + perfetto trace) ----
bool PathIsDir(const std::string &path)
{
    struct stat st = {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool EndsWith(const std::string &s, char c)
{
    return !s.empty() && s.back() == c;
}

void MkdirP(const std::string &dir)
{
    if (dir.empty())
    {
        return;
    }
    std::string current;
    for (size_t i = 0; i < dir.size(); ++i)
    {
        current.push_back(dir[i]);
        if (dir[i] == '/' || i + 1 == dir.size())
        {
            if (current.size() > 1 && current.back() != ':')
            {
                mkdir(current.c_str(), 0755);
            }
        }
    }
}

void TrackerLog(const char *fmt, ...)
{
    char buffer[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
#if defined(ANGLE_PLATFORM_ANDROID)
    __android_log_print(ANDROID_LOG_INFO, "ANGLE_PERF", "%s", buffer);
#else
    fprintf(stderr, "[ANGLE_PERF] %s\n", buffer);
#endif
}

std::string DefaultReportPath()
{
#if defined(ANGLE_PLATFORM_ANDROID)
    // FCL sets HOME to its log directory (/storage/emulated/0/FCL/log).  Falling back to TMPDIR
    // keeps the report inside the app sandbox when HOME is not available.
    const char *home = getenv("HOME");
    if (home != nullptr && home[0] != '\0')
    {
        std::string path(home);
        if (!EndsWith(path, '/'))
        {
            path.push_back('/');
        }
        return path + "angle_perf_report.txt";
    }
    const char *tmpDir = getenv("TMPDIR");
    if (tmpDir != nullptr && tmpDir[0] != '\0')
    {
        std::string path(tmpDir);
        if (!EndsWith(path, '/'))
        {
            path.push_back('/');
        }
        return path + "angle_perf_report.txt";
    }
    return "/sdcard/angle_perf_report.txt";
#else
    return std::string();
#endif
}

bool PerfettoDisabled()
{
    // Perfetto is opt-in.  Its in-process backend can crash or log noisy Android property
    // failures during startup; the pure text report does not depend on it.
    const char *pf = getenv("ANGLE_PERF_PERFETTO");
    if (pf == nullptr)
    {
        return true;
    }
    return !(strcmp(pf, "1") == 0 || strcmp(pf, "on") == 0 || strcmp(pf, "true") == 0);
}

struct ReportPaths
{
    std::string text;
    std::string perfetto;
    bool textToStderr = false;
};

ReportPaths ResolveReportPaths()
{
    ReportPaths paths;
    const char *env        = getenv("ANGLE_PERF_REPORT");
    const bool explicitRep = env != nullptr && env[0] != '\0';
    if (explicitRep && (strcmp(env, "1") == 0 || strcmp(env, "stderr") == 0))
    {
        paths.textToStderr = true;
        if (!PerfettoDisabled())
        {
            paths.perfetto = "angle_perfetto_trace.pftrace";
        }
        return paths;
    }

    std::string raw;
    if (explicitRep)
    {
        raw = env;
    }
    else
    {
        raw = DefaultReportPath();
        if (raw.empty())
        {
            paths.textToStderr = true;
            if (!PerfettoDisabled())
            {
                paths.perfetto = "angle_perfetto_trace.pftrace";
            }
            return paths;
        }
    }

    const bool asDir = PathIsDir(raw) || EndsWith(raw, '/');
    if (asDir)
    {
        if (!EndsWith(raw, '/'))
        {
            raw.push_back('/');
        }
        MkdirP(raw);
        paths.text     = raw + "angle_perf_report.txt";
        paths.perfetto = raw + "angle_perfetto_trace.pftrace";
    }
    else
    {
        const size_t slash = raw.find_last_of('/');
        if (slash != std::string::npos)
        {
            MkdirP(raw.substr(0, slash));
        }
        paths.text     = raw;
        paths.perfetto = raw + ".pftrace";
    }

    if (PerfettoDisabled())
    {
        paths.perfetto.clear();
    }
    return paths;
}

// ---- Perfetto SDK session (in-process backend, output into ANGLE_PERF_REPORT) ----
#if defined(ANGLE_PERF_USE_PERFETTO)
std::unique_ptr<perfetto::TracingSession> gTracingSession;
int gPerfettoFd = -1;
std::once_flag gPerfettoInitFlag;

void StartPerfettoIfConfigured()
{
    std::call_once(gPerfettoInitFlag, []() {
        ReportPaths paths = ResolveReportPaths();
        if (paths.perfetto.empty())
        {
            return;
        }
        int fd = open(paths.perfetto.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (fd < 0)
        {
            return;
        }
        perfetto::TracingInitArgs args;
        args.backends = perfetto::kInProcessBackend;
        perfetto::Tracing::Initialize(args);
        perfetto::TrackEvent::Register();

        perfetto::TraceConfig cfg;
        cfg.add_buffers()->set_size_kb(64 * 1024);
        auto *ds = cfg.add_data_sources();
        ds->mutable_config()->set_name("track_event");
        gTracingSession = perfetto::Tracing::NewTrace();
        gTracingSession->Setup(cfg, fd);
        gTracingSession->StartBlocking();
        gPerfettoFd = fd;
    });
}

void StopPerfetto()
{
    if (gTracingSession)
    {
        gTracingSession->StopBlocking();
        gTracingSession.reset();
    }
    if (gPerfettoFd >= 0)
    {
        close(gPerfettoFd);
        gPerfettoFd = -1;
    }
}

#else
void StartPerfettoIfConfigured() {}
void StopPerfetto() {}
#endif

// ---- RenderDoc in-app API (optional, only attached on request) ----
#if defined(ANGLE_PERF_USE_RENDERDOC) && \
    (defined(ANGLE_PLATFORM_ANDROID) || defined(ANGLE_PLATFORM_LINUX) || \
     defined(ANGLE_PLATFORM_WINDOWS))
RENDERDOC_API_1_1_2 *gRenderDocApi = nullptr;
#    if defined(ANGLE_PLATFORM_ANDROID)
const char *const kRenderDocLibraries[] = {"libVkLayer_GLES_RenderDoc.so", "librenderdoc.so",
                                            nullptr};
#    elif defined(ANGLE_PLATFORM_WINDOWS)
const char *const kRenderDocLibraries[] = {"renderdoc.dll", "librenderdoc.dll", nullptr};
#    else
const char *const kRenderDocLibraries[] = {"librenderdoc.so", "librenderdoc.so.1", nullptr};
#    endif
bool gRenderDocEnabled = false;
bool gRenderDocRequested = false;
uint64_t gRenderDocInterval = 120;
uint64_t gRenderDocFrameIndex = 0;
bool gRenderDocCapturing = false;
std::mutex gRenderDocReportMutex;
std::string gRenderDocCapturePath;
std::once_flag gRenderDocInitFlag;

void InitRenderDocIfConfigured()
{
    std::call_once(gRenderDocInitFlag, []() {
        const char *env = getenv("ANGLE_PERF_RENDERDOC");
        if (env == nullptr || env[0] == '\0' || strcmp(env, "0") == 0 || strcmp(env, "off") == 0)
        {
            return;
        }
        gRenderDocRequested = true;
        if (const char *interval = getenv("ANGLE_PERF_RENDERDOC_FRAME"))
        {
            const long parsed = strtol(interval, nullptr, 10);
            if (parsed > 0)
            {
                gRenderDocInterval = static_cast<uint64_t>(parsed);
            }
        }
#if defined(__linux__) || defined(__ANDROID__)
        for (int i = 0; kRenderDocLibraries[i] != nullptr; ++i)
        {
            // Prefer an already-injected layer (launched via renderdoc/qrenderdoc or
            // debug.vulkan.layers); only fall back to loading it ourselves.
            void *handle = dlopen(kRenderDocLibraries[i], RTLD_NOW | RTLD_NOLOAD);
            if (handle == nullptr)
            {
                handle = dlopen(kRenderDocLibraries[i], RTLD_NOW | RTLD_LOCAL);
            }
            if (handle == nullptr)
            {
                continue;
            }
            void *getApi = dlsym(handle, "RENDERDOC_GetAPI");
            if (getApi == nullptr)
            {
                continue;
            }
            void *api = nullptr;
            auto fn   = reinterpret_cast<pRENDERDOC_GetAPI>(getApi);
            if (fn(eRENDERDOC_API_Version_1_1_2, &api) == 1 && api != nullptr)
            {
                gRenderDocApi     = static_cast<RENDERDOC_API_1_1_2 *>(api);
                gRenderDocEnabled = true;
                if (const char *tmpl = getenv("ANGLE_PERF_RENDERDOC_PATH"))
                {
                    if (tmpl[0] != '\0' && gRenderDocApi->SetCaptureFilePathTemplate != nullptr)
                    {
                        gRenderDocApi->SetCaptureFilePathTemplate(tmpl);
                    }
                }
                break;
            }
        }
#endif
    });
}

void RenderDocFrameBegin()
{
    if (!gRenderDocEnabled || gRenderDocApi == nullptr)
    {
        return;
    }
    if (gRenderDocCapturing)
    {
        const bool ok = gRenderDocApi->EndFrameCapture(nullptr, nullptr) != 0;
        gRenderDocCapturing = false;
        if (ok && gRenderDocApi->GetNumCaptures != nullptr && gRenderDocApi->GetCapture != nullptr)
        {
            const uint32_t count = gRenderDocApi->GetNumCaptures();
            if (count > 0)
            {
                uint32_t pathLen = 0;
                if (gRenderDocApi->GetCapture(count - 1, nullptr, &pathLen, nullptr) != 0 &&
                    pathLen > 0)
                {
                    std::string path(pathLen, '\0');
                    if (gRenderDocApi->GetCapture(count - 1, path.data(), &pathLen, nullptr) != 0)
                    {
                        path.resize(strlen(path.c_str()));
                        std::lock_guard<std::mutex> lock(gRenderDocReportMutex);
                        gRenderDocCapturePath = path;
                    }
                }
            }
        }
    }
    ++gRenderDocFrameIndex;
    if (gRenderDocInterval > 0 && (gRenderDocFrameIndex % gRenderDocInterval) == 0)
    {
        gRenderDocApi->StartFrameCapture(nullptr, nullptr);
        gRenderDocCapturing = true;
    }
}

void RenderDocShutdown()
{
    if (gRenderDocEnabled && gRenderDocApi != nullptr && gRenderDocCapturing)
    {
        gRenderDocApi->EndFrameCapture(nullptr, nullptr);
        gRenderDocCapturing = false;
    }
}
#else
bool gRenderDocEnabled = false;
bool gRenderDocRequested = false;
uint64_t gRenderDocInterval = 120;
void InitRenderDocIfConfigured() {}
void RenderDocFrameBegin() {}
void RenderDocShutdown() {}
#endif

// ---- 1-second FPS detection, modeled after egl_bridge.c calculateFPS() ----
struct FpsWindow
{
    int64_t second = 0;
    uint32_t frames = 0;
};

std::mutex &FpsMutex()
{
    static std::mutex *m = new std::mutex();
    return *m;
}

std::vector<FpsWindow> &FpsWindows()
{
    static std::vector<FpsWindow> *v = new std::vector<FpsWindow>();
    return *v;
}

int64_t gFpsCurrentSecond = 0;
uint32_t gFpsCurrentFrames = 0;
std::atomic<uint64_t> gTotalFrames{0};

void RecordFpsFrame()
{
    gTotalFrames.fetch_add(1, std::memory_order_relaxed);
    const int64_t now = static_cast<int64_t>(time(nullptr));
    std::lock_guard<std::mutex> lock(FpsMutex());
    if (now != gFpsCurrentSecond)
    {
        if (gFpsCurrentSecond != 0)
        {
            FpsWindows().push_back({gFpsCurrentSecond, gFpsCurrentFrames});
            if (FpsWindows().size() > 3600)
            {
                FpsWindows().erase(FpsWindows().begin());
            }
        }
        gFpsCurrentSecond = now;
        gFpsCurrentFrames = 0;
    }
    ++gFpsCurrentFrames;
}

}  // namespace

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

// Logical self-time groups used for per-frame budget breakdown. Self times of nested scopes are
// disjoint, so summing group self deltas over a frame interval partitions the time the thread
// spent inside instrumented scopes; the rest of the interval is uninstrumented code / app code.
enum PerfGroup
{
    kGroupFrontend = 0,
    kGroupValidation,
    kGroupGLEntry,
    kGroupEGLWrapper,
    kGroupVkDrawState,
    kGroupVkDirtyBit,
    kGroupVkProgram,
    kGroupVkRenderPass,
    kGroupVkSubmit,
    kGroupVkSurfacePresent,
    kGroupGpuSyncWait,
    kGroupVkTexture,
    kGroupGLBackend,
    kGroupGLNativeSwap,
    kGroupTailCall,
    kGroupOther,
    kGroupCount
};

const char *GroupName(uint32_t g)
{
    switch (g)
    {
        case kGroupFrontend:        return "Frontend(self)";
        case kGroupValidation:      return "Validation(self)";
        case kGroupGLEntry:         return "GLEntry residual(self)";
        case kGroupEGLWrapper:      return "EGL wrapper residual(self)";
        case kGroupVkDrawState:     return "VK draw/state/setup(self)";
        case kGroupVkDirtyBit:      return "VK dirty bits(self)";
        case kGroupVkProgram:       return "VK program/desc/uniform(self)";
        case kGroupVkRenderPass:    return "VK renderPass/beginEnd(self)";
        case kGroupVkSubmit:        return "VK queueSubmit(self)";
        case kGroupVkSurfacePresent:return "VK surface/present residual(self)";
        case kGroupGpuSyncWait:     return "GPU sync/acquire/fence(self)";
        case kGroupVkTexture:       return "VK texture upload(self)";
        case kGroupGLBackend:       return "GL backend draw/buffer/tex(self)";
        case kGroupGLNativeSwap:    return "GL native eglSwapBuffers";
        case kGroupTailCall:        return "TailCall residual(self)";
        default:                    return "Other unmapped(self)";
    }
}

uint8_t CategoryToGroup(const char *category)
{
    if (strcmp(category, "Frontend") == 0 || strcmp(category, "Translator") == 0)
        return kGroupFrontend;
    if (strcmp(category, "Validation") == 0) return kGroupValidation;
    if (strcmp(category, "GLEntry") == 0) return kGroupGLEntry;
    if (strcmp(category, "EGL") == 0) return kGroupEGLWrapper;
    if (strcmp(category, "BackendVk") == 0) return kGroupVkDrawState;
    if (strcmp(category, "DirtyBit") == 0) return kGroupVkDirtyBit;
    if (strcmp(category, "ProgramVk") == 0) return kGroupVkProgram;
    if (strcmp(category, "RenderPass") == 0 || strcmp(category, "RenderPassFlush") == 0)
        return kGroupVkRenderPass;
    if (strcmp(category, "VulkanSubmit") == 0) return kGroupVkSubmit;
    if (strcmp(category, "SurfaceSwap") == 0 || strcmp(category, "PresentDetail") == 0)
        return kGroupVkSurfacePresent;
    if (strcmp(category, "VulkanSync") == 0) return kGroupGpuSyncWait;
    if (strcmp(category, "TextureVk") == 0) return kGroupVkTexture;
    if (strcmp(category, "BackendGL") == 0 || strcmp(category, "BackendGLDetail") == 0)
        return kGroupGLBackend;
    if (strcmp(category, "GLSwap") == 0) return kGroupGLNativeSwap;
    if (strcmp(category, "TailCall") == 0) return kGroupTailCall;
    return kGroupOther;
}

thread_local uint64_t tGroupSelfNs[kGroupCount];

constexpr uint32_t kHistBuckets = 121;  // 1 ms per bucket: [0..119] ms, bucket 120 = >=120 ms

struct ThreadFrameRecord
{
    std::thread::id tid;
    std::string backendTag;
    uint64_t intervals     = 0;
    uint64_t intervalSumNs = 0;
    uint64_t intervalMinNs = UINT64_MAX;
    uint64_t intervalMaxNs = 0;
    uint64_t swapDurSumNs  = 0;
    uint64_t hist[kHistBuckets] = {0};
    uint64_t groupSelfNs[kGroupCount] = {0};
};

std::mutex &FrameMutex()
{
    static std::mutex *m = new std::mutex();
    return *m;
}

std::vector<ThreadFrameRecord *> &FrameRecords()
{
    static std::vector<ThreadFrameRecord *> *records = new std::vector<ThreadFrameRecord *>();
    return *records;
}

thread_local ThreadFrameRecord *tFrameRec = nullptr;
thread_local bool tHasPrevSwap            = false;
thread_local uint64_t tPrevSwapStartNs    = 0;
thread_local uint64_t tPrevSwapDurNs      = 0;
thread_local uint64_t tPrevGroupSelfNs[kGroupCount] = {0};

double PercentileMs(const ThreadFrameRecord &rec, double q)
{
    if (rec.intervals == 0)
    {
        return 0.0;
    }
    const uint64_t target = static_cast<uint64_t>(q * static_cast<double>(rec.intervals));
    uint64_t acc          = 0;
    for (uint32_t i = 0; i < kHistBuckets; ++i)
    {
        acc += rec.hist[i];
        if (acc > target || i + 1 == kHistBuckets)
        {
            return i >= 120 ? 120.0 : static_cast<double>(i) + 0.5;
        }
    }
    return 120.0;
}

std::atomic<Site *> gSites{nullptr};

// Per-thread scope accumulators. Each Site gets a global slot; each thread writes its own pages
// without cross-thread atomic RMWs or cache-line contention. Report() aggregates all pages.
constexpr size_t kSitesPerPage = 64;
constexpr size_t kMaxSitePages = 256;
constexpr size_t kMaxTrackedSites = kSitesPerPage * kMaxSitePages;

struct ThreadSiteStats
{
    ThreadSiteStats()
    {
        for (auto &page : pages)
        {
            page.store(nullptr, std::memory_order_relaxed);
        }
    }
    std::atomic<std::atomic<uint64_t> *> pages[kMaxSitePages];
    ThreadSiteStats *next = nullptr;
};

std::mutex &SiteStatsMutex()
{
    static std::mutex *mutex = new std::mutex();
    return *mutex;
}

ThreadSiteStats *&SiteStatsHead()
{
    static ThreadSiteStats *head = nullptr;
    return head;
}

std::atomic<uint32_t> gNextSiteSlot{0};
thread_local ThreadSiteStats *tThreadSiteStats = nullptr;

ThreadSiteStats *GetThreadSiteStats()
{
    if (tThreadSiteStats != nullptr) [[likely]]
    {
        return tThreadSiteStats;
    }
    ThreadSiteStats *block = new ThreadSiteStats();
    {
        std::lock_guard<std::mutex> lock(SiteStatsMutex());
        block->next = SiteStatsHead();
        SiteStatsHead() = block;
    }
    tThreadSiteStats = block;
    return block;
}

std::atomic<uint64_t> *AllocateSitePage(ThreadSiteStats *block, size_t pageIndex)
{
    std::atomic<uint64_t> *page = new std::atomic<uint64_t>[kSitesPerPage * 3];
    for (size_t i = 0; i < kSitesPerPage * 3; ++i)
    {
        page[i].store(0, std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lock(SiteStatsMutex());
    std::atomic<uint64_t> *existing = block->pages[pageIndex].load(std::memory_order_acquire);
    if (existing != nullptr)
    {
        delete[] page;
        return existing;
    }
    block->pages[pageIndex].store(page, std::memory_order_release);
    return page;
}

void RecordSiteSample(Site *site, uint64_t inclNs, uint64_t selfNs)
{
    const uint32_t slot = site->slot.load(std::memory_order_relaxed);
    if (slot >= kMaxTrackedSites) [[unlikely]]
    {
        site->calls.fetch_add(1, std::memory_order_relaxed);
        site->inclusiveNs.fetch_add(inclNs, std::memory_order_relaxed);
        site->selfNs.fetch_add(selfNs, std::memory_order_relaxed);
        return;
    }
    ThreadSiteStats *block = GetThreadSiteStats();
    const size_t pageIndex  = slot / kSitesPerPage;
    std::atomic<uint64_t> *page = block->pages[pageIndex].load(std::memory_order_acquire);
    if (page == nullptr) [[unlikely]]
    {
        page = AllocateSitePage(block, pageIndex);
    }
    std::atomic<uint64_t> *entry = page + (slot % kSitesPerPage) * 3;
    entry[0].store(entry[0].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    entry[1].store(entry[1].load(std::memory_order_relaxed) + inclNs, std::memory_order_relaxed);
    entry[2].store(entry[2].load(std::memory_order_relaxed) + selfNs, std::memory_order_relaxed);
}

std::vector<std::array<uint64_t, 3>> CollectThreadSiteTotals()
{
    const size_t slotCount = std::min<size_t>(gNextSiteSlot.load(std::memory_order_relaxed),
                                              kMaxTrackedSites);
    std::vector<std::array<uint64_t, 3>> totals(slotCount, {0, 0, 0});
    std::lock_guard<std::mutex> lock(SiteStatsMutex());
    for (const ThreadSiteStats *block = SiteStatsHead(); block != nullptr; block = block->next)
    {
        for (size_t p = 0; p < kMaxSitePages && p * kSitesPerPage < slotCount; ++p)
        {
            const std::atomic<uint64_t> *page =
                block->pages[p].load(std::memory_order_acquire);
            if (page == nullptr)
            {
                continue;
            }
            const size_t limit = std::min(kSitesPerPage, slotCount - p * kSitesPerPage);
            for (size_t s = 0; s < limit; ++s)
            {
                auto &dst = totals[p * kSitesPerPage + s];
                dst[0] += page[s * 3 + 0].load(std::memory_order_relaxed);
                dst[1] += page[s * 3 + 1].load(std::memory_order_relaxed);
                dst[2] += page[s * 3 + 2].load(std::memory_order_relaxed);
            }
        }
    }
    return totals;
}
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

bool EnvDisabled()
{
    const char *env = getenv("ANGLE_PERF_ENABLE");
    if (env == nullptr || env[0] == '\0')
    {
        return false;
    }
    return strcmp(env, "0") == 0 || strcmp(env, "off") == 0 || strcmp(env, "false") == 0;
}

void ReportAtExit()
{
    gShuttingDown.store(true, std::memory_order_relaxed);
    Report();
    StopPerfetto();
    RenderDocShutdown();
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
        gEnabled.store(!EnvDisabled(), std::memory_order_relaxed);
        gStart.wallStartNs = NowNs();
        gStart.cpu         = ReadCpuTimes();
        gStart.mem         = ReadMemoryStats();
        gStart.gpuBusyNs   = ReadGpuBusyNs();
        std::atexit(ReportAtExit);
        StartPerfettoIfConfigured();
        InitRenderDocIfConfigured();

        const uint64_t intervalMs = PeriodicIntervalMs();
        const ReportPaths reportPaths = ResolveReportPaths();
        TrackerLog("perfTracker %s: report=%s, perfetto=%s, interval=%llums",
                   gEnabled.load(std::memory_order_relaxed) ? "enabled" : "disabled",
                   reportPaths.textToStderr ? "<logcat/stderr>" : reportPaths.text.c_str(),
                   reportPaths.perfetto.empty() ? "<off>" : reportPaths.perfetto.c_str(),
                   static_cast<unsigned long long>(intervalMs));
        if (gEnabled.load(std::memory_order_relaxed) && intervalMs > 0)
        {
            std::thread(PeriodicReportLoop, intervalMs).detach();
        }
    });
}

// Initialization is intentionally lazy (on first perf scope/counter/frame use) instead of
// running from a shared-library constructor.  Starting Perfetto/threads/atexit during dlopen
// can run before C++ static initialization completes and crash during library load.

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
    Site *site     = new Site();
    site->category = category;
    site->name     = name;
    site->group    = CategoryToGroup(category);
    site->slot.store(gNextSiteSlot.fetch_add(1, std::memory_order_relaxed),
                     std::memory_order_relaxed);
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

int ScopeBegin(Site *site)
{
    if (site == nullptr || !gEnabled.load(std::memory_order_relaxed))
    {
        return -1;
    }
    if (tDepth >= kMaxScopeDepth)
    {
        return -1;
    }
    const int token = tDepth;
    Frame &frame    = tFrames[token];
    frame.startNs   = NowNs();
    frame.childNs   = 0;
    frame.site      = site;
    ++tDepth;
#if defined(ANGLE_PERF_USE_PERFETTO)
    if (gTracingSession)
    {
        TRACE_EVENT_BEGIN("angle.perf", perfetto::DynamicString(site->name));
    }
#endif
    return token;
}

void ScopeEnd(int token)
{
    if (token < 0 || token >= tDepth)
    {
        return;
    }
    const uint64_t endNs = NowNs();
    Frame &frame         = tFrames[token];
    const uint64_t inclNs = endNs - frame.startNs;
    const uint64_t selfNs = inclNs >= frame.childNs ? inclNs - frame.childNs : 0;
    Site *site            = frame.site;

    RecordSiteSample(site, inclNs, selfNs);
    if (site->group < kGroupCount)
    {
        tGroupSelfNs[site->group] += selfNs;
    }

    if (token > 0)
    {
        tFrames[token - 1].childNs += inclNs;
    }
    tDepth = token;
#if defined(ANGLE_PERF_USE_PERFETTO)
    if (gTracingSession)
    {
        TRACE_EVENT_END("angle.perf");
    }
#endif
}

void FrameBegin(const char *backendTag)
{
    EnsureInit();
    const uint64_t startNs = NowNs();
    if (!gEnabled.load(std::memory_order_relaxed))
    {
        return;
    }

    RecordFpsFrame();
    RenderDocFrameBegin();
#if defined(ANGLE_PERF_USE_PERFETTO)
    if (gTracingSession)
    {
        TRACE_EVENT_INSTANT("angle.frame", perfetto::DynamicString(backendTag ? backendTag : ""));
    }
#endif

    if (tFrameRec == nullptr)
    {
        std::lock_guard<std::mutex> lock(FrameMutex());
        auto &records = FrameRecords();
        for (ThreadFrameRecord *rec : records)
        {
            if (rec->tid == std::this_thread::get_id())
            {
                tFrameRec = rec;
                break;
            }
        }
        if (tFrameRec == nullptr)
        {
            tFrameRec = new ThreadFrameRecord();
            tFrameRec->tid = std::this_thread::get_id();
            records.push_back(tFrameRec);
        }
    }

    if (tHasPrevSwap)
    {
        const uint64_t intervalNs =
            startNs > tPrevSwapStartNs ? startNs - tPrevSwapStartNs : 0;
        uint64_t curGroupSelf[kGroupCount];
        for (uint32_t g = 0; g < kGroupCount; ++g)
        {
            curGroupSelf[g] = tGroupSelfNs[g];
        }
        {
            std::lock_guard<std::mutex> lock(FrameMutex());
            ThreadFrameRecord *rec = tFrameRec;
            if (rec->backendTag != backendTag)
            {
                rec->backendTag = backendTag ? backendTag : "";
            }
            rec->intervals++;
            rec->intervalSumNs += intervalNs;
            rec->intervalMinNs = std::min(rec->intervalMinNs, intervalNs);
            rec->intervalMaxNs = std::max(rec->intervalMaxNs, intervalNs);
            rec->swapDurSumNs += tPrevSwapDurNs;
            uint64_t bucket = intervalNs / 1000000ull;
            if (bucket >= kHistBuckets)
            {
                bucket = kHistBuckets - 1;
            }
            rec->hist[bucket]++;
            for (uint32_t g = 0; g < kGroupCount; ++g)
            {
                const uint64_t delta =
                    curGroupSelf[g] >= tPrevGroupSelfNs[g] ? curGroupSelf[g] - tPrevGroupSelfNs[g] : 0;
                rec->groupSelfNs[g] += delta;
            }
        }
    }

    for (uint32_t g = 0; g < kGroupCount; ++g)
    {
        tPrevGroupSelfNs[g] = tGroupSelfNs[g];
    }
    tPrevSwapStartNs = startNs;
    tHasPrevSwap     = true;
}

void FrameEnd()
{
    if (gEnabled.load(std::memory_order_relaxed))
    {
        const uint64_t endNs = NowNs();
        tPrevSwapDurNs       = endNs > tPrevSwapStartNs ? endNs - tPrevSwapStartNs : 0;
    }
}

uint64_t SnapshotSignature()
{
    const auto threadTotals = CollectThreadSiteTotals();
    uint64_t hash           = 1469598103934665603ull;
    for (Site *site = gSites.load(std::memory_order_acquire); site != nullptr; site = site->next)
    {
        uint64_t calls = site->calls.load(std::memory_order_relaxed);
        uint64_t incl  = site->inclusiveNs.load(std::memory_order_relaxed);
        uint64_t self  = site->selfNs.load(std::memory_order_relaxed);
        const uint32_t slot = site->slot.load(std::memory_order_relaxed);
        if (slot < threadTotals.size())
        {
            calls += threadTotals[slot][0];
            incl += threadTotals[slot][1];
            self += threadTotals[slot][2];
        }
        hash ^= calls;
        hash *= 1099511628211ull;
        hash ^= incl;
        hash *= 1099511628211ull;
        hash ^= self;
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
    EnsureInit();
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

    const auto threadTotals = CollectThreadSiteTotals();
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
        const uint32_t slot = site->slot.load(std::memory_order_relaxed);
        if (slot < threadTotals.size())
        {
            agg.calls += threadTotals[slot][0];
            agg.inclusiveNs += threadTotals[slot][1];
            agg.selfNs += threadTotals[slot][2];
        }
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
    const ReportPaths reportPaths = ResolveReportPaths();
    if (!reportPaths.textToStderr && !reportPaths.text.empty())
    {
        out.file = fopen(reportPaths.text.c_str(), "w");
        if (out.file == nullptr)
        {
            const int openError = errno;
            TrackerLog("failed to open report file '%s': %s", reportPaths.text.c_str(),
                       strerror(openError));
        }
    }

    const double wallMs = Ms(wallNs);
    const auto pct = [](uint64_t part, uint64_t total) -> double {
        return total == 0 ? 0.0 : 100.0 * static_cast<double>(part) / static_cast<double>(total);
    };

    uint64_t totalIntervals = 0;
    {
        std::lock_guard<std::mutex> flock(FrameMutex());
        for (const ThreadFrameRecord *rec : FrameRecords())
        {
            totalIntervals += rec->intervals;
        }
    }

    ReportPrint(out, "\n========== ANGLE PerfTrack summary (perfetto + renderdoc) ==========\n");
    ReportPrint(out, "Report    : %s\n",
                reportPaths.textToStderr ? "<logcat/stderr>" : reportPaths.text.c_str());
    ReportPrint(out, "Wall time : %.3f ms (%.3f s)\n", wallMs, wallMs / 1000.0);
    if (totalIntervals > 0)
    {
        uint64_t intervalSumNs = 0;
        {
            std::lock_guard<std::mutex> flock(FrameMutex());
            for (const ThreadFrameRecord *rec : FrameRecords())
            {
                intervalSumNs += rec->intervalSumNs;
            }
        }
        const double avgFps = intervalSumNs > 0
                                  ? static_cast<double>(totalIntervals) * 1e9 / intervalSumNs
                                  : 0.0;
        ReportPrint(out, "FPS (avg): %.2f over %llu frame intervals (avg frame %.3f ms)\n", avgFps,
                    static_cast<unsigned long long>(totalIntervals),
                    Ms(intervalSumNs) / static_cast<double>(totalIntervals));
    }
    {
        // egl_bridge.c style frame detection: one-second buckets, FPS = frames in that second.
        std::lock_guard<std::mutex> lock(FpsMutex());
        std::vector<FpsWindow> windows = FpsWindows();
        if (gFpsCurrentSecond != 0)
        {
            windows.push_back({gFpsCurrentSecond, gFpsCurrentFrames});
        }
        if (!windows.empty())
        {
            double sumFps = 0.0;
            uint32_t minFps = UINT32_MAX;
            uint32_t maxFps = 0;
            for (const FpsWindow &w : windows)
            {
                sumFps += static_cast<double>(w.frames);
                minFps = std::min(minFps, w.frames);
                maxFps = std::max(maxFps, w.frames);
            }
            const double avgFps = sumFps / static_cast<double>(windows.size());
            ReportPrint(out,
                        "FPS (1s window): avg %.2f, min %u, max %u, last %u, samples %zu, "
                        "frames %llu\n",
                        avgFps, minFps, maxFps, windows.back().frames, windows.size(),
                        static_cast<unsigned long long>(gTotalFrames.load(std::memory_order_relaxed)));
        }
    }
#if defined(ANGLE_PERF_USE_PERFETTO)
    if (!reportPaths.perfetto.empty())
    {
        ReportPrint(out, "Perfetto trace: %s\n", reportPaths.perfetto.c_str());
    }
#else
    ReportPrint(out, "Perfetto: not compiled in (text report only)\n");
#endif
#if defined(ANGLE_PERF_USE_RENDERDOC) && \
    (defined(ANGLE_PLATFORM_ANDROID) || defined(ANGLE_PLATFORM_LINUX) || \
     defined(ANGLE_PLATFORM_WINDOWS))
    if (gRenderDocEnabled)
    {
        ReportPrint(out, "RenderDoc: attached, capture every %llu frames\n",
                    static_cast<unsigned long long>(gRenderDocInterval));
        std::lock_guard<std::mutex> lock(gRenderDocReportMutex);
        if (!gRenderDocCapturePath.empty())
        {
            ReportPrint(out, "RenderDoc last capture: %s\n", gRenderDocCapturePath.c_str());
        }
    }
    else if (gRenderDocRequested)
    {
        ReportPrint(out,
                    "RenderDoc: requested but layer not loaded (launch the app via "
                    "qrenderdoc/renderdoccmd or set debug.vulkan.layers)\n");
    }
#else
    ReportPrint(out, "RenderDoc: not compiled in (text report only)\n");
#endif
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
            if (totalIntervals > 0)
            {
                ReportPrint(out, "  %-36s %12llu  (%.2f/frame)\n", it.first.c_str(),
                            static_cast<unsigned long long>(it.second),
                            static_cast<double>(it.second) / static_cast<double>(totalIntervals));
            }
            else
            {
                ReportPrint(out, "  %-36s %12llu\n", it.first.c_str(),
                            static_cast<unsigned long long>(it.second));
            }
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

    ReportPrint(out, "\n--- Frame rate & per-frame budget (on swap-calling threads) ---\n");
    std::vector<ThreadFrameRecord *> frameSnapshot;
    {
        std::lock_guard<std::mutex> flock(FrameMutex());
        for (const ThreadFrameRecord *rec : FrameRecords())
        {
            if (rec->intervals > 0)
            {
                // Copy snapshot (strings included) for lock-free printing below.
                ThreadFrameRecord *copy = new ThreadFrameRecord(*rec);
                frameSnapshot.push_back(copy);
            }
        }
    }
    std::sort(frameSnapshot.begin(), frameSnapshot.end(),
              [](const ThreadFrameRecord *a, const ThreadFrameRecord *b) {
                  return a->intervalSumNs > b->intervalSumNs;
              });
    for (const ThreadFrameRecord *rec : frameSnapshot)
    {
        const double frames = static_cast<double>(rec->intervals);
        const double avgFrameMs = Ms(rec->intervalSumNs) / frames;
        const double fps = rec->intervalSumNs > 0
                               ? static_cast<double>(rec->intervals) * 1e9 / rec->intervalSumNs
                               : 0.0;
        auto bucketPct = [&](uint32_t lo, uint32_t hiExcl) {
            uint64_t c = 0;
            for (uint32_t i = lo; i < hiExcl && i < kHistBuckets; ++i)
            {
                c += rec->hist[i];
            }
            return pct(c, rec->intervals);
        };
        ReportPrint(out, "Backend [%s] intervals=%llu span=%.3f s  AVG FPS=%.2f  avg frame=%.3f ms\n",
                    rec->backendTag.c_str(), static_cast<unsigned long long>(rec->intervals),
                    Ms(rec->intervalSumNs) / 1000.0, fps, avgFrameMs);
        ReportPrint(out,
                    "  frame ms: min %.2f P50 %.2f P90 %.2f P95 %.2f P99 %.2f max %.2f | "
                    "<=16.7ms %.1f%% <=33.3ms %.1f%% <=50ms %.1f%% >50ms %.1f%%\n",
                    Ms(rec->intervalMinNs), PercentileMs(*rec, 0.50), PercentileMs(*rec, 0.90),
                    PercentileMs(*rec, 0.95), PercentileMs(*rec, 0.99), Ms(rec->intervalMaxNs),
                    bucketPct(0, 17), bucketPct(0, 34), bucketPct(0, 51),
                    100.0 - bucketPct(0, 51));
        ReportPrint(out, "  prev swap call avg=%.3f ms/f, between swaps avg=%.3f ms/f\n",
                    Ms(rec->swapDurSumNs) / frames,
                    std::max(0.0, avgFrameMs - Ms(rec->swapDurSumNs) / frames));

        uint64_t groupSumNs = 0;
        uint64_t frontNs = 0, backNs = 0;
        for (uint32_t g = 0; g < kGroupCount; ++g)
        {
            groupSumNs += rec->groupSelfNs[g];
            if (g == kGroupFrontend || g == kGroupValidation || g == kGroupGLEntry ||
                g == kGroupEGLWrapper)
            {
                frontNs += rec->groupSelfNs[g];
            }
            if (g >= kGroupVkDrawState && g <= kGroupGLBackend)
            {
                backNs += rec->groupSelfNs[g];
            }
            const double avgMs = Ms(rec->groupSelfNs[g]) / frames;
            if (avgMs >= 0.005)
            {
                ReportPrint(out, "    %-32s %8.3f ms/f (%5.1f%% of frame)\n", GroupName(g), avgMs,
                            pct(rec->groupSelfNs[g], rec->intervalSumNs));
            }
        }
        const double trackedMs   = Ms(groupSumNs) / frames;
        const double residualMs  = avgFrameMs - trackedMs;
        ReportPrint(out,
                    "  Summary: tracked self=%.3f ms/f | frontend-ish=%.3f backend-ish=%.3f | "
                    "uninstrumented+app on swap thread=%.3f ms/f (%.1f%%)\n",
                    trackedMs, Ms(frontNs) / frames, Ms(backNs) / frames, residualMs,
                    avgFrameMs > 0 ? 100.0 * residualMs / avgFrameMs : 0.0);
        delete rec;
    }

    if (totalIntervals > 0)
    {
        // Key scopes normalized by frame count to compare VK vs GL per-frame cost side by side.
        static const char *const kKeyScopes[] = {
            "Context::prepareForDraw", "Context::syncState", "Context::bindTexture",
            "Context::useProgram", "Context::texSubImage2D", "Context::bufferSubData",
            "Context::mapBufferRange", "Context::flushMappedBufferRange",
            "TextureVk::setImageImpl", "TextureVk::setSubImageImpl",
            "ContextVk::drawElementsBaseVertex", "ContextVk::drawArrays",
            "ContextVk::setupDraw", "ContextVk::setupIndexedDraw",
            "ProgramExecutableVk::createGraphicsPipeline", "ProgramExecutableVk::getGraphicsPipeline",
            "ProgramExecutableVk::getOrAllocateDescriptorSet", "ProgramExecutableVk::updateUniforms",
            "ContextVk::flushAndSubmitCommands", "ContextVk::submitCommands", "vkQueueSubmit",
            "WindowSurfaceVk::present", "Present::prePresentSubmit", "Present::queuePresent",
            "vkQueuePresentKHR", "vkAcquireNextImageKHR", "WindowSurfaceVk::recreateSwapchain",
            "CommandQueue::finishQueueSerial", "ContextGL::drawElementsBaseVertex",
            "ContextGL::drawElements", "ContextGL::validateState", "ContextGL::setDrawElementsState",
            "BufferGL::setSubData", "native eglSwapBuffers", "native eglSwapBuffersWithDamage",
            "UnlockedTailCall::runImpl", "EGL_SwapBuffers", "EGL_SwapBuffersWithDamageKHR"};
        ReportPrint(out, "\n--- Key scopes per frame (total frames across swap threads = %llu) ---\n",
                    static_cast<unsigned long long>(totalIntervals));
        ReportPrint(out, "  %-44s %12s %12s %12s %12s\n", "Scope", "Calls/f", "Incl ms/f",
                    "Self ms/f", "us/call(incl)");
        for (const char *keyName : kKeyScopes)
        {
            for (const Aggregate &agg : aggregates)
            {
                if (agg.name == keyName)
                {
                    const double cf = static_cast<double>(agg.calls) / totalIntervals;
                    const double im = Ms(agg.inclusiveNs) / totalIntervals;
                    const double sm = Ms(agg.selfNs) / totalIntervals;
                    const double uc = agg.calls > 0
                                          ? Ms(agg.inclusiveNs) * 1000.0 / agg.calls
                                          : 0.0;
                    ReportPrint(out, "  %-44s %12.2f %12.3f %12.3f %12.2f\n", agg.name.c_str(),
                                cf, im, sm, uc);
                }
            }
        }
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
    ReportPrint(out, "\n--- Likely costly functions tied to frame pacing (self time, top 15) ---\n");
    std::sort(aggregates.begin(), aggregates.end(), [](const Aggregate &a, const Aggregate &b) {
        const double ac = a.calls ? static_cast<double>(a.selfNs) / a.calls : 0.0;
        const double bc = b.calls ? static_cast<double>(b.selfNs) / b.calls : 0.0;
        return ac > bc;
    });
    for (size_t i = 0; i < std::min<size_t>(aggregates.size(), 15); ++i)
    {
        const Aggregate &agg = aggregates[i];
        const double perCallUs =
            agg.calls == 0 ? 0.0 : Ms(agg.selfNs) * 1000.0 / static_cast<double>(agg.calls);
        ReportPrint(out, "  %-11s %-44s calls=%-10llu self/call=%8.2f us self=%9.3f ms\n",
                    agg.category.c_str(), agg.name.c_str(),
                    static_cast<unsigned long long>(agg.calls), perCallUs, Ms(agg.selfNs));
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

extern "C" {

void AnglePerfInit(void)
{
    angle::perf::EnsureInit();
}

void AnglePerfReport(void)
{
    angle::perf::Report();
}

void AnglePerfShutdown(void)
{
    angle::perf::gShuttingDown.store(true, std::memory_order_relaxed);
    angle::perf::Report();
    StopPerfetto();
    RenderDocShutdown();
}

AnglePerfSite *AnglePerfGetSite(const char *category, const char *name)
{
    return reinterpret_cast<AnglePerfSite *>(angle::perf::GetSite(category, name));
}

AnglePerfCounter *AnglePerfGetCounter(const char *name)
{
    return reinterpret_cast<AnglePerfCounter *>(angle::perf::GetCounter(name));
}

int AnglePerfScopeBegin(AnglePerfSite *site)
{
    return angle::perf::ScopeBegin(reinterpret_cast<angle::perf::Site *>(site));
}

void AnglePerfScopeEnd(int token)
{
    angle::perf::ScopeEnd(token);
}

void AnglePerfCounterAdd(AnglePerfCounter *counter, uint64_t delta)
{
    if (counter == nullptr)
    {
        return;
    }
    auto *c = reinterpret_cast<angle::perf::Counter *>(counter);
    c->value.fetch_add(delta, std::memory_order_relaxed);
}

void AnglePerfFrameBegin(const char *backendTag)
{
    angle::perf::FrameBegin(backendTag);
}

void AnglePerfFrameEnd(void)
{
    angle::perf::FrameEnd();
}

__attribute__((visibility("default"))) const AnglePerfApi *anglePerfGetApi(uint32_t callerSize)
{
    if (callerSize < sizeof(AnglePerfApi))
    {
        return nullptr;
    }
    static const AnglePerfApi kApi = {
        static_cast<uint32_t>(sizeof(AnglePerfApi)),
        AnglePerfInit,
        AnglePerfReport,
        AnglePerfShutdown,
        AnglePerfGetSite,
        AnglePerfGetCounter,
        AnglePerfScopeBegin,
        AnglePerfScopeEnd,
        AnglePerfCounterAdd,
        AnglePerfFrameBegin,
        AnglePerfFrameEnd,
    };
    return &kApi;
}

}  // extern "C"

#endif  // defined(ANGLE_ENABLE_PERF_TRACK)
