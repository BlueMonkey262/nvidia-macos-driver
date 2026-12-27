/* Compile trusted main-entry compute SPIR-V using a subset of the Metal layout.
 * cc -O2 -I ~/nvk-build/out/mesa/include bench_nvk_compute.c -o bench
 * MESA_SHADER_CACHE_DISABLE=true ./bench ~/nvk-build/out/libvulkan_nouveau.dylib *.spv
 * Use one process per file for independent peak RSS measurements. No dispatch.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <time.h>

#define CHECK(call) do { VkResult rc = (call); if (rc != VK_SUCCESS) { \
    fprintf(stderr, "%s failed (%d)\n", #call, rc); return 1; } } while (0)
#define LOAD(fn) PFN_##fn fn = (PFN_##fn)get(instance, #fn); \
    if (!fn) { fprintf(stderr, "missing %s\n", #fn); return 1; }

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s NVK_ICD shader.spv [...]\n", argv[0]);
        return 2;
    }
    setbuf(stdout, NULL);
    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) { fprintf(stderr, "%s\n", dlerror()); return 1; }
    PFN_vkGetInstanceProcAddr get = dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!get) { fprintf(stderr, "%s\n", dlerror()); return 1; }
    VkInstance instance = VK_NULL_HANDLE;
    LOAD(vkCreateInstance);
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
    };
    CHECK(vkCreateInstance(&ici, NULL, &instance));
    LOAD(vkEnumeratePhysicalDevices);
    LOAD(vkGetPhysicalDeviceProperties);
    LOAD(vkGetPhysicalDeviceFeatures2);
    LOAD(vkCreateDevice);
    LOAD(vkCreateDescriptorSetLayout);
    LOAD(vkCreatePipelineLayout);
    LOAD(vkCreateShaderModule);
    LOAD(vkCreateComputePipelines);
    LOAD(vkGetPipelineExecutableStatisticsKHR);
    LOAD(vkDestroyPipeline);
    LOAD(vkDestroyShaderModule);
    LOAD(vkDestroyPipelineLayout);
    LOAD(vkDestroyDescriptorSetLayout);
    LOAD(vkDestroyDevice);
    LOAD(vkDestroyInstance);

    VkPhysicalDevice pd;
    uint32_t count = 1;
    CHECK(vkEnumeratePhysicalDevices(instance, &count, &pd));
    if (!count) return 1;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    printf("device=%s\n", props.deviceName);
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR stats = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR,
    };
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &stats,
    };
    VkPhysicalDeviceVulkan11Features f11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12,
    };
    VkPhysicalDeviceFeatures2 features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11,
    };
    vkGetPhysicalDeviceFeatures2(pd, &features);
    if (!stats.pipelineExecutableInfo) return 1;
    float priority = 1;
    VkDeviceQueueCreateInfo queue = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueCount = 1, .pQueuePriorities = &priority,
    };
    const char *ext = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = &ext,
    };
    VkDevice dev;
    CHECK(vkCreateDevice(pd, &dci, NULL, &dev));

    const VkShaderStageFlags cs = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutBinding args[12] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, NULL},
        {640, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, NULL},
    };
    for (unsigned i = 0; i < 8; i++)
        args[4+i] = (VkDescriptorSetLayoutBinding){160+i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, cs, NULL};
    VkDescriptorSetLayoutBinding images = {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 131072, cs, NULL};
    VkDescriptorSetLayout sets[3];
    VkDescriptorSetLayoutCreateInfo set = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 12, .pBindings = args,
    };
    CHECK(vkCreateDescriptorSetLayout(dev, &set, NULL, &sets[0]));
    set.bindingCount = 0;
    CHECK(vkCreateDescriptorSetLayout(dev, &set, NULL, &sets[1]));
    set.bindingCount = 1;
    set.pBindings = &images;
    set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    CHECK(vkCreateDescriptorSetLayout(dev, &set, NULL, &sets[2]));
    VkPushConstantRange push = {cs, 0, 48};
    VkPipelineLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 3, .pSetLayouts = sets,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
    };
    VkPipelineLayout pl;
    CHECK(vkCreatePipelineLayout(dev, &layout, NULL, &pl));
    int failed = 0;
    for (int i = 2; i < argc; ++i) {
        FILE *file = fopen(argv[i], "rb");
        if (!file) { perror(argv[i]); return 1; }
        if (fseek(file, 0, SEEK_END)) return 1;
        long size = ftell(file);
        if (size < 20 || size % 4) return 1;
        rewind(file);
        uint32_t *code = malloc(size);
        if (!code || fread(code, size, 1, file) != 1) return 1;
        fclose(file);
        printf("%s bytes=%ld ", argv[i], size);
        VkShaderModuleCreateInfo module = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = size, .pCode = code,
        };
        VkShaderModule shader;
        CHECK(vkCreateShaderModule(dev, &module, NULL, &shader));
        free(code);
        VkComputePipelineCreateInfo pipeline = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .flags = VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR,
            .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      .stage = cs, .module = shader, .pName = "main"},
            .layout = pl,
        };
        VkPipeline pipe;
        double start = now();
        VkResult result = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &pipeline, NULL, &pipe);
        double elapsed = now() - start;
        struct rusage usage;
        getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
        long kib = usage.ru_maxrss / 1024;
#else
        long kib = usage.ru_maxrss;
#endif
        printf("seconds=%.4f peak_KiB=%ld result=%d", elapsed, kib, result);
        vkDestroyShaderModule(dev, shader, NULL);
        if (result != VK_SUCCESS) { puts(""); failed = 1; continue; }
        VkPipelineExecutableInfoKHR info = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = pipe,
        };
        VkPipelineExecutableStatisticKHR values[32] = {0};
        count = 32;
        for (unsigned j = 0; j < count; ++j)
            values[j].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR;
        CHECK(vkGetPipelineExecutableStatisticsKHR(dev, &info, &count, values));
        for (unsigned j = 0; j < count; ++j)
            if (values[j].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR)
                printf("  %s=%llu", values[j].name, (unsigned long long)values[j].value.u64);
        puts("");
        vkDestroyPipeline(dev, pipe, NULL);
    }
    vkDestroyPipelineLayout(dev, pl, NULL);
    for (unsigned i = 0; i < 3; ++i) vkDestroyDescriptorSetLayout(dev, sets[i], NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(instance, NULL);
    return failed;
}
