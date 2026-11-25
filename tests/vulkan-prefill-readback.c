/* SPDX-License-Identifier: MIT */
/* Real Vulkan command-buffer eligibility checks. No window, game, or saved data. */
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FUNCTIONS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceFeatures2) X(EnumerateDeviceExtensionProperties) X(CreateDevice) \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateImage) X(DestroyImage) \
    X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) \
    X(CmdClearColorImage) X(CmdCopyImageToBuffer) X(CmdExecuteCommands) \
    X(CreateFence) X(DestroyFence) X(ResetFences) X(QueueSubmit) X(WaitForFences) \
    X(DeviceWaitIdle) X(MapMemory) X(UnmapMemory) X(InvalidateMappedMemoryRanges)
#define DECLARE(name) PFN_vk##name name;
static struct { FUNCTIONS(DECLARE) } api;
#undef DECLARE

static void check(VkResult result, const char *operation)
{
    if (result != VK_SUCCESS) {
        fprintf(stderr, "FAIL %s result=%d\n", operation, result);
        exit(1);
    }
}
#define CHECK(call) check((call), #call)

static uint32_t memory_type(const VkPhysicalDeviceMemoryProperties *properties,
                            uint32_t bits, VkMemoryPropertyFlags required)
{
    for (uint32_t i = 0; i < properties->memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (properties->memoryTypes[i].propertyFlags & required) == required)
            return i;
    fputs("FAIL no suitable memory type\n", stderr);
    exit(1);
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "one-time") && strcmp(argv[1], "secondary") &&
                     strcmp(argv[1], "simultaneous") && strcmp(argv[1], "uab"))) {
        fputs("Usage: vulkan-prefill-readback.exe one-time|secondary|simultaneous|uab\n", stderr);
        return 2;
    }
    int secondary = !strcmp(argv[1], "secondary");
    int simultaneous = !strcmp(argv[1], "simultaneous");
    int uab = !strcmp(argv[1], "uab");
    HMODULE library = LoadLibraryW(L"vulkan-1.dll");
    PFN_vkGetInstanceProcAddr get = library ? (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(library, "vkGetInstanceProcAddr") : NULL;
    if (!get) { fputs("FAIL Vulkan loader\n", stderr); return 1; }
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)get(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create_instance) { fputs("FAIL vkCreateInstance\n", stderr); return 1; }
    VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "prefill-readback", .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
    VkInstance instance;
    CHECK(create_instance(&instance_info, NULL, &instance));
#define LOAD(name) do { \
    api.name = (PFN_vk##name)get(instance, "vk" #name); \
    if (!api.name) { fprintf(stderr, "FAIL vk%s\n", #name); return 1; } \
} while (0);
    FUNCTIONS(LOAD)
#undef LOAD
    uint32_t count = 0;
    CHECK(api.EnumeratePhysicalDevices(instance, &count, NULL));
    if (!count) { fputs("FAIL no Vulkan device\n", stderr); return 1; }
    VkPhysicalDevice *physical_devices = calloc(count, sizeof(*physical_devices));
    if (!physical_devices) return 1;
    CHECK(api.EnumeratePhysicalDevices(instance, &count, physical_devices));
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties;
    for (uint32_t i = 0; i < count; ++i) {
        api.GetPhysicalDeviceProperties(physical_devices[i], &properties);
        if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU || properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            physical = physical_devices[i];
            break;
        }
    }
    free(physical_devices);
    if (!physical) { fputs("FAIL no hardware GPU\n", stderr); return 1; }
    printf("GPU=%s mode=%s\n", properties.deviceName, argv[1]);
    api.GetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
    VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
    if (!families) return 1;
    api.GetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i)
        if (families[i].queueCount && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { family = i; break; }
    free(families);
    if (family == UINT32_MAX) { fputs("FAIL no graphics queue\n", stderr); return 1; }
    CHECK(api.EnumerateDeviceExtensionProperties(physical, NULL, &count, NULL));
    VkExtensionProperties *extensions = calloc(count, sizeof(*extensions));
    if (count && !extensions) return 1;
    CHECK(api.EnumerateDeviceExtensionProperties(physical, NULL, &count, extensions));
    const char *enabled_extensions[2];
    uint32_t enabled_count = 0;
    int indexing_extension = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (!strcmp(extensions[i].extensionName, "VK_KHR_portability_subset"))
            enabled_extensions[enabled_count++] = "VK_KHR_portability_subset";
        if (!strcmp(extensions[i].extensionName, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME)) indexing_extension = 1;
    }
    free(extensions);
    VkPhysicalDeviceDescriptorIndexingFeatures indexing = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
    if (uab) {
        if (!indexing_extension) { fputs("FAIL descriptor indexing extension unavailable\n", stderr); return 1; }
        VkPhysicalDeviceFeatures2 available = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &indexing};
        api.GetPhysicalDeviceFeatures2(physical, &available);
        if (!indexing.descriptorBindingUniformBufferUpdateAfterBind) { fputs("FAIL uniform buffer UpdateAfterBind unavailable\n", stderr); return 1; }
        indexing = (VkPhysicalDeviceDescriptorIndexingFeatures){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
            .descriptorBindingUniformBufferUpdateAfterBind = VK_TRUE};
        enabled_extensions[enabled_count++] = VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME;
    }
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = uab ? &indexing : NULL, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = enabled_count, .ppEnabledExtensionNames = enabled_extensions};
    VkDevice device;
    CHECK(api.CreateDevice(physical, &device_info, NULL, &device));
    VkQueue queue;
    api.GetDeviceQueue(device, family, 0, &queue);
    VkPhysicalDeviceMemoryProperties memory;
    api.GetPhysicalDeviceMemoryProperties(physical, &memory);
    VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {128, 128, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage image;
    CHECK(api.CreateImage(device, &image_info, NULL, &image));
    VkMemoryRequirements requirements;
    api.GetImageMemoryRequirements(device, image, &requirements);
    VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size, .memoryTypeIndex = memory_type(&memory, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory image_memory;
    CHECK(api.AllocateMemory(device, &allocation, NULL, &image_memory));
    CHECK(api.BindImageMemory(device, image, image_memory, 0));
    VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 128 * 128 * 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buffer;
    CHECK(api.CreateBuffer(device, &buffer_info, NULL, &buffer));
    api.GetBufferMemoryRequirements(device, buffer, &requirements);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = memory_type(&memory, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkMemoryPropertyFlags host_flags = memory.memoryTypes[allocation.memoryTypeIndex].propertyFlags;
    VkDeviceMemory buffer_memory;
    CHECK(api.AllocateMemory(device, &allocation, NULL, &buffer_memory));
    CHECK(api.BindBufferMemory(device, buffer, buffer_memory, 0));
    VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    VkCommandPool pool;
    CHECK(api.CreateCommandPool(device, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo command_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer primary, commands;
    CHECK(api.AllocateCommandBuffers(device, &command_info, &primary));
    commands = primary;
    if (secondary) {
        command_info.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        CHECK(api.AllocateCommandBuffers(device, &command_info, &commands));
    }
    VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = simultaneous ? VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = secondary ? &inheritance : NULL};
    CHECK(api.BeginCommandBuffer(commands, &begin));
    VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    api.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
    const VkClearColorValue color = {{0.25f, 0.5f, 0.75f, 1.0f}};
    api.CmdClearColorImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &barrier.subresourceRange);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    api.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {128, 128, 1}};
    api.CmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
    VkBufferMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer, .size = VK_WHOLE_SIZE};
    api.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &host, 0, NULL);
    CHECK(api.EndCommandBuffer(commands));
    if (secondary) {
        begin.pInheritanceInfo = NULL;
        CHECK(api.BeginCommandBuffer(primary, &begin));
        api.CmdExecuteCommands(primary, 1, &commands);
        CHECK(api.EndCommandBuffer(primary));
    }
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(api.CreateFence(device, &fence_info, NULL, &fence));
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &primary};
    CHECK(api.QueueSubmit(queue, 1, &submit, fence));
    CHECK(api.WaitForFences(device, 1, &fence, VK_TRUE, 30000000000ULL));
    unsigned char *mapped;
    CHECK(api.MapMemory(device, buffer_memory, 0, VK_WHOLE_SIZE, 0, (void **)&mapped));
    if (!(host_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = buffer_memory, .size = VK_WHOLE_SIZE};
        CHECK(api.InvalidateMappedMemoryRanges(device, 1, &range));
    }
    const int expected[4] = {64, 128, 191, 255};
    for (unsigned int i = 0; i < 128 * 128 * 4; ++i) {
        if (abs((int)mapped[i] - expected[i % 4]) > 1) {
            fprintf(stderr, "FAIL mode=%s byte=%u actual=%u expected=%d\n", argv[1], i, mapped[i], expected[i % 4]);
            return 1;
        }
    }
    api.UnmapMemory(device, buffer_memory);
    CHECK(api.DeviceWaitIdle(device));
    api.DestroyFence(device, fence, NULL);
    api.DestroyCommandPool(device, pool, NULL);
    api.DestroyBuffer(device, buffer, NULL);
    api.DestroyImage(device, image, NULL);
    api.FreeMemory(device, buffer_memory, NULL);
    api.FreeMemory(device, image_memory, NULL);
    api.DestroyDevice(device, NULL);
    api.DestroyInstance(instance, NULL);
    FreeLibrary(library);
    printf("PASS mode=%s clear_readback=128x128 rgba=64,128,191,255 tolerance=1 hardware=yes swapchain_tested=no\n", argv[1]);
    return 0;
}
