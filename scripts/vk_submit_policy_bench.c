// Standalone Vulkan policy simulator for the three ANGLE submission/garbage schemes:
//   new      : upstream official thresholds, but garbage cleanup / early submit slightly more frequent
//   official : upstream google/angle thresholds
//   main     : aaaapai/angle fork main thresholds
//
// It creates a real Vulkan device/queue/command pool and replays a deterministic per-frame command
// recording + garbage pattern under each policy, measuring wall-clock frame time, vkQueueSubmit
// count and queue-wait (cleanup) count.  No window/surface is required.
//
// Includes warmup frames, multiple measured repetitions (median reported) and a partial garbage
// reclaim model (cleanup frees older in-flight batches and keeps the newest one).
//
// Build:  cc -O2 -I third_party/vulkan-headers/src/include -o /tmp/vk_submit_policy_bench scripts/vk_submit_policy_bench.c -lvulkan
// Run:    /tmp/vk_submit_policy_bench [frames=300] [cmds_per_frame=2000] [garbage_kb_per_cmd=64] [heap_mb=2048] [reps=3] [warmup=60]

#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct Policy
{
    const char *name;
    size_t minCommandCountToSubmit;        // flush at FBO boundary / end of batch
    size_t maxRenderPassCountPerCB;        // render pass count ceiling per command buffer
    size_t earlySubmitWriteCmdCount;       // early submit in setupDraw
    uint64_t maxBufferToImageCopyBytes;    // outside cmdbuffer copy flush threshold
    float garbageSizeLimitCoefficient;     // pending garbage limit = heap * coefficient
    int adaptive;                          // 1 = half, 2 = 3/4, 3 = 3/4 on big budget else half
} Policy;

static const Policy kPolicies[] = {
    // New scheme: official values scaled ~75% for garbage cleanup and early submission only.
    {"new", 768, 96, 96, 48ull * 1024 * 1024, 0.15f, 0},
    // Candidate: same as new but early submit lowered from 96 to 64 (closer to main's overlap).
    {"new64", 768, 96, 64, 48ull * 1024 * 1024, 0.15f, 0},
    // Candidate: pressure-adaptive hybrid.  Low pressure uses main's aggressive set (fast
    // overlap); once pending garbage reaches half the limit it falls back to the new
    // conservative set so cleanup waits stay rare under memory pressure.
    {"adapt", 768, 96, 96, 48ull * 1024 * 1024, 0.15f, 1},
    // Candidate: same hybrid but switch to conservative only at 3/4 of the garbage budget.
    {"adapt75", 768, 96, 96, 48ull * 1024 * 1024, 0.15f, 2},
    // Candidate: budget-aware switch -- 3/4 on large budgets (favor overlap), 1/2 on
    // small budgets (switch early to avoid frequent cleanup waits).
    {"adaptby", 768, 96, 96, 48ull * 1024 * 1024, 0.15f, 3},
    // Upstream google/angle official thresholds.
    {"official", 1024, 128, 128, 64ull * 1024 * 1024, 0.20f, 0},
    // Fork main thresholds.
    {"main", 80, 32, 32, 21ull * 1024 * 1024, 0.08f, 0},
};

typedef struct GhostEntry
{
    VkBuffer buffer;
    VkDeviceMemory memory;
    int cbIndex;
} GhostEntry;

typedef struct Stats
{
    double msPerFrame;
    double submitsPerFrame;
    double cleanupsPerFrame;
    double maxPendingGarbageMB;
} Stats;

#define VK_CHECK(x)                                                                     \
    do                                                                                  \
    {                                                                                   \
        VkResult _r = (x);                                                              \
        if (_r != VK_SUCCESS)                                                           \
        {                                                                               \
            fprintf(stderr, "%s failed: VkResult %d\n", #x, (int)_r);                   \
            exit(1);                                                                    \
        }                                                                               \
    } while (0)

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int cmp_double(const void *a, const void *b)
{
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static Stats run_policy(VkDevice device,
                        VkQueue queue,
                        VkCommandPool pool,
                        VkBuffer buf,
                        VkDeviceSize bufSize,
                        const Policy *pol,
                        int frames,
                        int warmup,
                        int cmdsPerFrame,
                        uint64_t garbagePerCmd,
                        uint64_t garbageLimit)
{
    VkCommandBuffer cbs[8] = {0};
    VkCommandBufferAllocateInfo cbai = {0};
    cbai.sType                       = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool                 = pool;
    cbai.level                       = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount          = 8;
    VK_CHECK(vkAllocateCommandBuffers(device, &cbai, cbs));

    VkFence fences[8];
    VkFenceCreateInfo fci = {0};
    fci.sType             = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags             = VK_FENCE_CREATE_SIGNALED_BIT;
    for (int i = 0; i < 8; ++i)
        VK_CHECK(vkCreateFence(device, &fci, NULL, &fences[i]));

    int cbIndex        = 0;
    int cbRecording    = 0;
    VkCommandBuffer cb = cbs[0];
    VkCommandBufferBeginInfo bi = {0};
    bi.sType                    = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags                    = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    uint64_t totalSubmits     = 0;
    uint64_t totalCleanups    = 0;
    uint64_t pendingGarbage   = 0;  // garbage from all in-flight submissions
    uint64_t curBatchGarbage  = 0;  // garbage accumulated since last submit
    uint64_t lastBatchGarbage = 0;  // newest in-flight batch (kept by partial cleanup)
    uint64_t maxPendingGarbage = 0;

    uint64_t submitsAtMeasureStart  = 0;
    uint64_t cleanupsAtMeasureStart = 0;
    double t0                       = 0.0;
    const int totalFrames           = warmup + frames;

    for (int f = 0; f < totalFrames; ++f)
    {
        if (f == warmup)
        {
            submitsAtMeasureStart  = totalSubmits;
            cleanupsAtMeasureStart = totalCleanups;
            maxPendingGarbage      = 0;
            t0                     = now_ms();
        }

        size_t cmdsInCb  = 0;
        size_t rpInCb    = 0;
        size_t writeInRp = 0;
        size_t copyBytes = 0;

        if (!cbRecording)
        {
            VK_CHECK(vkWaitForFences(device, 1, &fences[cbIndex], VK_TRUE, UINT64_MAX));
            VK_CHECK(vkResetFences(device, 1, &fences[cbIndex]));
            VK_CHECK(vkResetCommandBuffer(cb, 0));
            VK_CHECK(vkBeginCommandBuffer(cb, &bi));
            cbRecording = 1;
        }

        for (int c = 0; c < cmdsPerFrame; ++c)
        {
            // One "draw/copy" command worth of recorded work.
            VkDeviceSize off = ((VkDeviceSize)(c * 4096)) % (bufSize - 4096);
            vkCmdFillBuffer(cb, buf, off, 256, (uint32_t)c);
            cmdsInCb++;
            writeInRp++;
            if ((c % 16) == 0)
                rpInCb++;
            copyBytes += 64 * 1024;
            curBatchGarbage += garbagePerCmd;
            if (f >= warmup && pendingGarbage + curBatchGarbage > maxPendingGarbage)
                maxPendingGarbage = pendingGarbage + curBatchGarbage;

            // Pressure-adaptive thresholds: aggressive (main-like) while the garbage budget
            // is comfortable, conservative (new-like) once it is half spent.
            uint64_t switchAt = garbageLimit / 2;
            if (pol->adaptive == 2 ||
                (pol->adaptive == 3 && garbageLimit >= 32ull * 1024 * 1024))
                switchAt = garbageLimit * 3 / 4;
            const int pressure = pol->adaptive && pendingGarbage >= switchAt;
            const size_t earlySubmit =
                pressure ? 96 : (pol->adaptive ? 32 : pol->earlySubmitWriteCmdCount);
            const size_t minCmd =
                pressure ? 768 : (pol->adaptive ? 80 : pol->minCommandCountToSubmit);
            const size_t maxRP = pressure ? 96 : (pol->adaptive ? 32 : pol->maxRenderPassCountPerCB);
            const size_t copyLimit = pressure ? (size_t)(48ull * 1024 * 1024)
                                              : (pol->adaptive ? (size_t)(21ull * 1024 * 1024)
                                                               : (size_t)pol->maxBufferToImageCopyBytes);

            int submit = 0;
            // setupDraw early submit threshold (write commands in current render pass).
            if (writeInRp > earlySubmit)
                submit = 1;
            // Outside command buffer copy flush threshold.
            if (copyBytes >= copyLimit)
                submit = 1;
            // Render pass count / min command threshold at FBO boundary (approximated every 16 cmds).
            if ((c % 16) == 0 && (rpInCb >= maxRP || cmdsInCb >= minCmd))
                submit = 1;

            if (submit)
            {
                VK_CHECK(vkEndCommandBuffer(cb));
                VkSubmitInfo si       = {0};
                si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                si.commandBufferCount = 1;
                si.pCommandBuffers    = &cb;
                VK_CHECK(vkQueueSubmit(queue, 1, &si, fences[cbIndex]));
                totalSubmits++;
                cmdsInCb  = 0;
                rpInCb    = 0;
                writeInRp = 0;
                copyBytes = 0;

                // This submission's garbage becomes pending; cleanup reclaims older in-flight
                // batches (keeping the newest one, like kMinInFlightBatchesToKeep = 1).
                pendingGarbage += curBatchGarbage;
                lastBatchGarbage = curBatchGarbage;
                curBatchGarbage  = 0;
                if (pendingGarbage >= garbageLimit)
                {
                    VK_CHECK(vkQueueWaitIdle(queue));
                    totalCleanups++;
                    pendingGarbage = lastBatchGarbage;
                }

                cbIndex = (cbIndex + 1) % 8;
                cb      = cbs[cbIndex];
                VK_CHECK(vkWaitForFences(device, 1, &fences[cbIndex], VK_TRUE, UINT64_MAX));
                VK_CHECK(vkResetFences(device, 1, &fences[cbIndex]));
                VK_CHECK(vkResetCommandBuffer(cb, 0));
                VK_CHECK(vkBeginCommandBuffer(cb, &bi));
                cbRecording = 1;
            }
        }

        // Frame end: flush remaining recorded commands (swap/present path).
        if (cmdsInCb > 0)
        {
            VK_CHECK(vkEndCommandBuffer(cb));
            VkSubmitInfo si       = {0};
            si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1;
            si.pCommandBuffers    = &cb;
            VK_CHECK(vkQueueSubmit(queue, 1, &si, fences[cbIndex]));
            totalSubmits++;
            pendingGarbage += curBatchGarbage;
            lastBatchGarbage = curBatchGarbage;
            curBatchGarbage  = 0;
            if (pendingGarbage >= garbageLimit)
            {
                VK_CHECK(vkQueueWaitIdle(queue));
                totalCleanups++;
                pendingGarbage = lastBatchGarbage;
            }
            cbRecording = 0;
        }
    }

    VK_CHECK(vkDeviceWaitIdle(device));
    double elapsed = now_ms() - t0;

    Stats st;
    st.msPerFrame          = elapsed / frames;
    st.submitsPerFrame     = (double)(totalSubmits - submitsAtMeasureStart) / frames;
    st.cleanupsPerFrame    = (double)(totalCleanups - cleanupsAtMeasureStart) / frames;
    st.maxPendingGarbageMB = (double)maxPendingGarbage / (1024.0 * 1024.0);

    for (int i = 0; i < 8; ++i)
        vkDestroyFence(device, fences[i], NULL);
    vkFreeCommandBuffers(device, pool, 8, cbs);
    return st;
}

int main(int argc, char **argv)
{
    const int frames          = argc > 1 ? atoi(argv[1]) : 300;
    const int cmdsPerFrame    = argc > 2 ? atoi(argv[2]) : 2000;
    const int garbageKBPerCmd = argc > 3 ? atoi(argv[3]) : 64;
    const uint64_t heapMB     = argc > 4 ? (uint64_t)atoll(argv[4]) : 2048;
    const int reps            = argc > 5 ? atoi(argv[5]) : 3;
    const int warmup          = argc > 6 ? atoi(argv[6]) : 60;

    VkApplicationInfo appInfo = {0};
    appInfo.sType             = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName  = "vk_submit_policy_bench";
    appInfo.apiVersion        = VK_API_VERSION_1_1;

    VkInstanceCreateInfo ici = {0};
    ici.sType                = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo     = &appInfo;
    VkInstance instance;
    VK_CHECK(vkCreateInstance(&ici, NULL, &instance));

    uint32_t devCount = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &devCount, NULL));
    if (devCount == 0)
    {
        fprintf(stderr, "no Vulkan physical device\n");
        return 1;
    }
    VkPhysicalDevice *devs = calloc(devCount, sizeof(*devs));
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &devCount, devs));
    VkPhysicalDevice phys = devs[0];
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);

    uint32_t qfCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, NULL);
    VkQueueFamilyProperties *qfs = calloc(qfCount, sizeof(*qfs));
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, qfs);
    uint32_t qf = UINT32_MAX;
    for (uint32_t i = 0; i < qfCount; ++i)
    {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
        {
            qf = i;
            break;
        }
    }
    if (qf == UINT32_MAX)
    {
        fprintf(stderr, "no graphics queue\n");
        return 1;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {0};
    qci.sType                   = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex        = qf;
    qci.queueCount              = 1;
    qci.pQueuePriorities        = &prio;

    VkDeviceCreateInfo dci = {0};
    dci.sType              = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos  = &qci;
    VkDevice device;
    VK_CHECK(vkCreateDevice(phys, &dci, NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, qf, 0, &queue);

    VkCommandPoolCreateInfo cpci = {0};
    cpci.sType                   = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags                   = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex        = qf;
    VkCommandPool pool;
    VK_CHECK(vkCreateCommandPool(device, &cpci, NULL, &pool));

    // A destination buffer for vkCmdFillBuffer commands (4KB..1MB spans).
    const VkDeviceSize kBufSize = 64ull * 1024 * 1024;
    VkBufferCreateInfo bci      = {0};
    bci.sType                   = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size                    = kBufSize;
    bci.usage                   = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode             = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf;
    VK_CHECK(vkCreateBuffer(device, &bci, NULL, &buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buf, &req);

    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(phys, &memProps);
    uint32_t memType = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
    {
        if ((req.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        {
            memType = i;
            break;
        }
    }
    if (memType == UINT32_MAX)
    {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
        {
            if (req.memoryTypeBits & (1u << i))
            {
                memType = i;
                break;
            }
        }
    }
    VkMemoryAllocateInfo mai = {0};
    mai.sType                = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize       = req.size;
    mai.memoryTypeIndex      = memType;
    VkDeviceMemory mem;
    VK_CHECK(vkAllocateMemory(device, &mai, NULL, &mem));
    VK_CHECK(vkBindBufferMemory(device, buf, mem, 0));

    // ghost mode: measure the TextureVk-style overwrite/ghost pattern, comparing
    // "finish on excess garbage" (blocking, current main behavior) vs
    // "submit on excess garbage" (non-blocking, proposed change).
    //   /tmp/vk_submit_policy_bench ghost [iters=3000] [buf_kb=64] [limit_mb=2] [reps=3]
    if (argc > 1 && strcmp(argv[1], "ghost") == 0)
    {
        const int iters      = argc > 2 ? atoi(argv[2]) : 3000;
        const int bufKB      = argc > 3 ? atoi(argv[3]) : 64;
        const double limitMB = argc > 4 ? atof(argv[4]) : 2.0;
        const int reps       = argc > 5 ? atoi(argv[5]) : 3;
        const int warmup     = 200;
        const uint64_t limitBytes  = (uint64_t)(limitMB * 1024.0 * 1024.0);
        const uint64_t hardCapBytes = limitBytes * 2;  // non-blocking policy still drains here

        printf("ghost mode: iters=%d buf=%dKB garbageLimit=%.1fMB reps=%d\n", iters, bufKB,
               limitMB, reps);

        for (int pol = 0; pol < 2; ++pol)
        {
            const char *polName     = pol == 0 ? "finish" : "submit";
            double samples[16]      = {0};
            int nsamp               = reps < 16 ? reps : 16;
            double lastPeakMB       = 0;
            uint64_t lastCleanups   = 0;
            uint64_t lastHardWaits  = 0;

            for (int r = 0; r < nsamp; ++r)
            {
                VkCommandBuffer cbs[8] = {0};
                VkCommandBufferAllocateInfo cbai = {0};
                cbai.sType                       = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
                cbai.commandPool                 = pool;
                cbai.level                       = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                cbai.commandBufferCount          = 8;
                VK_CHECK(vkAllocateCommandBuffers(device, &cbai, cbs));
                VkFence fences[8];
                VkFenceCreateInfo fci = {0};
                fci.sType             = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
                fci.flags             = VK_FENCE_CREATE_SIGNALED_BIT;
                for (int i = 0; i < 8; ++i)
                    VK_CHECK(vkCreateFence(device, &fci, NULL, &fences[i]));

                GhostEntry *ring = calloc(65536, sizeof(*ring));
                size_t head = 0, tail = 0;  // [head, tail)
                uint64_t liveGarbageBytes = 0, maxLiveGarbageBytes = 0;
                uint64_t totalCleanups = 0, totalHardWaits = 0, totalSubmits = 0;
                int cbIndex = 0, cbRecording = 0;
                VkCommandBuffer cb = cbs[0];
                VkCommandBufferBeginInfo bi = {0};
                bi.sType                    = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                bi.flags                    = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

                double t0 = 0.0;
                uint64_t submitsAtStart = 0;
                const int total = warmup + iters;

                for (int i = 0; i < total; ++i)
                {
                    if (i == warmup)
                    {
                        submitsAtStart = totalSubmits;
                        maxLiveGarbageBytes = liveGarbageBytes;
                        t0 = now_ms();
                    }

                    // Allocate a fresh src buffer (the "ghosted" new image/buffer).
                    VkBufferCreateInfo sbci = {0};
                    sbci.sType              = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                    sbci.size               = (VkDeviceSize)bufKB * 1024;
                    sbci.usage              = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
                    VkBuffer src;
                    VK_CHECK(vkCreateBuffer(device, &sbci, NULL, &src));
                    VkMemoryRequirements sreq;
                    vkGetBufferMemoryRequirements(device, src, &sreq);
                    uint32_t smt = UINT32_MAX;
                    for (uint32_t t = 0; t < memProps.memoryTypeCount; ++t)
                    {
                        if ((sreq.memoryTypeBits & (1u << t)) &&
                            (memProps.memoryTypes[t].propertyFlags &
                             (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)))
                        {
                            smt = t;
                            break;
                        }
                    }
                    if (smt == UINT32_MAX)
                        smt = memType;
                    VkMemoryAllocateInfo smai = {0};
                    smai.sType                = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                    smai.allocationSize       = sreq.size;
                    smai.memoryTypeIndex      = smt;
                    VkDeviceMemory smem;
                    VK_CHECK(vkAllocateMemory(device, &smai, NULL, &smem));
                    VK_CHECK(vkBindBufferMemory(device, src, smem, 0));

                    // Only wait when recycling a slot of the 8-entry ring; do not wait right after
                    // submit, which would serialize all submissions and hide the non-blocking path.
                    if (!cbRecording)
                    {
                        cb = cbs[cbIndex];
                        VK_CHECK(vkWaitForFences(device, 1, &fences[cbIndex], VK_TRUE, UINT64_MAX));
                        VK_CHECK(vkResetFences(device, 1, &fences[cbIndex]));
                        VK_CHECK(vkResetCommandBuffer(cb, 0));
                        VK_CHECK(vkBeginCommandBuffer(cb, &bi));
                        cbRecording = 1;
                    }
                    VkBufferCopy region = {0, 0, (VkDeviceSize)bufKB * 1024};
                    vkCmdCopyBuffer(cb, src, buf, 1, &region);
                    VK_CHECK(vkEndCommandBuffer(cb));
                    VkSubmitInfo si       = {0};
                    si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                    si.commandBufferCount = 1;
                    si.pCommandBuffers    = &cb;
                    VK_CHECK(vkQueueSubmit(queue, 1, &si, fences[cbIndex]));
                    totalSubmits++;
                    cbRecording = 0;
                    cbIndex     = (cbIndex + 1) % 8;

                    // Old buffer becomes garbage; it stays alive until GPU use completes.
                    ring[tail].buffer  = src;
                    ring[tail].memory  = smem;
                    ring[tail].cbIndex = cbIndex;
                    tail = (tail + 1) % 65536;
                    liveGarbageBytes += (uint64_t)bufKB * 1024;
                    if (i >= warmup && liveGarbageBytes > maxLiveGarbageBytes)
                        maxLiveGarbageBytes = liveGarbageBytes;

                    if (liveGarbageBytes >= limitBytes)
                    {
                        if (pol == 0)
                        {
                            // finish policy: blocking drain frees everything immediately.
                            VK_CHECK(vkDeviceWaitIdle(device));
                            while (head != tail)
                            {
                                vkDestroyBuffer(device, ring[head].buffer, NULL);
                                vkFreeMemory(device, ring[head].memory, NULL);
                                head = (head + 1) % 65536;
                            }
                            liveGarbageBytes = 0;
                            totalCleanups++;
                            totalHardWaits++;
                        }
                        else
                        {
                            // submit policy: non-blocking sweep of completed batches only.
                            while (head != tail &&
                                   vkGetFenceStatus(device, fences[ring[head].cbIndex]) == VK_SUCCESS)
                            {
                                vkDestroyBuffer(device, ring[head].buffer, NULL);
                                vkFreeMemory(device, ring[head].memory, NULL);
                                head = (head + 1) % 65536;
                                liveGarbageBytes -= (uint64_t)bufKB * 1024;
                            }
                            if (liveGarbageBytes >= hardCapBytes)
                            {
                                VK_CHECK(vkDeviceWaitIdle(device));
                                while (head != tail)
                                {
                                    vkDestroyBuffer(device, ring[head].buffer, NULL);
                                    vkFreeMemory(device, ring[head].memory, NULL);
                                    head = (head + 1) % 65536;
                                }
                                liveGarbageBytes = 0;
                                totalHardWaits++;
                            }
                            totalCleanups++;
                        }
                    }
                }

                VK_CHECK(vkDeviceWaitIdle(device));
                double elapsed = now_ms() - t0;
                while (head != tail)
                {
                    vkDestroyBuffer(device, ring[head].buffer, NULL);
                    vkFreeMemory(device, ring[head].memory, NULL);
                    head = (head + 1) % 65536;
                }
                free(ring);
                samples[r]  = elapsed / iters;
                lastPeakMB  = (double)maxLiveGarbageBytes / (1024.0 * 1024.0);
                lastCleanups  = totalCleanups;
                lastHardWaits = totalHardWaits;
                (void)submitsAtStart;

                for (int i = 0; i < 8; ++i)
                    vkDestroyFence(device, fences[i], NULL);
                vkFreeCommandBuffers(device, pool, 8, cbs);
            }

            qsort(samples, (size_t)nsamp, sizeof(*samples), cmp_double);
            double median = (nsamp % 2) ? samples[nsamp / 2]
                                        : 0.5 * (samples[nsamp / 2 - 1] + samples[nsamp / 2]);
            printf("[%-8s] %9.4f ms/iter  %9.1f iters/s  hardWaits/iter=%7.4f  flushes/iter=%6.3f  "
                   "peakGarbage=%7.1f MB\n",
                   polName, median, 1000.0 / median, (double)lastHardWaits / iters,
                   (double)lastCleanups / iters, lastPeakMB);
        }
        vkDestroyBuffer(device, buf, NULL);
        vkFreeMemory(device, mem, NULL);
        vkDestroyCommandPool(device, pool, NULL);
        vkDestroyDevice(device, NULL);
        free(qfs);
        free(devs);
        vkDestroyInstance(instance, NULL);
        return 0;
    }

    printf("device=%s api=%u.%u frames=%d warmup=%d reps=%d cmds/frame=%d garbage/cmd=%dKB "
           "heap=%lluMB\n",
           props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
           VK_VERSION_MINOR(props.apiVersion), frames, warmup, reps, cmdsPerFrame,
           garbageKBPerCmd, (unsigned long long)heapMB);

    const uint64_t garbagePerCmd = (uint64_t)garbageKBPerCmd * 1024;
    const size_t policyCount     = sizeof(kPolicies) / sizeof(kPolicies[0]);

    for (size_t p = 0; p < policyCount; ++p)
    {
        const Policy *pol = &kPolicies[p];
        const uint64_t garbageLimit =
            (uint64_t)((double)heapMB * 1024.0 * 1024.0 * (double)pol->garbageSizeLimitCoefficient);

        double *samples = calloc((size_t)reps, sizeof(*samples));
        Stats last      = {0};
        for (int r = 0; r < reps; ++r)
        {
            Stats st = run_policy(device, queue, pool, buf, kBufSize, pol, frames, warmup,
                                  cmdsPerFrame, garbagePerCmd, garbageLimit);
            samples[r] = st.msPerFrame;
            last       = st;
        }
        qsort(samples, (size_t)reps, sizeof(*samples), cmp_double);
        double medianMs = (reps % 2) ? samples[reps / 2]
                                     : 0.5 * (samples[reps / 2 - 1] + samples[reps / 2]);
        free(samples);

        printf("[%-8s] %8.3f ms/frame  %7.2f fps  submits/frame=%7.2f  cleanups/frame=%6.3f  "
               "maxPendingGarbage=%6.1f MB\n",
               pol->name, medianMs, 1000.0 / medianMs, last.submitsPerFrame,
               last.cleanupsPerFrame, last.maxPendingGarbageMB);
    }

    vkDestroyBuffer(device, buf, NULL);
    vkFreeMemory(device, mem, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyDevice(device, NULL);
    free(qfs);
    free(devs);
    vkDestroyInstance(instance, NULL);
    return 0;
}
