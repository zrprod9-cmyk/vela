// Native smoke test for Vela's Vulkan device dispatch. Run with one ICD selected.
// Build with: cc -O2 test_npufg_vrs.c -lvulkan -o test_npufg_vrs
// With the Vela implicit FG layer installed and a VRS-capable ICD selected:
// VELA_NPUFG=1 VELA_VRS=0 ./test_npufg_vrs 1 1
// VELA_NPUFG=1 VELA_VRS=0 ./test_npufg_vrs 0 0
// VELA_NPUFG=1 VELA_VRS=1 ./test_npufg_vrs 1 1
// VELA_NPUFG=1 VELA_VRS=2 ./test_npufg_vrs 1 1
// With an ICD lacking VK_KHR_fragment_shading_rate, use 0 0 in either mode.
// Arguments: 0/1 to disable/enable application VRS, expected function availability.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
    fprintf(stderr, "%s failed: %d\n", #call, r); return 2; } } while (0)

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    int app = atoi(argv[1]), expected = atoi(argv[2]);
    VkApplicationInfo ai = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Vela VRS test", .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai};
    VkInstance instance;
    CHECK(vkCreateInstance(&ici, NULL, &instance));
    uint32_t count = 1;
    VkPhysicalDevice gpu;
    CHECK(vkEnumeratePhysicalDevices(instance, &count, &gpu));
    if (!count) return 2;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(gpu, &props);
    VkQueueFamilyProperties families[64];
    count = 64;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, families);
    uint32_t family = 0;
    while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    if (family == count) return 2;
    float priority = 0.5f;
    VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const char *extension = VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME;
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR,
        .pipelineFragmentShadingRate = VK_TRUE};
    VkDeviceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = app ? &fsr : NULL, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
        .enabledExtensionCount = app, .ppEnabledExtensionNames = app ? &extension : NULL};
    VkDevice dev;
    CHECK(vkCreateDevice(gpu, &info, NULL, &dev));
    PFN_vkCmdSetFragmentShadingRateKHR rate = (PFN_vkCmdSetFragmentShadingRateKHR)
        vkGetDeviceProcAddr(dev, "vkCmdSetFragmentShadingRateKHR");
    printf("%s app=%d rate=%d ", props.deviceName, app, rate != NULL);
    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &pci, NULL, &pool));
    VkCommandBufferAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb;
    CHECK(vkAllocateCommandBuffers(dev, &alloc, &cb));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkExtent2D size = {1, 1};
    VkFragmentShadingRateCombinerOpKHR ops[2] = {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
        VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR};
    VkViewport view = {0, 0, 640, 480, 0, 1};
    VkQueue q;
    vkGetDeviceQueue(dev, family, 0, &q);
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    for (int i = 0; i < 32; ++i) {
        CHECK(vkBeginCommandBuffer(cb, &begin));
        vkCmdSetViewport(cb, 0, 1, &view);
        if (rate && app) rate(cb, &size, ops);
        CHECK(vkEndCommandBuffer(cb));
        CHECK(vkQueueSubmit(q, 1, &submit, VK_NULL_HANDLE));
        CHECK(vkQueueWaitIdle(q));
    }
    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(instance, NULL);
    int ok = (rate != NULL) == expected;
    puts(ok ? "PASS" : "FAIL");
    return !ok;
}
