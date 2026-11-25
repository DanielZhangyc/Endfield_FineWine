/* SPDX-License-Identifier: MIT */
/* Offscreen hardware graphics/descriptor/reset validation, without a game or window.
 * Generate shader headers with glslangValidator -V --target-env vulkan1.1
 *   --vn graphics_vertex -o tests/vulkan-graphics-readback-vert.h tests/vulkan-graphics-readback.vert
 * and --vn graphics_fragment -o tests/vulkan-graphics-readback-frag.h tests/vulkan-graphics-readback.frag.
 * Build: x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror
 *   -Ibuild/moltenvk-prefill-experiment/vulkan-headers/include
 *   tests/vulkan-graphics-readback.c -o build/moltenvk-prefill-experiment/vulkan-graphics-readback.exe
 */
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vulkan-graphics-readback-vert.h"
#include "vulkan-graphics-readback-frag.h"

enum { WIDTH = 128, HEIGHT = 128, DEFAULT_ITERATIONS = 256, BYTES = WIDTH * HEIGHT * 4 };
#define FUNCTIONS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(EnumerateDeviceExtensionProperties) X(CreateDevice) X(DestroyDevice) X(GetDeviceQueue) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) \
    X(FreeMemory) X(BindImageMemory) X(CreateImageView) X(DestroyImageView) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdClearColorImage) \
    X(CmdCopyImageToBuffer) X(CmdExecuteCommands) X(CmdBeginRenderPass) X(CmdEndRenderPass) \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdDraw) X(CreateRenderPass) \
    X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateSampler) \
    X(DestroySampler) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) \
    X(UpdateDescriptorSets) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateGraphicsPipelines) X(DestroyPipeline) \
    X(CreateFence) X(DestroyFence) X(ResetFences) X(QueueSubmit) X(WaitForFences) \
    X(MapMemory) X(UnmapMemory) X(InvalidateMappedMemoryRanges)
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

struct image {
    VkImage handle;
    VkDeviceMemory memory;
    VkImageView view;
};

static struct image create_image(VkDevice device, const VkPhysicalDeviceMemoryProperties *memory,
                                 VkImageUsageFlags usage)
{
    struct image image;
    VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {WIDTH, HEIGHT, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    CHECK(api.CreateImage(device, &info, NULL, &image.handle));
    VkMemoryRequirements requirements;
    api.GetImageMemoryRequirements(device, image.handle, &requirements);
    VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type(memory, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    CHECK(api.AllocateMemory(device, &allocation, NULL, &image.memory));
    CHECK(api.BindImageMemory(device, image.handle, image.memory, 0));
    VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image.handle, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = info.format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    CHECK(api.CreateImageView(device, &view, NULL, &image.view));
    return image;
}

static void image_barrier(VkCommandBuffer commands, VkImage image, VkImageLayout old_layout,
                          VkImageLayout new_layout, VkAccessFlags source_access, VkAccessFlags destination_access,
                          VkPipelineStageFlags source_stage, VkPipelineStageFlags destination_stage)
{
    VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = source_access, .dstAccessMask = destination_access,
        .oldLayout = old_layout, .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    api.CmdPipelineBarrier(commands, source_stage, destination_stage, 0, 0, NULL, 0, NULL, 1, &barrier);
}

int main(int argc, char **argv)
{
    if ((argc != 2 && argc != 3) || (strcmp(argv[1], "one-time") && strcmp(argv[1], "secondary") && strcmp(argv[1], "simultaneous"))) {
        fputs("Usage: vulkan-graphics-readback.exe one-time|secondary|simultaneous [iterations:1..4096]\n", stderr);
        return 2;
    }
    unsigned int iterations = DEFAULT_ITERATIONS;
    if (argc == 3) {
        if (!argv[2][0] || strspn(argv[2], "0123456789") != strlen(argv[2])) {
            fputs("FAIL iterations must be an integer in 1..4096\n", stderr);
            return 2;
        }
        errno = 0;
        unsigned long value = strtoul(argv[2], NULL, 10);
        if (errno == ERANGE || value < 1 || value > 4096) {
            fputs("FAIL iterations must be an integer in 1..4096\n", stderr);
            return 2;
        }
        iterations = (unsigned int)value;
    }
    const int secondary = !strcmp(argv[1], "secondary");
    const int simultaneous = !strcmp(argv[1], "simultaneous");
    HMODULE library = LoadLibraryW(L"vulkan-1.dll");
    PFN_vkGetInstanceProcAddr get = library ? (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(library, "vkGetInstanceProcAddr") : NULL;
    if (!get) { fputs("FAIL Vulkan loader\n", stderr); return 1; }
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)get(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create_instance) { fputs("FAIL vkCreateInstance\n", stderr); return 1; }
    VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "graphics-readback", .apiVersion = VK_API_VERSION_1_1};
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
    if (!physical_devices) { fputs("FAIL device allocation\n", stderr); return 1; }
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
    printf("GPU=%s mode=%s rounds=%u\n", properties.deviceName, argv[1], iterations);
    api.GetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
    VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
    if (!families) { fputs("FAIL queue allocation\n", stderr); return 1; }
    api.GetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i)
        if (families[i].queueCount && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { family = i; break; }
    free(families);
    if (family == UINT32_MAX) { fputs("FAIL no graphics queue\n", stderr); return 1; }
    CHECK(api.EnumerateDeviceExtensionProperties(physical, NULL, &count, NULL));
    VkExtensionProperties *extensions = calloc(count, sizeof(*extensions));
    if (count && !extensions) { fputs("FAIL extension allocation\n", stderr); return 1; }
    CHECK(api.EnumerateDeviceExtensionProperties(physical, NULL, &count, extensions));
    const char *enabled_extensions[1];
    uint32_t enabled_count = 0;
    for (uint32_t i = 0; i < count; ++i)
        if (!strcmp(extensions[i].extensionName, "VK_KHR_portability_subset"))
            enabled_extensions[enabled_count++] = "VK_KHR_portability_subset";
    free(extensions);
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = enabled_count, .ppEnabledExtensionNames = enabled_extensions};
    VkDevice device;
    CHECK(api.CreateDevice(physical, &device_info, NULL, &device));
    VkQueue queue;
    api.GetDeviceQueue(device, family, 0, &queue);
    VkPhysicalDeviceMemoryProperties memory;
    api.GetPhysicalDeviceMemoryProperties(physical, &memory);
    struct image textures[2] = {
        create_image(device, &memory, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT),
        create_image(device, &memory, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)};
    struct image target = create_image(device, &memory, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

    VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BYTES,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buffer;
    CHECK(api.CreateBuffer(device, &buffer_info, NULL, &buffer));
    VkMemoryRequirements requirements;
    api.GetBufferMemoryRequirements(device, buffer, &requirements);
    VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type(&memory, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
    const VkMemoryPropertyFlags host_flags = memory.memoryTypes[allocation.memoryTypeIndex].propertyFlags;
    VkDeviceMemory buffer_memory;
    CHECK(api.AllocateMemory(device, &allocation, NULL, &buffer_memory));
    CHECK(api.BindBufferMemory(device, buffer, buffer_memory, 0));
    unsigned char *mapped;
    CHECK(api.MapMemory(device, buffer_memory, 0, VK_WHOLE_SIZE, 0, (void **)&mapped));

    VkAttachmentDescription attachment = {.format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference reference = {.attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &reference};
    VkRenderPassCreateInfo render_info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass};
    VkRenderPass render_pass;
    CHECK(api.CreateRenderPass(device, &render_info, NULL, &render_pass));
    VkFramebufferCreateInfo framebuffer_info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = render_pass, .attachmentCount = 1, .pAttachments = &target.view,
        .width = WIDTH, .height = HEIGHT, .layers = 1};
    VkFramebuffer framebuffer;
    CHECK(api.CreateFramebuffer(device, &framebuffer_info, NULL, &framebuffer));
    VkSamplerCreateInfo sampler_info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkSampler sampler;
    CHECK(api.CreateSampler(device, &sampler_info, NULL, &sampler));
    VkDescriptorSetLayoutBinding binding = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
    VkDescriptorSetLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &binding};
    VkDescriptorSetLayout descriptor_layout;
    CHECK(api.CreateDescriptorSetLayout(device, &layout_info, NULL, &descriptor_layout));
    VkDescriptorPoolSize pool_size = {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1};
    VkDescriptorPoolCreateInfo descriptor_pool_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size};
    VkDescriptorPool descriptor_pool;
    CHECK(api.CreateDescriptorPool(device, &descriptor_pool_info, NULL, &descriptor_pool));
    VkDescriptorSetAllocateInfo descriptor_allocate = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &descriptor_layout};
    VkDescriptorSet descriptor;
    CHECK(api.AllocateDescriptorSets(device, &descriptor_allocate, &descriptor));
    VkPipelineLayoutCreateInfo pipeline_layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &descriptor_layout};
    VkPipelineLayout pipeline_layout;
    CHECK(api.CreatePipelineLayout(device, &pipeline_layout_info, NULL, &pipeline_layout));
    VkShaderModuleCreateInfo shader_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(graphics_vertex), .pCode = graphics_vertex};
    VkShaderModule vertex, fragment;
    CHECK(api.CreateShaderModule(device, &shader_info, NULL, &vertex));
    shader_info.codeSize = sizeof(graphics_fragment);
    shader_info.pCode = graphics_fragment;
    CHECK(api.CreateShaderModule(device, &shader_info, NULL, &fragment));
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vertex, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = fragment, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vertex_input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport viewport = {.width = WIDTH, .height = HEIGHT, .maxDepth = 1.0f};
    VkRect2D scissor = {.extent = {WIDTH, HEIGHT}};
    VkPipelineViewportStateCreateInfo viewport_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor};
    VkPipelineRasterizationStateCreateInfo raster = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo multisample = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState blend_attachment = {.colorWriteMask = VK_COLOR_COMPONENT_R_BIT |
        VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
    VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &blend_attachment};
    VkGraphicsPipelineCreateInfo pipeline_info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vertex_input, .pInputAssemblyState = &assembly,
        .pViewportState = &viewport_info, .pRasterizationState = &raster, .pMultisampleState = &multisample,
        .pColorBlendState = &blend, .layout = pipeline_layout, .renderPass = render_pass};
    VkPipeline pipeline;
    CHECK(api.CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));
    VkCommandPoolCreateInfo command_pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
    VkCommandPool command_pool;
    CHECK(api.CreateCommandPool(device, &command_pool_info, NULL, &command_pool));
    VkCommandBufferAllocateInfo command_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = command_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer primary, drawing;
    CHECK(api.AllocateCommandBuffers(device, &command_info, &primary));
    drawing = primary;
    if (secondary) {
        command_info.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        CHECK(api.AllocateCommandBuffers(device, &command_info, &drawing));
    }
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(api.CreateFence(device, &fence_info, NULL, &fence));
    VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
        .renderPass = render_pass, .subpass = 0, .framebuffer = framebuffer};
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &primary};
    const unsigned char colors[4][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255}};
    int texture_initialized[2] = {0, 0};
    for (unsigned int round = 0; round < iterations; ++round) {
        const unsigned int index = round % 2;
        const unsigned char *expected = colors[round % 4];
        /* Each previous submission has completed before descriptor updates or resets. */
        CHECK(api.ResetCommandBuffer(primary, 0));
        if (secondary) CHECK(api.ResetCommandBuffer(drawing, 0));
        if (round) CHECK(api.ResetFences(device, 1, &fence));
        VkDescriptorImageInfo image_info = {.sampler = sampler, .imageView = textures[index].view,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = descriptor,
            .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &image_info};
        api.UpdateDescriptorSets(device, 1, &write, 0, NULL);
        VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = simultaneous ? VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        CHECK(api.BeginCommandBuffer(primary, &begin));
        const int initialized = texture_initialized[index];
        image_barrier(primary, textures[index].handle,
            initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, initialized ? VK_ACCESS_SHADER_READ_BIT : 0,
            VK_ACCESS_TRANSFER_WRITE_BIT, initialized ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkClearColorValue color = {{expected[0] / 255.0f, expected[1] / 255.0f, expected[2] / 255.0f, 1.0f}};
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        api.CmdClearColorImage(primary, textures[index].handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
        image_barrier(primary, textures[index].handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        texture_initialized[index] = 1;
        image_barrier(primary, target.handle, round ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, round ? VK_ACCESS_TRANSFER_READ_BIT : 0,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, round ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        VkClearValue sentinel = {.color = {{1.0f, 0.0f, 1.0f, 0.0f}}};
        VkRenderPassBeginInfo render_begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = render_pass, .framebuffer = framebuffer, .renderArea = {.extent = {WIDTH, HEIGHT}},
            .clearValueCount = 1, .pClearValues = &sentinel};
        api.CmdBeginRenderPass(primary, &render_begin, secondary ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS : VK_SUBPASS_CONTENTS_INLINE);
        if (secondary) {
            begin.flags |= VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
            begin.pInheritanceInfo = &inheritance;
            CHECK(api.BeginCommandBuffer(drawing, &begin));
        }
        api.CmdBindPipeline(drawing, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        api.CmdBindDescriptorSets(drawing, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &descriptor, 0, NULL);
        api.CmdDraw(drawing, 3, 1, 0, 0);
        if (secondary) {
            CHECK(api.EndCommandBuffer(drawing));
            api.CmdExecuteCommands(primary, 1, &drawing);
        }
        api.CmdEndRenderPass(primary);
        image_barrier(primary, target.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = round ? VK_ACCESS_HOST_READ_BIT : 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = buffer, .size = VK_WHOLE_SIZE};
        api.CmdPipelineBarrier(primary, round ? VK_PIPELINE_STAGE_HOST_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &host, 0, NULL);
        VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageExtent = {WIDTH, HEIGHT, 1}};
        api.CmdCopyImageToBuffer(primary, target.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        api.CmdPipelineBarrier(primary, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, NULL, 1, &host, 0, NULL);
        CHECK(api.EndCommandBuffer(primary));
        CHECK(api.QueueSubmit(queue, 1, &submit, fence));
        CHECK(api.WaitForFences(device, 1, &fence, VK_TRUE, 30000000000ULL));
        if (!(host_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            VkMappedMemoryRange mapped_range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory = buffer_memory, .size = VK_WHOLE_SIZE};
            CHECK(api.InvalidateMappedMemoryRanges(device, 1, &mapped_range));
        }
        for (unsigned int byte = 0; byte < BYTES; ++byte) {
            if (mapped[byte] != expected[byte % 4]) {
                fprintf(stderr, "FAIL mode=%s round=%u texture=%u pixel=%u channel=%u actual=%u expected=%u\n",
                    argv[1], round, index, byte / 4, byte % 4, mapped[byte], expected[byte % 4]);
                return 1;
            }
        }
    }
    /* The final fence completed all submitted work, including secondary draws. */
    api.UnmapMemory(device, buffer_memory);
    api.DestroyFence(device, fence, NULL);
    api.DestroyCommandPool(device, command_pool, NULL);
    api.DestroyPipeline(device, pipeline, NULL);
    api.DestroyShaderModule(device, fragment, NULL);
    api.DestroyShaderModule(device, vertex, NULL);
    api.DestroyPipelineLayout(device, pipeline_layout, NULL);
    api.DestroyDescriptorPool(device, descriptor_pool, NULL);
    api.DestroyDescriptorSetLayout(device, descriptor_layout, NULL);
    api.DestroySampler(device, sampler, NULL);
    api.DestroyFramebuffer(device, framebuffer, NULL);
    api.DestroyRenderPass(device, render_pass, NULL);
    api.DestroyBuffer(device, buffer, NULL);
    api.FreeMemory(device, buffer_memory, NULL);
    for (unsigned int i = 0; i < 3; ++i) {
        struct image image = i == 2 ? target : textures[i];
        api.DestroyImageView(device, image.view, NULL);
        api.DestroyImage(device, image.handle, NULL);
        api.FreeMemory(device, image.memory, NULL);
    }
    api.DestroyDevice(device, NULL);
    api.DestroyInstance(instance, NULL);
    FreeLibrary(library);
    printf("PASS mode=%s rounds=%u graphics_sampled_readback=%dx%d checked_pixels=%u textures=2 colors=4 descriptor_reused=yes command_reset=yes fence_per_round=yes hardware=yes swapchain_tested=no\n",
        argv[1], iterations, WIDTH, HEIGHT, iterations * WIDTH * HEIGHT);
    return 0;
}
