/* SPDX-License-Identifier: MIT */
/* Real Windows API probes. Run each command separately under the runtime being tested.
 * Build with x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode
 * -I<SDK>/include runtime-smoke.c -o runtime-smoke.exe -lwinhttp -ld3d11 -ldxgi
 * -lole32 -luuid -lmfplat -lmfreadwrite -lmfuuid. SDK must provide Vulkan headers.
 */
#define COBJMACROS
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#define VK_ENABLE_BETA_EXTENSIONS
#include <windows.h>
#include <winhttp.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <spatialaudioclient.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define RELEASE(type, value) do { if (value) type##_Release(value); } while (0)

static int fail_hr(const char *operation, HRESULT hr)
{
    fprintf(stderr, "FAIL %s HRESULT=0x%08lx\n", operation, (unsigned long)hr);
    return 1;
}

static int fail_win32(const char *operation)
{
    fprintf(stderr, "FAIL %s error=%lu\n", operation, (unsigned long)GetLastError());
    return 1;
}

static void print_wide(const wchar_t *value)
{
    char utf8[4096];
    int length = WideCharToMultiByte(CP_UTF8, 0, value, -1, utf8, sizeof(utf8), NULL, NULL);
    if (!length) {
        fail_win32("WideCharToMultiByte");
        exit(1);
    }
    fputs(utf8, stdout);
}

static void print_module(const wchar_t *name)
{
    wchar_t path[2048];
    HMODULE module = GetModuleHandleW(name);
    DWORD length = module ? GetModuleFileNameW(module, path, COUNT(path)) : 0;
    if (length && length < COUNT(path)) {
        print_wide(name);
        fputs("=", stdout);
        print_wide(path);
        fputc('\n', stdout);
    }
}

static int probe_tls(const wchar_t *url)
{
    wchar_t host[256] = {0}, path[2048] = {0}, extra[2048] = {0};
    wchar_t user[256] = {0}, password[256] = {0}, object[4096];
    URL_COMPONENTS parts = {0};
    HINTERNET session = NULL, connection = NULL, request = NULL;
    DWORD status = 0, size = sizeof(status), received = 0;
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    DWORD logon_policy = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
    unsigned char body[256];
    int result = 1;

    parts.dwStructSize = sizeof(parts);
    parts.lpszHostName = host;
    parts.dwHostNameLength = COUNT(host);
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = COUNT(path);
    parts.lpszExtraInfo = extra;
    parts.dwExtraInfoLength = COUNT(extra);
    parts.lpszUserName = user;
    parts.dwUserNameLength = COUNT(user);
    parts.lpszPassword = password;
    parts.dwPasswordLength = COUNT(password);
    if (!WinHttpCrackUrl(url, 0, 0, &parts)) return fail_win32("WinHttpCrackUrl");
    if (parts.nScheme != INTERNET_SCHEME_HTTPS || user[0] || password[0]) {
        fputs("FAIL TLS requires an HTTPS URL without credentials\n", stderr);
        return 1;
    }
    if (swprintf(object, COUNT(object), L"%ls%ls", path[0] ? path : L"/", extra) < 0) {
        fputs("FAIL TLS URL path is too long\n", stderr);
        return 1;
    }
    session = WinHttpOpen(L"GryphRuntimeSmoke/1", WINHTTP_ACCESS_TYPE_NO_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) { fail_win32("WinHttpOpen"); goto done; }
    if (!WinHttpSetTimeouts(session, 10000, 15000, 15000, 15000)) {
        fail_win32("WinHttpSetTimeouts"); goto done;
    }
    connection = WinHttpConnect(session, host, parts.nPort, 0);
    if (!connection) { fail_win32("WinHttpConnect"); goto done; }
    request = WinHttpOpenRequest(connection, L"GET", object, NULL, WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!request) { fail_win32("WinHttpOpenRequest"); goto done; }
    if (!WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy)) ||
        !WinHttpSetOption(request, WINHTTP_OPTION_AUTOLOGON_POLICY, &logon_policy, sizeof(logon_policy))) {
        fail_win32("WinHttpSetOption"); goto done;
    }
    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        fail_win32("WinHttpSendRequest"); goto done;
    }
    if (!WinHttpReceiveResponse(request, NULL)) {
        fail_win32("WinHttpReceiveResponse"); goto done;
    }
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) {
        fail_win32("WinHttpQueryHeaders"); goto done;
    }
    if (status < 200 || status >= 400) {
        fprintf(stderr, "FAIL HTTPS status=%lu\n", (unsigned long)status); goto done;
    }
    if (!WinHttpReadData(request, body, sizeof(body), &received)) {
        fail_win32("WinHttpReadData"); goto done;
    }
    fputs("PASS tls host=", stdout);
    print_wide(host);
    printf(" status=%lu received=%lu certificate_verification=enabled redirects=disabled\n",
           (unsigned long)status, (unsigned long)received);
    result = 0;
done:
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    if (session) WinHttpCloseHandle(session);
    return result;
}

static int probe_d3d11(void)
{
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    ID3D11Texture2D *render = NULL, *staging = NULL;
    ID3D11RenderTargetView *view = NULL;
    IDXGIDevice *dxgi_device = NULL;
    IDXGIAdapter *adapter = NULL;
    DXGI_ADAPTER_DESC adapter_desc;
    D3D11_TEXTURE2D_DESC desc = {0};
    D3D11_MAPPED_SUBRESOURCE mapped;
    D3D_FEATURE_LEVEL level;
    const float color[] = {0.25f, 0.5f, 0.75f, 1.0f};
    const int expected[] = {64, 128, 191, 255};
    unsigned int x, y, component;
    HRESULT hr;
    int result = 1;

    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0,
                           D3D11_SDK_VERSION, &device, &level, &context);
    if (FAILED(hr)) return fail_hr("D3D11CreateDevice(HARDWARE)", hr);
    hr = ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi_device);
    if (FAILED(hr)) { fail_hr("QueryInterface(IDXGIDevice)", hr); goto done; }
    hr = IDXGIDevice_GetAdapter(dxgi_device, &adapter);
    if (FAILED(hr)) { fail_hr("IDXGIDevice.GetAdapter", hr); goto done; }
    hr = IDXGIAdapter_GetDesc(adapter, &adapter_desc);
    if (FAILED(hr)) { fail_hr("IDXGIAdapter.GetDesc", hr); goto done; }
    fputs("D3D11 adapter=", stdout);
    print_wide(adapter_desc.Description);
    printf(" vendor=%04x device=%04x feature_level=0x%x\n",
           adapter_desc.VendorId, adapter_desc.DeviceId, level);
    print_module(L"d3d11.dll");
    print_module(L"dxgi.dll");
    print_module(L"winemetal.dll");
    if (!GetModuleHandleW(L"winemetal.dll") || GetModuleHandleW(L"wined3d.dll")) {
        fputs("FAIL D3D11 did not select the required DXMT backend\n", stderr);
        goto done;
    }

    desc.Width = desc.Height = 128;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    hr = ID3D11Device_CreateTexture2D(device, &desc, NULL, &render);
    if (FAILED(hr)) { fail_hr("CreateTexture2D(render)", hr); goto done; }
    hr = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)render, NULL, &view);
    if (FAILED(hr)) { fail_hr("CreateRenderTargetView", hr); goto done; }
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = ID3D11Device_CreateTexture2D(device, &desc, NULL, &staging);
    if (FAILED(hr)) { fail_hr("CreateTexture2D(staging)", hr); goto done; }
    ID3D11DeviceContext_ClearRenderTargetView(context, view, color);
    ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)staging, (ID3D11Resource *)render);
    hr = ID3D11DeviceContext_Map(context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) { fail_hr("Map(readback)", hr); goto done; }
    if (!mapped.pData || mapped.RowPitch < 128 * 4) {
        fprintf(stderr, "FAIL D3D11 invalid readback layout row_pitch=%u\n", mapped.RowPitch);
        ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, 0);
        goto done;
    }
    for (y = 0; y < 128; ++y) {
        const unsigned char *row = (const unsigned char *)mapped.pData + y * mapped.RowPitch;
        for (x = 0; x < 128; ++x) {
            for (component = 0; component < 4; ++component) {
                int actual = row[x * 4 + component];
                if (abs(actual - expected[component]) > 1) {
                    fprintf(stderr, "FAIL D3D11 pixel=(%u,%u) channel=%u actual=%d expected=%d\n",
                            x, y, component, actual, expected[component]);
                    ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, 0);
                    goto done;
                }
            }
        }
    }
    ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, 0);
    hr = ID3D11Device_GetDeviceRemovedReason(device);
    if (FAILED(hr)) { fail_hr("GetDeviceRemovedReason", hr); goto done; }
    puts("PASS d3d11 backend=dxmt hardware_clear_readback=128x128 rgba=64,128,191,255 tolerance=1");
    result = 0;
done:
    RELEASE(ID3D11RenderTargetView, view);
    RELEASE(ID3D11Texture2D, staging);
    RELEASE(ID3D11Texture2D, render);
    RELEASE(IDXGIAdapter, adapter);
    RELEASE(IDXGIDevice, dxgi_device);
    RELEASE(ID3D11DeviceContext, context);
    RELEASE(ID3D11Device, device);
    return result;
}

static int vk_proc(PFN_vkGetInstanceProcAddr get, VkInstance instance, const char *name,
                   void *destination, size_t size)
{
    PFN_vkVoidFunction proc = get(instance, name);
    if (!proc || size != sizeof(proc)) {
        fprintf(stderr, "FAIL Vulkan procedure=%s\n", name);
        return 1;
    }
    memcpy(destination, &proc, size);
    return 0;
}

static uint32_t vk_memory_type(const VkPhysicalDeviceMemoryProperties *properties,
                               uint32_t bits, VkMemoryPropertyFlags required)
{
    uint32_t i;
    for (i = 0; i < properties->memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (properties->memoryTypes[i].propertyFlags & required) == required)
            return i;
    }
    return UINT32_MAX;
}

static int probe_vulkan_offscreen(PFN_vkGetInstanceProcAddr get, VkInstance instance,
                                  VkPhysicalDevice physical, uint32_t gpu_index, int properties2_enabled)
{
    struct {
        PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
        PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
        PFN_vkGetPhysicalDeviceImageFormatProperties GetPhysicalDeviceImageFormatProperties;
        PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
        PFN_vkCreateDevice CreateDevice;
        PFN_vkDestroyDevice DestroyDevice;
        PFN_vkGetDeviceQueue GetDeviceQueue;
        PFN_vkCreateImage CreateImage;
        PFN_vkDestroyImage DestroyImage;
        PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
        PFN_vkAllocateMemory AllocateMemory;
        PFN_vkFreeMemory FreeMemory;
        PFN_vkBindImageMemory BindImageMemory;
        PFN_vkCreateBuffer CreateBuffer;
        PFN_vkDestroyBuffer DestroyBuffer;
        PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
        PFN_vkBindBufferMemory BindBufferMemory;
        PFN_vkCreateCommandPool CreateCommandPool;
        PFN_vkDestroyCommandPool DestroyCommandPool;
        PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
        PFN_vkBeginCommandBuffer BeginCommandBuffer;
        PFN_vkEndCommandBuffer EndCommandBuffer;
        PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
        PFN_vkCmdClearColorImage CmdClearColorImage;
        PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
        PFN_vkCreateFence CreateFence;
        PFN_vkDestroyFence DestroyFence;
        PFN_vkQueueSubmit QueueSubmit;
        PFN_vkWaitForFences WaitForFences;
        PFN_vkDeviceWaitIdle DeviceWaitIdle;
        PFN_vkMapMemory MapMemory;
        PFN_vkUnmapMemory UnmapMemory;
        PFN_vkInvalidateMappedMemoryRanges InvalidateMappedMemoryRanges;
    } api = {0};
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue;
    VkImage image = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE, buffer_memory = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands;
    VkFence fence = VK_NULL_HANDLE;
    VkQueueFamilyProperties *families = NULL;
    VkExtensionProperties *extensions = NULL;
    VkPhysicalDeviceMemoryProperties memory_properties;
    VkImageFormatProperties format_properties;
    VkMemoryRequirements requirements;
    VkMemoryPropertyFlags host_flags;
    VkDeviceQueueCreateInfo queue_info = {0};
    VkDeviceCreateInfo device_info = {0};
    VkImageCreateInfo image_info = {0};
    VkBufferCreateInfo buffer_info = {0};
    VkMemoryAllocateInfo allocation = {0};
    VkCommandPoolCreateInfo pool_info = {0};
    VkCommandBufferAllocateInfo command_info = {0};
    VkCommandBufferBeginInfo begin = {0};
    VkImageMemoryBarrier image_barrier = {0};
    VkBufferMemoryBarrier host_barrier = {0};
    VkBufferImageCopy copy = {0};
    VkFenceCreateInfo fence_info = {0};
    VkSubmitInfo submit = {0};
    VkMappedMemoryRange invalidate = {0};
    const VkClearColorValue color = {{0.25f, 0.5f, 0.75f, 1.0f}};
    const int expected[] = {64, 128, 191, 255};
    const char *device_extensions[1];
    const float priority = 1.0f;
    unsigned char *mapped = NULL;
    uint32_t family_count = 0, family = UINT32_MAX, extension_count = 0, i, x, y, component;
    VkResult vr;
    int result = 1, submitted = 0;

#define VK_LOAD(name) do { if (vk_proc(get, instance, "vk" #name, &api.name, sizeof(api.name))) goto done; } while (0)
#define VK_CHECK(call) do { vr = (call); if (vr != VK_SUCCESS) { fprintf(stderr, "FAIL Vulkan %s result=%d\n", #call, vr); goto done; } } while (0)
    VK_LOAD(GetPhysicalDeviceQueueFamilyProperties);
    VK_LOAD(GetPhysicalDeviceMemoryProperties);
    VK_LOAD(GetPhysicalDeviceImageFormatProperties);
    VK_LOAD(EnumerateDeviceExtensionProperties);
    VK_LOAD(CreateDevice);
    VK_LOAD(DestroyDevice);
    VK_LOAD(GetDeviceQueue);
    VK_LOAD(CreateImage);
    VK_LOAD(DestroyImage);
    VK_LOAD(GetImageMemoryRequirements);
    VK_LOAD(AllocateMemory);
    VK_LOAD(FreeMemory);
    VK_LOAD(BindImageMemory);
    VK_LOAD(CreateBuffer);
    VK_LOAD(DestroyBuffer);
    VK_LOAD(GetBufferMemoryRequirements);
    VK_LOAD(BindBufferMemory);
    VK_LOAD(CreateCommandPool);
    VK_LOAD(DestroyCommandPool);
    VK_LOAD(AllocateCommandBuffers);
    VK_LOAD(BeginCommandBuffer);
    VK_LOAD(EndCommandBuffer);
    VK_LOAD(CmdPipelineBarrier);
    VK_LOAD(CmdClearColorImage);
    VK_LOAD(CmdCopyImageToBuffer);
    VK_LOAD(CreateFence);
    VK_LOAD(DestroyFence);
    VK_LOAD(QueueSubmit);
    VK_LOAD(WaitForFences);
    VK_LOAD(DeviceWaitIdle);
    VK_LOAD(MapMemory);
    VK_LOAD(UnmapMemory);
    VK_LOAD(InvalidateMappedMemoryRanges);

    api.GetPhysicalDeviceQueueFamilyProperties(physical, &family_count, NULL);
    if (!family_count) { fputs("FAIL Vulkan has no queue families\n", stderr); goto done; }
    families = calloc(family_count, sizeof(*families));
    if (!families) { fputs("FAIL Vulkan queue family allocation\n", stderr); goto done; }
    api.GetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
    for (i = 0; i < family_count; ++i) {
        if (families[i].queueCount && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            family = i;
            break;
        }
    }
    if (family == UINT32_MAX) { fputs("FAIL Vulkan hardware GPU has no graphics queue\n", stderr); goto done; }

    VK_CHECK(api.EnumerateDeviceExtensionProperties(physical, NULL, &extension_count, NULL));
    if (extension_count) {
        extensions = calloc(extension_count, sizeof(*extensions));
        if (!extensions) { fputs("FAIL Vulkan device extension allocation\n", stderr); goto done; }
        VK_CHECK(api.EnumerateDeviceExtensionProperties(physical, NULL, &extension_count, extensions));
    }
    device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    for (i = 0; i < extension_count; ++i) {
        if (!strcmp(extensions[i].extensionName, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME)) {
            if (!properties2_enabled) {
                fputs("FAIL Vulkan portability subset requires properties2 for the requested Vulkan 1.0 instance\n", stderr);
                goto done;
            }
            device_extensions[0] = VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME;
            device_info.enabledExtensionCount = 1;
            device_info.ppEnabledExtensionNames = device_extensions;
            break;
        }
    }
    queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue_info.queueFamilyIndex = family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    VK_CHECK(api.CreateDevice(physical, &device_info, NULL, &device));
    api.GetDeviceQueue(device, family, 0, &queue);

    image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    image_info.extent.width = image_info.extent.height = 128;
    image_info.extent.depth = 1;
    image_info.mipLevels = image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK_CHECK(api.GetPhysicalDeviceImageFormatProperties(physical, image_info.format,
                image_info.imageType, image_info.tiling, image_info.usage, 0, &format_properties));
    if (format_properties.maxExtent.width < 128 || format_properties.maxExtent.height < 128 ||
            !(format_properties.sampleCounts & VK_SAMPLE_COUNT_1_BIT)) {
        fputs("FAIL Vulkan RGBA8 transfer image limits do not support 128x128\n", stderr);
        goto done;
    }
    VK_CHECK(api.CreateImage(device, &image_info, NULL, &image));
    api.GetPhysicalDeviceMemoryProperties(physical, &memory_properties);
    api.GetImageMemoryRequirements(device, image, &requirements);
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = vk_memory_type(&memory_properties, requirements.memoryTypeBits,
                                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (allocation.memoryTypeIndex == UINT32_MAX) { fputs("FAIL Vulkan image has no device-local memory\n", stderr); goto done; }
    VK_CHECK(api.AllocateMemory(device, &allocation, NULL, &image_memory));
    VK_CHECK(api.BindImageMemory(device, image, image_memory, 0));

    buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer_info.size = 128 * 128 * 4;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(api.CreateBuffer(device, &buffer_info, NULL, &buffer));
    api.GetBufferMemoryRequirements(device, buffer, &requirements);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = vk_memory_type(&memory_properties, requirements.memoryTypeBits,
                                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (allocation.memoryTypeIndex == UINT32_MAX) { fputs("FAIL Vulkan readback has no host-visible memory\n", stderr); goto done; }
    host_flags = memory_properties.memoryTypes[allocation.memoryTypeIndex].propertyFlags;
    VK_CHECK(api.AllocateMemory(device, &allocation, NULL, &buffer_memory));
    VK_CHECK(api.BindBufferMemory(device, buffer, buffer_memory, 0));

    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pool_info.queueFamilyIndex = family;
    VK_CHECK(api.CreateCommandPool(device, &pool_info, NULL, &pool));
    command_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    command_info.commandPool = pool;
    command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command_info.commandBufferCount = 1;
    VK_CHECK(api.AllocateCommandBuffers(device, &command_info, &commands));
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(api.BeginCommandBuffer(commands, &begin));

    image_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    image_barrier.srcQueueFamilyIndex = image_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    image_barrier.image = image;
    image_barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    image_barrier.subresourceRange.levelCount = image_barrier.subresourceRange.layerCount = 1;
    image_barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    image_barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    image_barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    api.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, NULL, 0, NULL, 1, &image_barrier);
    api.CmdClearColorImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           &color, 1, &image_barrier.subresourceRange);
    image_barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    image_barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    image_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    image_barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    api.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, NULL, 0, NULL, 1, &image_barrier);
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent = image_info.extent;
    /* Zero row length/image height requests tightly packed RGBA8 pixels. */
    api.CmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
    host_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    host_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host_barrier.srcQueueFamilyIndex = host_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host_barrier.buffer = buffer;
    host_barrier.size = VK_WHOLE_SIZE;
    api.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 0, NULL, 1, &host_barrier, 0, NULL);
    VK_CHECK(api.EndCommandBuffer(commands));
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VK_CHECK(api.CreateFence(device, &fence_info, NULL, &fence));
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commands;
    VK_CHECK(api.QueueSubmit(queue, 1, &submit, fence));
    submitted = 1;
    VK_CHECK(api.WaitForFences(device, 1, &fence, VK_TRUE, 60000000000ULL));
    submitted = 0;
    VK_CHECK(api.MapMemory(device, buffer_memory, 0, VK_WHOLE_SIZE, 0, (void **)&mapped));
    if (!(host_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        invalidate.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        invalidate.memory = buffer_memory;
        /* Offset zero and the entire allocation also cover nonCoherentAtomSize alignment. */
        invalidate.size = VK_WHOLE_SIZE;
        VK_CHECK(api.InvalidateMappedMemoryRanges(device, 1, &invalidate));
    }
    for (y = 0; y < 128; ++y) {
        for (x = 0; x < 128; ++x) {
            for (component = 0; component < 4; ++component) {
                int actual = mapped[((size_t)y * 128 + x) * 4 + component];
                if (abs(actual - expected[component]) > 1) {
                    fprintf(stderr, "FAIL Vulkan pixel=(%u,%u) channel=%u actual=%d expected=%d\n",
                            x, y, component, actual, expected[component]);
                    goto done;
                }
            }
        }
    }
    printf("Vulkan offscreen GPU[%u] queue_family=%u host_memory_flags=0x%lx portability_subset=%s\n",
           gpu_index, family, (unsigned long)host_flags, device_info.enabledExtensionCount ? "enabled" : "not-advertised");
    result = 0;
done:
    if (submitted) {
        vr = api.DeviceWaitIdle(device);
        if (vr != VK_SUCCESS) { fprintf(stderr, "FAIL Vulkan cleanup DeviceWaitIdle=%d\n", vr); result = 1; }
    }
    if (mapped) api.UnmapMemory(device, buffer_memory);
    if (fence) api.DestroyFence(device, fence, NULL);
    if (pool) api.DestroyCommandPool(device, pool, NULL);
    if (buffer) api.DestroyBuffer(device, buffer, NULL);
    if (buffer_memory) api.FreeMemory(device, buffer_memory, NULL);
    if (image) api.DestroyImage(device, image, NULL);
    if (image_memory) api.FreeMemory(device, image_memory, NULL);
    if (device) api.DestroyDevice(device, NULL);
    free(extensions);
    free(families);
#undef VK_CHECK
#undef VK_LOAD
    return result;
}

static int probe_vulkan(void)
{
    HMODULE module = LoadLibraryW(L"vulkan-1.dll");
    FARPROC raw;
    PFN_vkGetInstanceProcAddr get;
    PFN_vkCreateInstance create;
    PFN_vkEnumerateInstanceExtensionProperties extensions;
    PFN_vkDestroyInstance destroy = NULL;
    PFN_vkEnumeratePhysicalDevices enumerate;
    PFN_vkGetPhysicalDeviceProperties properties;
    VkInstance instance = VK_NULL_HANDLE;
    VkApplicationInfo app = {0};
    VkInstanceCreateInfo info = {0};
    VkExtensionProperties *available = NULL;
    VkPhysicalDevice *devices = NULL;
    const char *enabled[2];
    uint32_t count = 0, i, selected = UINT32_MAX;
    VkResult vr;
    int result = 1, properties2_enabled = 0;

    if (!module) return fail_win32("LoadLibrary(vulkan-1.dll)");
    raw = GetProcAddress(module, "vkGetInstanceProcAddr");
    if (!raw) { fail_win32("GetProcAddress(vkGetInstanceProcAddr)"); goto done; }
    _Static_assert(sizeof(get) == sizeof(raw), "Windows/Vulkan function pointer size");
    memcpy(&get, &raw, sizeof(get));
    if (vk_proc(get, VK_NULL_HANDLE, "vkCreateInstance", &create, sizeof(create)) ||
        vk_proc(get, VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties", &extensions, sizeof(extensions))) goto done;
    vr = extensions(NULL, &count, NULL);
    if (vr != VK_SUCCESS) { fprintf(stderr, "FAIL Vulkan extension count=%d\n", vr); goto done; }
    if (count) {
        available = calloc(count, sizeof(*available));
        if (!available) { fputs("FAIL allocation\n", stderr); goto done; }
        vr = extensions(NULL, &count, available);
        if (vr != VK_SUCCESS) { fprintf(stderr, "FAIL Vulkan extensions=%d\n", vr); goto done; }
    }
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "Gryph Runtime Smoke";
    app.apiVersion = VK_API_VERSION_1_0;
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    for (i = 0; i < count; ++i) {
        if (!strcmp(available[i].extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
            enabled[info.enabledExtensionCount++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
            info.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        } else if (!strcmp(available[i].extensionName, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
            enabled[info.enabledExtensionCount++] = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
            properties2_enabled = 1;
        }
    }
    info.ppEnabledExtensionNames = enabled;
    vr = create(&info, NULL, &instance);
    if (vr != VK_SUCCESS) { fprintf(stderr, "FAIL vkCreateInstance=%d\n", vr); goto done; }
    if (vk_proc(get, instance, "vkDestroyInstance", &destroy, sizeof(destroy)) ||
        vk_proc(get, instance, "vkEnumeratePhysicalDevices", &enumerate, sizeof(enumerate)) ||
        vk_proc(get, instance, "vkGetPhysicalDeviceProperties", &properties, sizeof(properties))) goto done;
    vr = enumerate(instance, &count, NULL);
    if (vr != VK_SUCCESS || !count) { fprintf(stderr, "FAIL Vulkan GPU count result=%d count=%u\n", vr, count); goto done; }
    devices = calloc(count, sizeof(*devices));
    if (!devices) { fputs("FAIL allocation\n", stderr); goto done; }
    vr = enumerate(instance, &count, devices);
    if (vr != VK_SUCCESS) { fprintf(stderr, "FAIL Vulkan enumerate=%d\n", vr); goto done; }
    print_module(L"vulkan-1.dll");
    for (i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties props;
        properties(devices[i], &props);
        printf("Vulkan GPU[%u]=%s api=%u.%u.%u vendor=%04x device=%04x type=%u\n", i,
               props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
               VK_API_VERSION_PATCH(props.apiVersion), props.vendorID, props.deviceID, props.deviceType);
        if (selected == UINT32_MAX && (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
                                      props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)) selected = i;
    }
    if (selected == UINT32_MAX) { fputs("FAIL Vulkan has no integrated/discrete hardware GPU\n", stderr); goto done; }
    if (probe_vulkan_offscreen(get, instance, devices[selected], selected, properties2_enabled)) goto done;
    printf("PASS vulkan instance_and_gpu_enumeration=%u offscreen_clear_copy_readback=128x128 "
           "rgba=64,128,191,255 tolerance=1 swapchain_tested=no presentation_tested=no gameplay_tested=no\n", count);
    result = 0;
done:
    free(devices);
    free(available);
    if (destroy && instance) destroy(instance, NULL);
    FreeLibrary(module);
    return result;
}

static int probe_audio(void)
{
    IMMDeviceEnumerator *enumerator = NULL;
    IMMDeviceCollection *collection = NULL;
    UINT count = 0, i;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int result = 1;
    if (FAILED(hr)) return fail_hr("CoInitializeEx", hr);
    hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_INPROC_SERVER,
                           &IID_IMMDeviceEnumerator, (void **)&enumerator);
    if (FAILED(hr)) { fail_hr("CoCreateInstance(MMDeviceEnumerator)", hr); goto done; }
    hr = IMMDeviceEnumerator_EnumAudioEndpoints(enumerator, eRender, DEVICE_STATE_ACTIVE, &collection);
    if (FAILED(hr)) { fail_hr("EnumAudioEndpoints", hr); goto done; }
    hr = IMMDeviceCollection_GetCount(collection, &count);
    if (FAILED(hr)) { fail_hr("Audio GetCount", hr); goto done; }
    if (!count) { fputs("FAIL no active audio output devices\n", stderr); goto done; }
    for (i = 0; i < count; ++i) {
        IMMDevice *device = NULL;
        DWORD state = 0;
        hr = IMMDeviceCollection_Item(collection, i, &device);
        if (FAILED(hr)) { fail_hr("Audio Item", hr); goto done; }
        hr = IMMDevice_GetState(device, &state);
        RELEASE(IMMDevice, device);
        if (FAILED(hr)) { fail_hr("Audio GetState", hr); goto done; }
        printf("Audio output[%u] state=0x%lx\n", i, (unsigned long)state);
    }
    printf("PASS audio active_output_devices=%u playback_tested=no\n", count);
    result = 0;
done:
    RELEASE(IMMDeviceCollection, collection);
    RELEASE(IMMDeviceEnumerator, enumerator);
    CoUninitialize();
    return result;
}

static int spatial_reset(ISpatialAudioObjectRenderStream *stream, const char *phase, HRESULT expected)
{
    HRESULT hr = ISpatialAudioObjectRenderStream_Reset(stream);
    printf("Spatial Reset phase=%s HRESULT=0x%08lx expected=0x%08lx\n",
           phase, (unsigned long)hr, (unsigned long)expected);
    if (hr != expected) return fail_hr("spatial-audio Reset lifecycle mismatch", hr);
    return 0;
}

static int spatial_silence_value(const WAVEFORMATEX *format, int *silence)
{
    static const GUID pcm = {WAVE_FORMAT_PCM, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
    static const GUID ieee_float = {WAVE_FORMAT_IEEE_FLOAT, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
    WORD tag = format->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE *extended = (const WAVEFORMATEXTENSIBLE *)format;
        if (format->cbSize < sizeof(*extended) - sizeof(*format)) {
            fputs("FAIL spatial-audio-stream truncated extensible format\n", stderr);
            return 1;
        }
        if (IsEqualGUID(&extended->SubFormat, &pcm)) tag = WAVE_FORMAT_PCM;
        else if (IsEqualGUID(&extended->SubFormat, &ieee_float)) tag = WAVE_FORMAT_IEEE_FLOAT;
    }
    if (format->nChannels != 1 || !format->nSamplesPerSec || !format->wBitsPerSample ||
        format->wBitsPerSample % 8 || format->nBlockAlign != format->wBitsPerSample / 8 ||
        !((tag == WAVE_FORMAT_PCM && format->wBitsPerSample <= 32) ||
          (tag == WAVE_FORMAT_IEEE_FLOAT && (format->wBitsPerSample == 32 || format->wBitsPerSample == 64)))) {
        fputs("FAIL spatial-audio-stream cannot encode silence in the preferred object format\n", stderr);
        return 1;
    }
    /* Unsigned 8-bit PCM is centered on 128; signed PCM and IEEE float use zero. */
    *silence = tag == WAVE_FORMAT_PCM && format->wBitsPerSample == 8 ? 0x80 : 0;
    return 0;
}

static int spatial_silent_updates(ISpatialAudioObjectRenderStream *stream, HANDLE event,
                                  ISpatialAudioObject *left, ISpatialAudioObject *right,
                                  const WAVEFORMATEX *format, int silence, unsigned int cycle,
                                  unsigned int updates, ULONGLONG deadline)
{
    ISpatialAudioObject *objects[] = {left, right};
    ULONGLONG total_frames = 0;
    unsigned int update, nonempty_updates = 0;
    for (update = 0; update < updates; ++update) {
        UINT32 dynamic_objects = 0, frames = 0;
        ULONGLONG now = GetTickCount64();
        DWORD wait_ms, wait_result;
        unsigned int object;
        HRESULT hr;
        int failed = 0;
        if (now >= deadline) {
            fprintf(stderr, "FAIL spatial-audio-stream 10-second deadline cycle=%u update=%u\n", cycle, update);
            return 1;
        }
        wait_ms = (DWORD)(deadline - now);
        if (wait_ms > 1000) wait_ms = 1000;
        wait_result = WaitForSingleObject(event, wait_ms);
        if (wait_result != WAIT_OBJECT_0) {
            fprintf(stderr, "FAIL spatial-audio-stream event cycle=%u update=%u wait=0x%08lx timeout_ms=%lu\n",
                    cycle, update, (unsigned long)wait_result, (unsigned long)wait_ms);
            if (wait_result == WAIT_FAILED) fail_win32("spatial-audio-stream WaitForSingleObject");
            return 1;
        }
        hr = ISpatialAudioObjectRenderStream_BeginUpdatingAudioObjects(stream, &dynamic_objects, &frames);
        if (hr != S_OK) {
            fprintf(stderr, "Spatial stream cycle=%u update=%u\n", cycle, update);
            return fail_hr("spatial-audio-stream BeginUpdatingAudioObjects", hr);
        }
        for (object = 0; object < COUNT(objects); ++object) {
            BYTE *buffer = NULL;
            UINT32 length = 0;
            hr = ISpatialAudioObject_GetBuffer(objects[object], &buffer, &length);
            if (hr != S_OK) {
                fprintf(stderr, "Spatial stream cycle=%u update=%u object=%u\n", cycle, update, object);
                fail_hr("spatial-audio-stream GetBuffer", hr);
                failed = 1;
                break;
            }
            if ((ULONGLONG)length != (ULONGLONG)frames * format->nBlockAlign || (length && !buffer)) {
                fprintf(stderr, "FAIL spatial-audio-stream buffer cycle=%u update=%u object=%u frames=%u bytes=%u block_align=%u\n",
                        cycle, update, object, frames, length, format->nBlockAlign);
                failed = 1;
                break;
            }
            if (length) memset(buffer, silence, length);
        }
        /* Match every successful Begin, including failure cleanup; pointers expire here. */
        hr = ISpatialAudioObjectRenderStream_EndUpdatingAudioObjects(stream);
        if (hr != S_OK) {
            fprintf(stderr, "Spatial stream cycle=%u update=%u\n", cycle, update);
            fail_hr("spatial-audio-stream EndUpdatingAudioObjects", hr);
            failed = 1;
        }
        if (failed) return 1;
        total_frames += frames;
        if (frames) ++nonempty_updates;
    }
    if (!total_frames || GetTickCount64() >= deadline) {
        fprintf(stderr, "FAIL spatial-audio-stream no frame progress or 10-second deadline cycle=%u frames=%llu\n",
                cycle, (unsigned long long)total_frames);
        return 1;
    }
    printf("Spatial stream cycle=%u event_updates=%u nonempty_updates=%u frames_per_object=%llu silent_buffers=%u\n",
           cycle, updates, nonempty_updates, (unsigned long long)total_frames, nonempty_updates * 2);
    return 0;
}

static int probe_spatial_audio(int submit_buffers)
{
    IMMDeviceEnumerator *devices = NULL;
    IMMDevice *endpoint = NULL;
    ISpatialAudioClient *client = NULL;
    IAudioFormatEnumerator *formats = NULL;
    ISpatialAudioObjectRenderStream *stream = NULL;
    ISpatialAudioObject *left = NULL, *right = NULL;
    WAVEFORMATEX *format = NULL;
    SpatialAudioObjectRenderStreamActivationParams parameters = {0};
    PROPVARIANT activation = {0};
    HANDLE event = NULL;
    UINT32 format_count = 0;
    ULONGLONG stream_started = 0, deadline = 0;
    unsigned int cycle;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int result = 1, running = 0, silence = 0;

    if (FAILED(hr)) return fail_hr("spatial-audio CoInitializeEx", hr);
    hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_INPROC_SERVER,
                           &IID_IMMDeviceEnumerator, (void **)&devices);
    if (hr != S_OK) { fail_hr("spatial-audio MMDeviceEnumerator", hr); goto done; }
    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(devices, eRender, eMultimedia, &endpoint);
    if (hr != S_OK) { fail_hr("spatial-audio default render endpoint", hr); goto done; }
    hr = IMMDevice_Activate(endpoint, &IID_ISpatialAudioClient, CLSCTX_INPROC_SERVER, NULL, (void **)&client);
    if (hr != S_OK) { fail_hr("Activate(ISpatialAudioClient)", hr); goto done; }
    hr = ISpatialAudioClient_GetSupportedAudioObjectFormatEnumerator(client, &formats);
    if (hr != S_OK) { fail_hr("spatial-audio supported object formats", hr); goto done; }
    hr = IAudioFormatEnumerator_GetCount(formats, &format_count);
    if (hr != S_OK) { fail_hr("spatial-audio format count", hr); goto done; }
    if (!format_count) { fputs("FAIL spatial-audio has no supported object format\n", stderr); goto done; }
    /* The enumerator owns this preferred format; retain it until the stream is released. */
    hr = IAudioFormatEnumerator_GetFormat(formats, 0, &format);
    if (hr != S_OK) { fail_hr("spatial-audio preferred object format", hr); goto done; }
    if (!format) { fputs("FAIL spatial-audio returned a null object format\n", stderr); goto done; }
    hr = ISpatialAudioClient_IsAudioObjectFormatSupported(client, format);
    if (hr != S_OK) { fail_hr("spatial-audio verify enumerated format", hr); goto done; }
    printf("Spatial format index=0 available=%u tag=0x%04x channels=%u rate=%lu bits=%u block_align=%u\n",
           format_count, format->wFormatTag, format->nChannels, (unsigned long)format->nSamplesPerSec,
           format->wBitsPerSample, format->nBlockAlign);
    if (submit_buffers && spatial_silence_value(format, &silence)) goto done;

    event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!event) { fail_win32("spatial-audio CreateEvent"); goto done; }
    parameters.ObjectFormat = format;
    parameters.StaticObjectTypeMask = (AudioObjectType)(AudioObjectType_FrontLeft | AudioObjectType_FrontRight);
    parameters.Category = AudioCategory_GameEffects;
    parameters.EventHandle = event;
    /* No dynamic objects or notification callback; the activation blob borrows stack storage. */
    activation.vt = VT_BLOB;
    activation.blob.cbSize = sizeof(parameters);
    activation.blob.pBlobData = (BYTE *)&parameters;
    hr = ISpatialAudioClient_ActivateSpatialAudioStream(client, &activation,
                                                       &IID_ISpatialAudioObjectRenderStream, (void **)&stream);
    if (hr != S_OK) { fail_hr("ActivateSpatialAudioStream(static front-left/front-right)", hr); goto done; }
    if (spatial_reset(stream, "never-started", S_OK)) goto done;
    if (submit_buffers) {
        stream_started = GetTickCount64();
        deadline = stream_started + 10000;
    }

    for (cycle = 0; cycle < 2; ++cycle) {
        hr = ISpatialAudioObjectRenderStream_ActivateSpatialAudioObject(stream, AudioObjectType_FrontLeft, &left);
        if (hr != S_OK) { fail_hr("spatial-audio activate front-left", hr); goto done; }
        hr = ISpatialAudioObjectRenderStream_ActivateSpatialAudioObject(stream, AudioObjectType_FrontRight, &right);
        if (hr != S_OK) { fail_hr("spatial-audio activate front-right", hr); goto done; }
        if (submit_buffers && !ResetEvent(event)) { fail_win32("spatial-audio-stream ResetEvent"); goto done; }
        /* The lifecycle-only mode submits no buffers; streaming submits only encoded silence. */
        hr = ISpatialAudioObjectRenderStream_Start(stream);
        if (hr != S_OK) { fail_hr("spatial-audio Start", hr); goto done; }
        running = 1;
        printf("Spatial Start cycle=%u HRESULT=0x%08lx\n", cycle + 1, (unsigned long)hr);
        if (spatial_reset(stream, "running", SPTLAUDCLNT_E_STREAM_NOT_STOPPED)) goto done;
        if (submit_buffers && spatial_silent_updates(stream, event, left, right, format, silence,
                                                     cycle + 1, cycle ? 25 : 100, deadline)) goto done;
        hr = ISpatialAudioObjectRenderStream_Stop(stream);
        if (hr != S_OK) { fail_hr("spatial-audio Stop", hr); goto done; }
        running = 0;
        printf("Spatial Stop cycle=%u HRESULT=0x%08lx\n", cycle + 1, (unsigned long)hr);
        if (spatial_reset(stream, "stopped", S_OK)) goto done;
        /* Reset revokes objects on Windows; release and reactivate for the next cycle. */
        ISpatialAudioObject_Release(right);
        ISpatialAudioObject_Release(left);
        right = left = NULL;
    }
    if (submit_buffers && GetTickCount64() >= deadline) {
        fputs("FAIL spatial-audio-stream Stop/Reset exceeded 10-second deadline\n", stderr);
        goto done;
    }
    result = 0;
done:
    if (running) {
        hr = ISpatialAudioObjectRenderStream_Stop(stream);
        if (hr != S_OK) { fail_hr("spatial-audio cleanup Stop", hr); result = 1; }
    }
    RELEASE(ISpatialAudioObject, right);
    RELEASE(ISpatialAudioObject, left);
    RELEASE(ISpatialAudioObjectRenderStream, stream);
    if (event && !CloseHandle(event)) { fail_win32("spatial-audio CloseHandle"); result = 1; }
    RELEASE(IAudioFormatEnumerator, formats);
    RELEASE(ISpatialAudioClient, client);
    RELEASE(IMMDevice, endpoint);
    RELEASE(IMMDeviceEnumerator, devices);
    CoUninitialize();
    if (!result) {
        if (submit_buffers)
            printf("PASS spatial-audio-stream static_objects=front-left,front-right dynamic_objects=0 "
                   "event_updates=100+25 restart_stop_reset_cycles=2 elapsed_ms=%llu "
                   "submitted_audio=silence audible_output_tested=no\n",
                   (unsigned long long)(GetTickCount64() - stream_started));
        else
            puts("PASS spatial-audio static_objects=front-left,front-right dynamic_objects=0 "
                 "reset_before_start=S_OK reset_running=SPTLAUDCLNT_E_STREAM_NOT_STOPPED "
                 "reset_after_stop=S_OK restart_stop_cycles=2 submitted_audio_frames=0 audible_output_tested=no");
    }
    return result;
}

static int probe_video(const wchar_t *path, unsigned int required_frames)
{
    IMFAttributes *attributes = NULL;
    IMFSourceReader *reader = NULL;
    IMFMediaType *type = NULL;
    IMFSample *sample = NULL;
    HRESULT hr;
    DWORD flags = 0, actual_stream = 0, bytes = 0;
    LONGLONG timestamp = 0, first_timestamp = 0, previous_timestamp = 0;
    unsigned int attempt, frames = 0;
    int result = 1, started = 0;
    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) return fail_hr("CoInitializeEx", hr);
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) { fail_hr("MFStartup", hr); goto done; }
    started = 1;
    hr = MFCreateAttributes(&attributes, 1);
    if (FAILED(hr)) { fail_hr("MFCreateAttributes", hr); goto done; }
    hr = IMFAttributes_SetUINT32(attributes, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    if (FAILED(hr)) { fail_hr("Enable video processing", hr); goto done; }
    hr = MFCreateSourceReaderFromURL(path, attributes, &reader);
    if (FAILED(hr)) { fail_hr("MFCreateSourceReaderFromURL", hr); goto done; }
    hr = IMFSourceReader_SetStreamSelection(reader, MF_SOURCE_READER_ALL_STREAMS, FALSE);
    if (FAILED(hr)) { fail_hr("Video disable streams", hr); goto done; }
    hr = IMFSourceReader_SetStreamSelection(reader, MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    if (FAILED(hr)) { fail_hr("Video select stream", hr); goto done; }
    hr = MFCreateMediaType(&type);
    if (FAILED(hr)) { fail_hr("MFCreateMediaType", hr); goto done; }
    hr = IMFMediaType_SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (FAILED(hr)) { fail_hr("Video major type", hr); goto done; }
    hr = IMFMediaType_SetGUID(type, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    if (FAILED(hr)) { fail_hr("Video subtype", hr); goto done; }
    hr = IMFSourceReader_SetCurrentMediaType(reader, MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, type);
    if (FAILED(hr)) { fail_hr("SetCurrentMediaType(RGB32)", hr); goto done; }
    for (attempt = 0; attempt < required_frames + 64; ++attempt) {
        hr = IMFSourceReader_ReadSample(reader, MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                         &actual_stream, &flags, &timestamp, &sample);
        if (FAILED(hr)) { fail_hr("Video ReadSample", hr); goto done; }
        if (flags & MF_SOURCE_READERF_ERROR) { fputs("FAIL video stream error\n", stderr); goto done; }
        if (sample) {
            hr = IMFSample_GetTotalLength(sample, &bytes);
            if (FAILED(hr)) { fail_hr("Video GetTotalLength", hr); goto done; }
            if (!bytes) { fputs("FAIL decoded video sample is empty\n", stderr); goto done; }
            if (frames && timestamp < previous_timestamp) {
                fputs("FAIL decoded video timestamps went backwards\n", stderr);
                goto done;
            }
            if (!frames) first_timestamp = timestamp;
            previous_timestamp = timestamp;
            ++frames;
            RELEASE(IMFSample, sample);
            sample = NULL;
            if (frames == required_frames) break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    if (frames != required_frames || (frames > 1 && timestamp <= first_timestamp)) {
        fprintf(stderr, "FAIL video decoded %u of %u requested advancing frames\n", frames, required_frames);
        goto done;
    }
    printf("PASS video decoded_format=RGB32 frames=%u last_bytes=%lu first_timestamp_100ns=%lld last_timestamp_100ns=%lld stream=%lu\n",
           frames, (unsigned long)bytes, (long long)first_timestamp, (long long)timestamp, (unsigned long)actual_stream);
    result = 0;
done:
    RELEASE(IMFSample, sample);
    RELEASE(IMFMediaType, type);
    RELEASE(IMFSourceReader, reader);
    RELEASE(IMFAttributes, attributes);
    if (started) MFShutdown();
    CoUninitialize();
    return result;
}

int wmain(int argc, wchar_t **argv)
{
    SetConsoleOutputCP(CP_UTF8);
    if (argc >= 2 && !wcscmp(argv[1], L"tls") && argc <= 3)
        return probe_tls(argc == 3 ? argv[2] : L"https://www.hypergryph.com/");
    if (argc == 2 && !wcscmp(argv[1], L"d3d11")) return probe_d3d11();
    if (argc == 2 && !wcscmp(argv[1], L"vulkan")) return probe_vulkan();
    if (argc == 2 && !wcscmp(argv[1], L"audio")) return probe_audio();
    if (argc == 2 && !wcscmp(argv[1], L"spatial-audio")) return probe_spatial_audio(0);
    if (argc == 2 && !wcscmp(argv[1], L"spatial-audio-stream")) return probe_spatial_audio(1);
    if ((argc == 3 || argc == 4) && !wcscmp(argv[1], L"video")) {
        wchar_t *end = NULL;
        unsigned long frames = argc == 4 ? wcstoul(argv[3], &end, 10) : 1;
        if (frames >= 1 && frames <= 600 && (argc == 3 || (end != argv[3] && !*end)))
            return probe_video(argv[2], (unsigned int)frames);
    }
    fputs("Usage: runtime-smoke.exe tls [https://public-url] | d3d11 | vulkan | audio | spatial-audio | spatial-audio-stream | video <existing-media-path> [frames:1-600]\n", stderr);
    return 2;
}
