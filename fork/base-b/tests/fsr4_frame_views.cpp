// Headless test for Fsr4FrameViews.h in the patched OptiScaler tree.
// No rendering. Only event commands are submitted. Never sample a stale view.
#include "Fsr4FrameViews.h"
#include <cstdio>
#include <map>
#include <vector>

#define REQUIRE(expr) do { if (!(expr)) { std::fprintf(stderr, "failed: %s\n", #expr); return 1; } } while (0)

int main()
{
    VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo instanceInfo { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    instanceInfo.pApplicationInfo = &app;
    VkInstance instance;
    REQUIRE(vkCreateInstance(&instanceInfo, nullptr, &instance) == VK_SUCCESS);
    uint32_t count = 0;
    REQUIRE(vkEnumeratePhysicalDevices(instance, &count, nullptr) == VK_SUCCESS && count);
    std::vector<VkPhysicalDevice> devices(count);
    REQUIRE(vkEnumeratePhysicalDevices(instance, &count, devices.data()) == VK_SUCCESS);
    const VkPhysicalDevice gpu = devices.front();
    VkPhysicalDeviceDescriptorBufferPropertiesEXT props {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT };
    VkPhysicalDeviceProperties2 properties { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
    properties.pNext = &props;
    vkGetPhysicalDeviceProperties2(gpu, &properties);
    const auto size = props.sampledImageDescriptorSize;
    if (!size)
    {
        std::fprintf(stderr, "SKIP: %s lacks VK_EXT_descriptor_buffer\n", properties.properties.deviceName);
        vkDestroyInstance(instance, nullptr);
        return 77;
    }
    std::printf("GPU %s, sampled image descriptor size %zu\n", properties.properties.deviceName, size);

    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, families.data());
    uint32_t family = 0;
    while (family < count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT))
        ++family;
    REQUIRE(family < count);
    float priority = 0;
    VkDeviceQueueCreateInfo qi { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qi.queueFamilyIndex = family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &priority;
    VkPhysicalDeviceDescriptorBufferFeaturesEXT db {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT };
    db.descriptorBuffer = VK_TRUE;
    VkPhysicalDeviceBufferDeviceAddressFeatures address {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES };
    address.bufferDeviceAddress = VK_TRUE;
    address.pNext = &db;
    const char* extension = VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME;
    VkDeviceCreateInfo di { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    di.pNext = &address;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = 1;
    di.ppEnabledExtensionNames = &extension;
    VkDevice dev;
    REQUIRE(vkCreateDevice(gpu, &di, nullptr, &dev) == VK_SUCCESS);
    const auto get = reinterpret_cast<PFN_vkGetDescriptorEXT>(vkGetDeviceProcAddr(dev, "vkGetDescriptorEXT"));
    REQUIRE(get);

    VkImageCreateInfo spec { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    spec.imageType = VK_IMAGE_TYPE_2D;
    spec.format = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    spec.extent = { 1130, 636, 1 };
    spec.mipLevels = spec.arrayLayers = 1;
    spec.samples = VK_SAMPLE_COUNT_1_BIT;
    spec.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImage image;
    REQUIRE(vkCreateImage(dev, &spec, nullptr, &image) == VK_SUCCESS);
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, image, &req);
    const auto stride = (req.size + req.alignment - 1) & ~(req.alignment - 1);
    VkMemoryAllocateInfo alloc { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    alloc.allocationSize = 2 * stride;
    REQUIRE(req.memoryTypeBits);
    while (!(req.memoryTypeBits & (1u << alloc.memoryTypeIndex)))
        ++alloc.memoryTypeIndex;
    VkDeviceMemory memory;
    REQUIRE(vkAllocateMemory(dev, &alloc, nullptr, &memory) == VK_SUCCESS);

    constexpr unsigned slots = 16;
    Fsr4FrameViews<slots> views;
    VkQueue queue;
    vkGetDeviceQueue(dev, family, 0, &queue);
    VkCommandPool pool;
    VkCommandPoolCreateInfo pi { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pi.queueFamilyIndex = family;
    REQUIRE(vkCreateCommandPool(dev, &pi, nullptr, &pool) == VK_SUCCESS);
    VkCommandBuffer commands[slots];
    VkCommandBufferAllocateInfo ai { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    ai.commandPool = pool;
    ai.commandBufferCount = slots;
    REQUIRE(vkAllocateCommandBuffers(dev, &ai, commands) == VK_SUCCESS);
    VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submit.commandBufferCount = slots;
    submit.pCommandBuffers = commands;

    using Descriptor = std::vector<unsigned char>;
    auto read = [&](VkImageView view) {
        Descriptor bytes(size);
        VkDescriptorImageInfo src {};
        src.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        src.imageView = view;
        VkDescriptorGetInfoEXT info { VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT };
        info.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        info.data.pSampledImage = &src;
        get(dev, &info, size, bytes.data());
        return bytes;
    };
    // Constant format. Keep only the first descriptor bytes for each handle.
    std::map<uintptr_t, Descriptor> original;
    unsigned stale = 0, mismatches = 0;
    for (unsigned round = 0; round < 4; ++round)
    {
        REQUIRE(vkResetCommandPool(dev, pool, 0) == VK_SUCCESS);
        for (unsigned i = 0; i < slots; ++i)
        {
            REQUIRE(views.index() == i && views.begin(dev));
            if (round || i)
                REQUIRE(vkCreateImage(dev, &spec, nullptr, &image) == VK_SUCCESS);
            REQUIRE(vkBindImageMemory(dev, image, memory, stride * (i % 2)) == VK_SUCCESS);
            VkImageViewCreateInfo vi { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            vi.image = image;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = spec.format;
            vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            VkImageView reference;
            REQUIRE(vkCreateImageView(dev, &vi, nullptr, &reference) == VK_SUCCESS);
            const auto expected = read(reference);
            const auto key = reinterpret_cast<uintptr_t>(image);
            stale += original.emplace(key, expected).first->second != expected;
            vkDestroyImageView(dev, reference, nullptr);
            auto make = [&]() { return views.create(dev, image, spec.format, VK_IMAGE_ASPECT_COLOR_BIT); };
            if (i == 0) // Simulate preparation aborted before recording.
                REQUIRE(make() && views.begin(dev) && views.index() == 0);
            for (unsigned j = 0; j < 4; ++j)
            {
                auto fresh = make();
                REQUIRE(fresh);
                mismatches += read(fresh) != expected;
            }
            REQUIRE(!make());
            REQUIRE(vkBeginCommandBuffer(commands[i], &begin) == VK_SUCCESS);
            views.finish(commands[i]);
            REQUIRE(vkEndCommandBuffer(commands[i]) == VK_SUCCESS);
            vkDestroyImage(dev, image, nullptr);
        }
        REQUIRE(!views.begin(dev)); // No events have been submitted yet.
        REQUIRE(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
        REQUIRE(vkQueueWaitIdle(queue) == VK_SUCCESS);
    }
    REQUIRE(views.begin(dev));
    views.release(dev);
    vkDestroyCommandPool(dev, pool, nullptr);
    vkFreeMemory(dev, memory, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(instance, nullptr);
    std::printf("images=64 keys=%zu cached_mismatch=%u fresh_views=256 fresh_mismatch=%u busy_rejected=4\n",
                original.size(), stale, mismatches);
    REQUIRE(mismatches == 0);
    return 0;
}
