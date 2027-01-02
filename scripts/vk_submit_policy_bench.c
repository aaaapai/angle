// Standalone Vulkan policy simulator for the three ANGLE submission/garbage schemes:
//   new      : upstream official thresholds, but garbage cleanup / early submit slightly more frequent
//   official : upstream google/angle thresholds
//   main     : aaaapai/angle fork main thresholds
//
// It creates a real Vulkan device/queue/command pool and replays a deterministic per-frame command
// recording + garbage pattern under each policy, measuring wall-clock frame time, vkQueueSubmit
// count and queue-wait (cleanup) count.  No window/surface is required.
//
// Build:  cc -O2 -o /tmp/vk_submit_policy_bench scripts/vk_submit_policy_bench.c -lvulkan
// Run:    /tmp/vk_submit_policy_bench [frames=300] [cmds_per_frame=2000] [garbage_kb_per_cmd=64] [heap_mb=2048]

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
    // Upstream google/angle official thresholds.
    {"official", 1024, 128, 128, 64ull * 1024 * 1024, 0.20f},
    // Fork main thresholds.
    {"main", 80, 32, 32, 21ull * 1024 * 1024, 0.08f},
};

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

int main(int argc, char **argv)
{
    const int frames            = argc > 1 ? atoi(argv[1]) : 300;
    const int cmdsPerFrame      = argc > 2 ? atoi(argv[2]) : 2000;
    const int garbageKBPerCmd   = argc > 3 ? atoi(argv[3]) : 64;
    const uint64_t heapMB       = argc > 4 ? (uint64_t)atoll(argv[4]) : 2048;

    VkApplicationInfo appInfo = {0};
    appInfo.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName   = "vk_submit_policy_bench";
    appInfo.apiVersion         = VK_API_VERSION_1_1;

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

    printf("device=%s api=%u.%u frames=%d cmds/frame=%d garbage/cmd=%dKB heap=%lluMB\n",
           props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
           VK_VERSION_MINOR(props.apiVersion), frames, cmdsPerFrame, garbageKBPerCmd,
           (unsigned long long)heapMB);

    const uint64_t garbagePerCmd = (uint64_t)garbageKBPerCmd * 1024;
    const size_t policyCount     = sizeof(kPolicies) / sizeof(kPolicies[0]);

    for (size_t p = 0; p < policyCount; ++p)
    {
        const Policy *pol = &kPolicies[p];
        const uint64_t garbageLimit =
            (uint64_t)((double)heapMB * 1024.0 * 1024.0 * (double)pol->garbageSizeLimitCoefficient);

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

        uint64_t totalSubmits = 0, totalCleanups = 0, maxPendingGarbage = 0;
        uint64_t pendingGarbage = 0;

        int cbIndex     = 0;
        int cbRecording = 0;
        VkCommandBuffer cb = cbs[0];
        VkCommandBufferBeginInfo bi = {0};
        bi.sType                    = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags                    = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        double t0 = now_ms();
        for (int f = 0; f < frames; ++f)
        {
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
                VkDeviceSize off = ((VkDeviceSize)(c * 4096)) % (kBufSize - 4096);
                vkCmdFillBuffer(cb, buf, off, 256, (uint32_t)c);
                cmdsInCb++;
                writeInRp++;
                if ((c % 16) == 0)
                    rpInCb++;
                copyBytes += 64 * 1024;
                pendingGarbage += garbagePerCmd;
                if (pendingGarbage > maxPendingGarbage)
                    maxPendingGarbage = pendingGarbage;

                int submit = 0;
                // setupDraw early submit threshold (write commands in current render pass).
                if (writeInRp > pol->earlySubmitWriteCmdCount)
                {
                    submit = 1;
                }
                // Outside command buffer copy flush threshold.
                if (copyBytes >= (size_t)pol->maxBufferToImageCopyBytes)
                {
                    submit = 1;
                }
                // Render pass count / min command threshold at FBO boundary (approximated every 16 cmds).
                if ((c % 16) == 0 && (rpInCb >= pol->maxRenderPassCountPerCB ||
                                      cmdsInCb >= pol->minCommandCountToSubmit))
                {
                    submit = 1;
                }

                if (submit)
                {
                    VK_CHECK(vkEndCommandBuffer(cb));
                    VkSubmitInfo si = {0};
                    si.sType        = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                    si.commandBufferCount = 1;
                    si.pCommandBuffers    = &cb;
                    VK_CHECK(vkQueueSubmit(queue, 1, &si, fences[cbIndex]));
                    totalSubmits++;
                    cmdsInCb  = 0;
                    rpInCb    = 0;
                    writeInRp = 0;
                    copyBytes = 0;

                    // Pending garbage is retired by cleanupSomeGarbage() on submit; if it exceeds
                    // the policy limit, the queue is waited on and garbage is flushed.
                    if (pendingGarbage >= garbageLimit)
                    {
                        VK_CHECK(vkQueueWaitIdle(queue));
                        totalCleanups++;
                        pendingGarbage = 0;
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
                VkSubmitInfo si = {0};
                si.sType        = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                si.commandBufferCount = 1;
                si.pCommandBuffers    = &cb;
                VK_CHECK(vkQueueSubmit(queue, 1, &si, fences[cbIndex]));
                totalSubmits++;
                if (pendingGarbage >= garbageLimit)
                {
                    VK_CHECK(vkQueueWaitIdle(queue));
                    totalCleanups++;
                    pendingGarbage = 0;
                }
                cbRecording = 0;
            }
        }

        // Let the last submissions retire.
        VK_CHECK(vkDeviceWaitIdle(device));
        double elapsed = now_ms() - t0;

        printf("[%-8s] %8.3f ms/frame  %7.2f fps  submits/frame=%7.2f  cleanups/frame=%6.3f  "
               "maxPendingGarbage=%6.1f MB\n",
               pol->name, elapsed / frames, 1000.0 * frames / elapsed,
               (double)totalSubmits / frames, (double)totalCleanups / frames,
               (double)maxPendingGarbage / (1024.0 * 1024.0));
        (void)policyCount;

        for (int i = 0; i < 8; ++i)
            vkDestroyFence(device, fences[i], NULL);
        vkFreeCommandBuffers(device, pool, 8, cbs);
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
