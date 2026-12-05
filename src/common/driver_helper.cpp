//
// driver_helper.cpp
//
// Vulkan driver loader for ANGLE's libvulkan_loader.
//
// ==========================================================================
// Debug contract:
//   Every dlopen/dlsym/open prints a ">>> ..." line BEFORE and a "<<< ..."
//   line AFTER.  If the process dies inside a libc call, the last ">>>"
//   line identifies exactly which call crashed.  Critical failures call
//   std::abort() (SIGABRT + tombstone) instead of returning nullptr.
// ==========================================================================
//

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <dlfcn.h>
#include <android/dlext.h>
#include <android/api-level.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/limits.h>
#include <unistd.h>
#include <elf.h>

extern "C" void* load_vulkan_with_driver_helper();

namespace {

// ============================================================================
// Configuration
// ============================================================================
constexpr const char* kEnableEnv           = "ANGLE_LOAD_VULKAN_WITH_BUILTIN_DRIVER_HELPER";
constexpr const char* kDriverNameEnv       = "DRIVER_LIB";
constexpr const char* kDriverDirEnv        = "DRIVER_PATH";
constexpr const char* kCacheDirEnv         = "TMPDIR";
constexpr const char* kDefaultDriverName   = "libvulkan_freedreno.so";
constexpr const char* kLinkerHookName      = "liblinkerhook.so";
constexpr const char* kAngkanName          = "libvulkan.so";
constexpr const char* kDriverNamespaceName = "driver_namespace";
constexpr const char* kDefaultCacheDir     = "/tmp";

#if defined(__LP64__)
constexpr const char* kSearchPath = "/system/lib64";
#else
constexpr const char* kSearchPath = "/system/lib";
#endif

constexpr const char* kNamespaceIsolatedPaths = "/system/:/data/:/vendor/:/apex/:/system_ext";
constexpr int         kMaxAttempts             = 4;

size_t page_size() {
    static const size_t value = [] {
        long ps = sysconf(_SC_PAGESIZE);
        return ps > 0 ? static_cast<size_t>(ps) : 4096;
    }();
    return value;
}

// ============================================================================
// Logging (flushed on every line so nothing is lost before an abort)
// ============================================================================
template <class... Args>
void dlog(std::format_string<Args...> fmt, Args&&... args) {
    auto body = std::format(fmt, std::forward<Args>(args)...);
    std::string line = "[ANGLE][driver_helper][";
    line += std::to_string(static_cast<long long>(getpid()));
    line += "] ";
    line.append(body).push_back('\n');
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
}

std::string hexp(const void* p) {
    return std::format("{:#x}", static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)));
}

std::string last_dlerror() {
    const char* e = dlerror();
    return e ? std::string(e) : std::string("-");
}

[[noreturn]] void fatal(std::string_view what) noexcept {
    dlog("[FATAL] {}", what);
    std::fflush(nullptr);
    std::abort();
}

// ============================================================================
// RAII wrappers
// ============================================================================
class DlHandle {
public:
    DlHandle() noexcept = default;
    explicit DlHandle(void* h) noexcept : h_(h) {}
    DlHandle(DlHandle&& other) noexcept : h_(std::exchange(other.h_, nullptr)) {}
    DlHandle& operator=(DlHandle&& other) noexcept {
        if (this != &other) { reset(); h_ = std::exchange(other.h_, nullptr); }
        return *this;
    }
    DlHandle(const DlHandle&) = delete;
    DlHandle& operator=(const DlHandle&) = delete;
    ~DlHandle() { reset(); }

    void* get() const noexcept { return h_; }
    explicit operator bool() const noexcept { return h_ != nullptr; }
    void* release() noexcept { return std::exchange(h_, nullptr); }
    void reset() noexcept {
        if (h_) {
            dlog(">>> dlclose({})", hexp(h_));
            dlclose(h_);
            dlog("<<< dlclose({})", hexp(h_));
            h_ = nullptr;
        }
    }

private:
    void* h_ = nullptr;
};

class Fd {
public:
    Fd() noexcept = default;
    explicit Fd(int fd) noexcept : fd_(fd) {}
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) { reset(); fd_ = std::exchange(other.fd_, -1); }
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }

    int get() const noexcept { return fd_; }
    explicit operator bool() const noexcept { return fd_ >= 0; }
    int release() noexcept { return std::exchange(fd_, -1); }
    void reset() noexcept {
        if (fd_ >= 0) {
            dlog(">>> close({})", fd_);
            close(fd_);
            dlog("<<< close({})", fd_);
            fd_ = -1;
        }
    }

private:
    int fd_ = -1;
};

class Mapping {
public:
    Mapping() noexcept = default;
    Mapping(void* p, size_t n) noexcept : p_(p), n_(n) {}
    Mapping(Mapping&& other) noexcept
        : p_(std::exchange(other.p_, nullptr)), n_(std::exchange(other.n_, 0)) {}
    Mapping& operator=(Mapping&& other) noexcept {
        if (this != &other) { reset(); p_ = std::exchange(other.p_, nullptr); n_ = std::exchange(other.n_, 0); }
        return *this;
    }
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping() { reset(); }

    void* get() const noexcept { return p_; }
    size_t size() const noexcept { return n_; }
    explicit operator bool() const noexcept { return p_ != nullptr; }

    void reset() noexcept {
        if (p_) {
            dlog(">>> munmap({}, {})", hexp(p_), n_);
            munmap(p_, n_);
            dlog("<<< munmap");
            p_ = nullptr; n_ = 0;
        }
    }

private:
    void*  p_ = nullptr;
    size_t n_ = 0;
};

template <class F>
class ScopeExit {
public:
    explicit ScopeExit(F f) : f_(std::move(f)) {}
    ~ScopeExit() { f_(); }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
private:
    F f_;
};

// ============================================================================
// libc wrappers with debug-contract logging
// ============================================================================
DlHandle xdlopen(std::string_view name, int flags) {
    std::string n{name};
    dlog(">>> dlopen(\"{}\", {:#x})", n, flags);
    void* h = ::dlopen(n.c_str(), flags);
    dlog("<<< dlopen(\"{}\") = {}", n, hexp(h));
    if (!h) dlog("    dlerror: {}", last_dlerror());
    return DlHandle{h};
}

void* xdlsym(void* handle, std::string_view name) {
    std::string n{name};
    dlog(">>> dlsym({}, \"{}\")", hexp(handle), n);
    void* p = ::dlsym(handle, n.c_str());
    dlog("<<< dlsym(\"{}\") = {}", n, hexp(p));
    if (!p) dlog("    dlerror: {}", last_dlerror());
    return p;
}

Fd xopen(std::string_view path, int flags, mode_t mode = 0) {
    std::string p{path};
    dlog(">>> open(\"{}\", {:#x}, {:o})", p, flags, mode);
    int fd = ::open(p.c_str(), flags, mode);
    dlog("<<< open(\"{}\") = {} (errno={})", p, fd, errno);
    return Fd{fd};
}

DlHandle xandroid_dlopen_ext(std::string_view name, int flags, const android_dlextinfo* info) {
    std::string n{name};
    dlog(">>> android_dlopen_ext(\"{}\", {:#x})", n, flags);
    void* h = ::android_dlopen_ext(n.c_str(), flags, info);
    dlog("<<< android_dlopen_ext(\"{}\") = {}", n, hexp(h));
    if (!h) dlog("    dlerror: {}", last_dlerror());
    return DlHandle{h};
}

// ============================================================================
// ELF soname patching
// ============================================================================
constexpr uint32_t kOpMs = 0b11111100000000000000000000000000u;  // BL mask
constexpr uint32_t kBlOp = 0b10010100000000000000000000000000u;  // BL opcode
constexpr uint32_t kBlIm = 0b00000011111111111111111111111111u;  // BL immediate mask

// Locate the first BL instruction that begins `func_start` and return its target.
// (Used to peel a libc stub open and reach the real linker entry point.)
void* find_branch_label(void* func_start) {
    const size_t page = page_size();
    const auto page_start = reinterpret_cast<void*>(
        reinterpret_cast<uintptr_t>(func_start) & ~(static_cast<uintptr_t>(page) - 1));
    // 与 nsbypass 一致：先把 dlopen 所在页改成 RX。
    mprotect(page_start, page, PROT_READ | PROT_EXEC);

    auto* words = static_cast<uint32_t*>(func_start);
    const size_t max_instructions = page / sizeof(uint32_t);
    for (size_t i = 0; i < max_instructions; ++i) {
        if ((words[i] & kOpMs) == kBlOp) {
            return reinterpret_cast<char*>(&words[i]) + (words[i] & kBlIm) * 4;
        }
    }
    return nullptr;
}

bool patch_elf_soname(int patchfd, int realfd, uint16_t patchid) {
    struct stat st{};
    if (fstat(realfd, &st) != 0) {
        dlog("[patch] fstat failed, errno={}", errno);
        return false;
    }
    if (ftruncate64(patchfd, st.st_size) == -1) {
        dlog("[patch] ftruncate64 failed, errno={}", errno);
        return false;
    }

    void* target = mmap(nullptr, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, patchfd, 0);
    if (target == MAP_FAILED) {
        dlog("[patch] mmap failed, errno={}", errno);
        return false;
    }
    Mapping map{target, static_cast<size_t>(st.st_size)};

    dlog(">>> read({}, {}, {})", realfd, hexp(target), st.st_size);
    const ssize_t got = read(realfd, target, st.st_size);
    dlog("<<< read = {}", got);
    if (got != st.st_size) {
        dlog("[patch] read mismatch: {}/{}", got, st.st_size);
        return false;
    }

    auto* ehdr = static_cast<Elf64_Ehdr*>(target);
    auto* shdr = reinterpret_cast<Elf64_Shdr*>(static_cast<char*>(target) + ehdr->e_shoff);

    for (Elf64_Half i = 0; i < ehdr->e_shnum; ++i) {
        Elf64_Shdr* hdr = &shdr[i];
        if (hdr->sh_type != SHT_DYNAMIC) continue;

        char*            strtab      = static_cast<char*>(target) + shdr[hdr->sh_link].sh_offset;
        auto*            dyn_entries = reinterpret_cast<Elf64_Dyn*>(static_cast<char*>(target) + hdr->sh_offset);
        const Elf64_Xword count      = hdr->sh_size / hdr->sh_entsize;

        for (Elf64_Xword k = 0; k < count; ++k) {
            Elf64_Dyn* e = &dyn_entries[k];
            if (e->d_tag != DT_SONAME) continue;

            char* soname = strtab + e->d_un.d_val;
            char  hexbuf[4];
            std::snprintf(hexbuf, sizeof(hexbuf), "%03x", patchid);
            std::memcpy(soname, hexbuf, 3);
            dlog("[patch] patched soname at {} -> {:03x}", hexp(soname), patchid);
            return true;
        }
    }
    dlog("[patch] DT_SONAME not found");
    return false;
}

// ============================================================================
// Linker namespace plumbing
// ============================================================================
using loader_dlopen_t                = void* (*)(const char*, int, const void*);
using ld_android_create_namespace_t  = android_namespace_t* (*)(
    const char*, const char*, const char*, uint64_t, const char*, android_namespace_t*, const void*);
using ld_android_link_namespaces_t   = void* (*)(
    android_namespace_t*, android_namespace_t*, const char*);

struct NamespaceState {
    ld_android_create_namespace_t android_create_namespace = nullptr;
    android_namespace_t*          driver_namespace         = nullptr;
};

NamespaceState gNs;

[[gnu::noinline]] android_namespace_t* create_namespace_local(
    const char* name, const char* ld_library_path, const char* default_library_path,
    uint64_t type, const char* permitted_when_isolated_path, android_namespace_t* parent)
{
    void* caller = __builtin_return_address(0);
    return gNs.android_create_namespace(
        name, ld_library_path, default_library_path, type,
        permitted_when_isolated_path, parent, caller);
}

// 用 __loader_dlopen 加载一个在 system namespace 里可见的库。
// caller_addr 传 &dlopen，让 linker 用 libdl.so 所在 namespace（system/default）
// 去解析，从而绕过 driver_helper 自身受限的 namespace。
DlHandle loader_dlopen_from_system(loader_dlopen_t loader_dlopen,
                                   std::string_view name,
                                   int flags)
{
    std::string n{name};
    dlog(">>> __loader_dlopen(\"{}\", {:#x}, &dlopen)", n, flags);
    void* h = loader_dlopen(n.c_str(), flags,
                            reinterpret_cast<const void*>(&dlopen));
    dlog("<<< __loader_dlopen(\"{}\") = {}", n, hexp(h));
    if (!h) dlog("    dlerror: {}", last_dlerror());
    return DlHandle{h};
}

DlHandle load_ld_android(loader_dlopen_t loader_dlopen) {
    // 与 nsbypass 一致：用短名 + &dlopen 作为 caller 在 system namespace 里找。
    if (auto h = loader_dlopen_from_system(loader_dlopen, "ld-android.so", RTLD_LAZY)) {
        return h;
    }

    // 部分设备不把 ld-android.so 暴露为短名可解析，退回到显式路径。
    static const char* kCandidates[] = {
        "/apex/com.android.runtime/lib64/ld-android.so",
        "/apex/com.android.runtime/lib64/bionic/ld-android.so",
        "/system/lib64/ld-android.so",
        "/apex/com.android.runtime/lib/ld-android.so",
        "/apex/com.android.runtime/lib/bionic/ld-android.so",
        "/system/lib/ld-android.so",
    };
    for (const char* path : kCandidates) {
        if (auto h = loader_dlopen_from_system(loader_dlopen, path, RTLD_LAZY)) {
            dlog("[ns] loaded ld-android via explicit path: {}", path);
            return h;
        }
    }
    dlog("[ns] all ld-android.so candidates failed");
    return {};
}

bool linker_ns_load(std::string_view lib_search_path) {
    dlog("[ns] creating driver namespace, extra search = \"{}\"", lib_search_path);

    auto loader_dlopen = reinterpret_cast<loader_dlopen_t>(
        find_branch_label(reinterpret_cast<void*>(&dlopen)));
    if (!loader_dlopen) {
        dlog("[ns] could not locate dlopen's BL target");
        return false;
    }
    dlog("[ns] __loader_dlopen at {}", hexp(reinterpret_cast<void*>(loader_dlopen)));

    // ⚠ 关键：与原版 nsbypass 一致，把 __loader_dlopen 所在页改成 RWX。
    //    find_branch_label 只对 dlopen 所在页做了 RX，而 Bionic 的 dlopen
    //    只是一个跳到 __loader_dlopen 的短 stub，两者通常不在同一页。
    //    若该页原本是 RWX（某些加固 / lazy binding 依赖写权限），仅做 RX
    //    可能破坏 __loader_dlopen 内部的写操作。
    if (mprotect(reinterpret_cast<void*>(loader_dlopen), page_size(),
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        dlog("[ns] mprotect(loader_dlopen, RWX) failed, errno={}", errno);
        // 与原版一样不因此中止：多数设备该页本来就是 RX，调用仍可成功。
    }

    // 通过 __loader_dlopen 在 system namespace 里加载 ld-android.so。
    // 之前直接 ::dlopen 会在 driver_helper 自身受限的 namespace 里查找，
    // 那里看不到 ld-android.so，所以 always "not found"。
    auto ld_android = load_ld_android(loader_dlopen);
    if (!ld_android) return false;

    auto create_ns = reinterpret_cast<ld_android_create_namespace_t>(
        xdlsym(ld_android.get(), "__loader_android_create_namespace"));
    auto link_ns = reinterpret_cast<ld_android_link_namespaces_t>(
        xdlsym(ld_android.get(), "__loader_android_link_namespaces"));
    if (!create_ns || !link_ns) {
        dlog("[ns] missing __loader_android_* symbols");
        return false;
    }

    gNs.android_create_namespace = create_ns;

    std::string full_path = std::format("{}:{}", kSearchPath, lib_search_path);
    gNs.driver_namespace = create_namespace_local(
        kDriverNamespaceName, full_path.c_str(), full_path.c_str(), 3,
        kNamespaceIsolatedPaths, nullptr);
    if (!gNs.driver_namespace) {
        dlog("[ns] failed to create driver namespace");
        return false;
    }

    link_ns(gNs.driver_namespace, nullptr, "ld-android.so");
    link_ns(gNs.driver_namespace, nullptr, "libnativeloader.so");
    link_ns(gNs.driver_namespace, nullptr, "libnativeloader_lazy.so");

    dlog("[ns] driver_namespace = {}", hexp(gNs.driver_namespace));
    return true;
}

DlHandle linker_ns_dlopen(std::string_view name, int flags) {
    android_dlextinfo info = {};
    info.flags = ANDROID_DLEXT_USE_NAMESPACE;
    info.library_namespace = gNs.driver_namespace;
    return xandroid_dlopen_ext(name, flags, &info);
}

DlHandle linker_ns_dlopen_unique(std::string_view tmpdir, std::string_view name, int flags) {
    static std::atomic<uint16_t> next_id{0};
    const uint16_t id = next_id.fetch_add(1);

    Fd patch_fd = xopen(std::format("{}/{}_p.so", tmpdir, id), O_CREAT | O_RDWR, S_IRUSR | S_IWUSR);
    if (!patch_fd) return {};

    Fd real_fd = xopen(std::format("{}/{}", kSearchPath, name), O_RDONLY);
    if (!real_fd) return {};

    if (!patch_elf_soname(patch_fd.get(), real_fd.get(), id)) {
        dlog("[unique] failed to patch ELF soname");
        return {};
    }

    android_dlextinfo info = {};
    info.flags = ANDROID_DLEXT_USE_NAMESPACE | ANDROID_DLEXT_USE_LIBRARY_FD;
    info.library_fd = patch_fd.get();
    info.library_namespace = gNs.driver_namespace;
    std::string fd_path = std::format("/proc/self/fd/{}", patch_fd.get());
    return xandroid_dlopen_ext(fd_path, flags, &info);
}

// ============================================================================
// Vulkan probe: create instance + enumerate physical devices.
// ============================================================================
namespace vk {

constexpr int32_t  VK_STRUCTURE_TYPE_APPLICATION_INFO       = 0;
constexpr int32_t  VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO   = 1;
constexpr int32_t  VK_SUCCESS                               = 0;
constexpr uint32_t VK_API_VERSION_1_0                       = 1u << 22;

struct ApplicationInfo {
    int32_t     sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    const void* pNext              = nullptr;
    const char* pApplicationName   = nullptr;
    uint32_t    applicationVersion = 0;
    const char* pEngineName        = nullptr;
    uint32_t    engineVersion      = 0;
    uint32_t    apiVersion         = 0;
};

struct InstanceCreateInfo {
    int32_t               sType                   = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    const void*           pNext                   = nullptr;
    uint32_t              flags                   = 0;
    const ApplicationInfo* pApplicationInfo       = nullptr;
    uint32_t              enabledLayerCount       = 0;
    const char* const*    ppEnabledLayerNames     = nullptr;
    uint32_t              enabledExtensionCount   = 0;
    const char* const*    ppEnabledExtensionNames = nullptr;
};

using CreateInstance_t            = int32_t (*)(const InstanceCreateInfo*, const void*, void**);
using EnumeratePhysicalDevices_t  = int32_t (*)(void*, uint32_t*, void**);
using DestroyInstance_t           = void (*)(void*, const void*);

enum class ProbeResult {
    Ok,
    NoDevice,
    DriverBroken,
};

ProbeResult probe(void* libvulkan) {
    dlog("[probe] probing libvulkan @ {}", hexp(libvulkan));

    auto create    = reinterpret_cast<CreateInstance_t>(xdlsym(libvulkan, "vkCreateInstance"));
    auto enumerate = reinterpret_cast<EnumeratePhysicalDevices_t>(xdlsym(libvulkan, "vkEnumeratePhysicalDevices"));
    auto destroy   = reinterpret_cast<DestroyInstance_t>(xdlsym(libvulkan, "vkDestroyInstance"));

    if (!create || !enumerate) {
        dlog("[probe] missing entry points (create={}, enumerate={})",
             hexp(reinterpret_cast<void*>(create)), hexp(reinterpret_cast<void*>(enumerate)));
        return ProbeResult::DriverBroken;
    }

    ApplicationInfo app{};
    app.pApplicationName   = "driver_helper_probe";
    app.applicationVersion = 1;
    app.pEngineName        = "driver_helper";
    app.engineVersion      = 1;
    app.apiVersion         = VK_API_VERSION_1_0;

    InstanceCreateInfo ci{};
    ci.pApplicationInfo = &app;

    void* instance = nullptr;
    dlog(">>> vkCreateInstance");
    const int32_t rc = create(&ci, nullptr, &instance);
    dlog("<<< vkCreateInstance = {} (instance={})", rc, hexp(instance));

    if (rc != VK_SUCCESS || !instance) {
        dlog("[probe] vkCreateInstance failed, treating as driver broken");
        return ProbeResult::DriverBroken;
    }

    ScopeExit destroy_guard{[&] {
        if (destroy) {
            dlog(">>> vkDestroyInstance({})", hexp(instance));
            destroy(instance, nullptr);
            dlog("<<< vkDestroyInstance");
        }
    }};

    uint32_t count = 0;
    dlog(">>> vkEnumeratePhysicalDevices(count)");
    const int32_t erc = enumerate(instance, &count, nullptr);
    dlog("<<< vkEnumeratePhysicalDevices = {} (count={})", erc, count);

    if (erc != VK_SUCCESS) {
        dlog("[probe] enumeration failed, treating as driver broken");
        return ProbeResult::DriverBroken;
    }
    if (count == 0) {
        dlog("[probe] driver is alive but exposes no physical devices");
        return ProbeResult::NoDevice;
    }

    dlog("[probe] OK, {} physical device(s)", count);
    return ProbeResult::Ok;
}

}  // namespace vk

// ============================================================================
// One full load attempt.
// ============================================================================
void* try_load_once(std::string_view native_dir,
                    std::string_view driver_path,
                    std::string_view cache_dir)
{
    dlog("[try] native_dir=\"{}\" driver=\"{}\" cache=\"{}\"",
         native_dir, driver_path, cache_dir);

    // 1. Driver namespace (only once per process).
    if (!gNs.driver_namespace) {
        if (!linker_ns_load(native_dir)) {
            dlog("[try] linker_ns_load failed");
            return nullptr;
        }
    }

    // 2. Load liblinkerhook in LOCAL scope first (also the first ::android_dlopen_ext
    //    call so its lazy binding is resolved against libdl_android, not against
    //    the not-yet-globally-loaded linkerhook — important so that
    //    linker_ns_dlopen_unique's own android_dlopen_ext call doesn't get
    //    intercepted by linkerhook).
    auto linkerhook = linker_ns_dlopen(kLinkerHookName, RTLD_LOCAL | RTLD_NOW);
    if (!linkerhook) {
        dlog("[try] failed to load {}", kLinkerHookName);
        return nullptr;
    }

    // 3. Probe the linkerhook ABI.
    //    v1 exports `linker_hook_set_handles`; v2 exports
    //    `fcl_linkerhook_driver_state`.
    //    NOTE: `android_load_sphal_library` is exported by BOTH v1 (Zalith /
    //    Pojav) and v2 (FCL) hooks, so it must not be used to identify v2 —
    //    doing so misclassifies a v1 hook as v1+v2 and skips both the v1
    //    handshake and the v2 GLOBAL promotion, leaving the hook with a null
    //    driver handle.  Only `fcl_linkerhook_driver_state` is v2-exclusive.
    auto v1_set_handles  = reinterpret_cast<void (*)(void*, void*, void*)>(
        xdlsym(linkerhook.get(), "linker_hook_set_handles"));
    auto v2_driver_state = reinterpret_cast<int (*)()>(
        xdlsym(linkerhook.get(), "fcl_linkerhook_driver_state"));

    const bool has_v1 = (v1_set_handles  != nullptr);
    const bool has_v2 = (v2_driver_state != nullptr);

    if (!has_v1 && !has_v2) {
        dlog("[try] unrecognized liblinkerhook ABI (no v1/v2 markers found)");
        return nullptr;
    }
    dlog("[try] linkerhook ABI: v1={} v2={}", has_v1, has_v2);

    // 4. For v2 only: promote linkerhook to GLOBAL so its `android_dlopen_ext`
    //    wins symbol resolution for libvulkan's *internal* driver load call.
    //    The temporary DlHandle below brings the refcount from 2 back to 1
    //    (linkerhook stays alive); scope flag stays GLOBAL after dlclose.
    if (has_v2 && !has_v1) {
        auto global = linker_ns_dlopen(kLinkerHookName, RTLD_GLOBAL | RTLD_NOW);
        if (!global) {
            dlog("[try] v2: failed to promote linkerhook to GLOBAL");
            return nullptr;
        }
        dlog("[try] v2: linkerhook promoted to GLOBAL");
    }

    DlHandle driver;
    DlHandle dl_android;

    // 5. v1 needs an explicit driver preload + handshake.
    //    v2 lazy-loads its own driver on the first android_dlopen_ext("vulkan.*"),
    //    so any explicit preload from us would duplicate work in a different
    //    namespace and can conflict — skip it entirely.
    //    Prefer v1 whenever its explicit handshake symbol is present: that is
    //    the only way a Zalith/Pojav-style hook can ever receive a driver handle.
    if (has_v1) {
        driver = linker_ns_dlopen(driver_path, RTLD_LOCAL | RTLD_NOW);
        if (!driver) {
            dlog("[try] v1: failed to load driver \"{}\"", driver_path);
            return nullptr;
        }

        dl_android = linker_ns_dlopen("libdl_android.so", RTLD_LOCAL | RTLD_LAZY);
        if (!dl_android) {
            dlog("[try] v1: failed to load libdl_android.so");
            return nullptr;
        }

        void* get_exported_ns = xdlsym(dl_android.get(), "android_get_exported_namespace");
        if (!get_exported_ns) {
            dlog("[try] v1: missing android_get_exported_namespace");
            return nullptr;
        }

        dlog("[try] v1: wiring handles into linkerhook");
        v1_set_handles(
            driver.get(),
            reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&android_dlopen_ext)),
            get_exported_ns);
    } else {
        dlog("[try] v2: driver will be lazy-loaded by linkerhook");
    }

    // 6. Load patched libvulkan.so (unique copy).
    auto libvulkan = linker_ns_dlopen_unique(cache_dir, kAngkanName, RTLD_LOCAL | RTLD_NOW);
    if (!libvulkan) {
        dlog("[try] failed to load patched {}", kAngkanName);
        return nullptr;
    }

    // 7. End-to-end probe.
    switch (vk::probe(libvulkan.get())) {
    case vk::ProbeResult::Ok:
        if (has_v2 && !has_v1 && v2_driver_state) {
            const int state = v2_driver_state();
            dlog("[try] v2: driver_state = {}", state);
            if (state != 1) {
                dlog("[try] v2: driver not actually loaded (state={}), retrying", state);
                return nullptr;
            }
        }
        dlog("[try] probe OK — committing handles");
        linkerhook.release();
        if (driver)     driver.release();
        if (dl_android) dl_android.release();
        return libvulkan.release();

    case vk::ProbeResult::NoDevice:
        // For v2 the loader may have fallen back to an empty implementation
        // (state != 1) rather than actually failing with a live driver. Retry
        // in that case; only fatal when a live driver truly enumerated zero.
        if (has_v2 && !has_v1 && v2_driver_state && v2_driver_state() != 1) {
            dlog("[try] v2: no physical devices but driver not loaded, retrying");
            return nullptr;
        }
        fatal("[try] vulkan driver loaded but no physical devices are exposed (GPU unavailable)");

    case vk::ProbeResult::DriverBroken:
        dlog("[try] probe failed — retrying from scratch");
        return nullptr;
    }
    return nullptr;
}

}  // namespace

// ============================================================================
// Public entry point
// ============================================================================
extern "C" void* load_vulkan_with_driver_helper() {

    const char* enabled = std::getenv(kEnableEnv);
    if (!enabled || std::string_view(enabled) != "true") {
        return nullptr;
    }

    dlog("=== load_vulkan_with_driver_helper starting ===");

    auto env_or = [](const char* name, std::string_view fallback) -> std::string {
        const char* v = std::getenv(name);
        return (v && *v) ? std::string(v) : std::string(fallback);
    };

    const std::string native_dir  = env_or(kDriverDirEnv,  "");
    const std::string driver_path = env_or(kDriverNameEnv, kDefaultDriverName);
    const std::string cache_dir   = env_or(kCacheDirEnv,   kDefaultCacheDir);

    dlog("[main] config DRIVER_PATH=\"{}\" DRIVER_LIB=\"{}\" cache=\"{}\"",
         native_dir, driver_path, cache_dir);

    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
        if (attempt == 1) {
            dlog("[main] === attempt {}/{} ===", attempt, kMaxAttempts);
        } else {
            dlog("[main] === retry {}/{} ===", attempt, kMaxAttempts);
        }

        if (void* libvulkan = try_load_once(native_dir, driver_path, cache_dir)) {
            dlog("=== success: libvulkan = {} ===", hexp(libvulkan));
            return libvulkan;
        }
    }

    fatal("[main] all load attempts failed");
}
