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
} Policy;

static const Policy kPolicies[] = {
    // New scheme: official values scaled ~75% for garbage cleanup and early submission only.
    {"new", 768, 96, 96, 48ull * 1024 * 1024, 0.15f},
    // Candidate: same as new but early submit lowered from 96 to 64 (closer to main's overlap).
    {"new64", 768, 96, 64, 48ull * 1024 * 1024, 0.15f},
    // Upstream google/angle official thresholds.
    {"official", 1024, 128, 128, 64ull * 1024 * 1024, 0.20f},
    // Fork main thresholds.
    {"main", 80, 32, 32, 21ull * 1024 * 1024, 0.08f},
};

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

            int submit = 0;
            // setupDraw early submit threshold (write commands in current render pass).
            if (writeInRp > pol->earlySubmitWriteCmdCount)
                submit = 1;
            // Outside command buffer copy flush threshold.
            if (copyBytes >= (size_t)pol->maxBufferToImageCopyBytes)
                submit = 1;
            // Render pass count / min command threshold at FBO boundary (approximated every 16 cmds).
            if ((c % 16) == 0 && (rpInCb >= pol->maxRenderPassCountPerCB ||
                                  cmdsInCb >= pol->minCommandCountToSubmit))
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
