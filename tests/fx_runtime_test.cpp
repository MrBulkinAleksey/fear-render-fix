// Runs effects through fx_runtime on a plain Vulkan device (lavapipe in the ff-vk Docker image), with the validation
// layer when it is installed: a synthetic scene (a red wall behind a grey floor) and its depth go in, a few frames run,
// and the result is read back and compared. Usage: fx_runtime_test <shader dir> <texture dir> <effect.fx>...
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <dlfcn.h>
#include "fx_runtime.hpp"
#include <cstdio>
#include <cstdlib>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::printf("FAILED %s = %d (line %d)\n", #x, int(r_), __LINE__); std::exit(1); } } while (0)

static unsigned validationErrors = 0;
static VKAPI_ATTR VkBool32 VKAPI_CALL Debug(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
    const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ++validationErrors;
        if (validationErrors < 30) std::printf("validation: %s\n", data->pMessage);
    }
    return VK_FALSE;
}

int main(int argc, char** argv)
{
    if (argc < 4) { std::printf("usage: fx_runtime_test shaders textures effect...\n"); return 2; }
    void* library = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!library) { std::printf("no libvulkan\n"); return 1; }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
#define GI(name) auto name = reinterpret_cast<PFN_##name>(gipa(instance, #name))
    VkInstance instance = VK_NULL_HANDLE;
    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    auto vkEnumerateInstanceLayerProperties = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(gipa(nullptr, "vkEnumerateInstanceLayerProperties"));
    uint32_t layerCount = 0;
    vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
    std::vector<VkLayerProperties> layers(layerCount);
    vkEnumerateInstanceLayerProperties(&layerCount, layers.data());
    bool validation = false;
    for (auto& l : layers) if (std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) validation = true;
    const char* layerName = "VK_LAYER_KHRONOS_validation";
    const char* debugExtension = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledLayerCount = validation ? 1 : 0;
    ici.ppEnabledLayerNames = &layerName;
    ici.enabledExtensionCount = validation ? 1 : 0;
    ici.ppEnabledExtensionNames = &debugExtension;
    CHECK(vkCreateInstance(&ici, nullptr, &instance));
    std::printf("validation layer: %s\n", validation ? "on" : "off");
    if (validation) {
        GI(vkCreateDebugUtilsMessengerEXT);
        VkDebugUtilsMessengerCreateInfoEXT dci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
        dci.pfnUserCallback = Debug;
        VkDebugUtilsMessengerEXT messenger;
        CHECK(vkCreateDebugUtilsMessengerEXT(instance, &dci, nullptr, &messenger));
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceFeatures2);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    uint32_t count = 1;
    VkPhysicalDevice physical;
    vkEnumeratePhysicalDevices(instance, &count, &physical);
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
    vkGetPhysicalDeviceFeatures2(physical, &features);
    VkPhysicalDeviceVulkan13Features want13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    want13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceFeatures2 want{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &want13};
    // The features DXVK turns on that effects rely on
    want.features.shaderStorageImageExtendedFormats = features.features.shaderStorageImageExtendedFormats;
    want.features.samplerAnisotropy = features.features.samplerAnisotropy;
    want.features.shaderStorageImageWriteWithoutFormat = features.features.shaderStorageImageWriteWithoutFormat;
    want.features.shaderStorageImageReadWithoutFormat = features.features.shaderStorageImageReadWithoutFormat;
    want.features.independentBlend = features.features.independentBlend;
    want.features.fragmentStoresAndAtomics = features.features.fragmentStoresAndAtomics;
    float priority = 1;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &want};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VkDevice device;
    CHECK(vkCreateDevice(physical, &dci, nullptr, &device));
#define GD(name) auto name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name))
    GD(vkGetDeviceQueue); GD(vkCreateCommandPool); GD(vkAllocateCommandBuffers); GD(vkBeginCommandBuffer);
    GD(vkEndCommandBuffer); GD(vkQueueSubmit); GD(vkQueueWaitIdle); GD(vkCreateImage); GD(vkGetImageMemoryRequirements);
    GD(vkAllocateMemory); GD(vkBindImageMemory); GD(vkCreateBuffer); GD(vkGetBufferMemoryRequirements); GD(vkBindBufferMemory);
    GD(vkMapMemory); GD(vkCmdCopyBufferToImage); GD(vkCmdCopyImageToBuffer); GD(vkCmdPipelineBarrier); GD(vkResetCommandBuffer);
    GI(vkGetPhysicalDeviceMemoryProperties);
    VkQueue queue;
    vkGetDeviceQueue(device, 0, 0, &queue);

    fx_runtime::Functions functions;
    if (const char* missing = functions.Load(gipa, instance, device)) { std::printf("missing %s\n", missing); return 1; }

    const uint32_t W = 320, H = 200;
    VkPhysicalDeviceMemoryProperties mem;
    vkGetPhysicalDeviceMemoryProperties(physical, &mem);
    auto memoryType = [&](uint32_t bits, VkMemoryPropertyFlags flags) {
        for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & flags) == flags) return i;
        return 0u;
    };
    auto image = [&](VkFormat format) {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D; info.format = format; info.extent = {W, H, 1}; info.mipLevels = 1; info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT; info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
            (format == VK_FORMAT_B8G8R8A8_UNORM ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
        VkImage result; CHECK(vkCreateImage(device, &info, nullptr, &result));
        VkMemoryRequirements req; vkGetImageMemoryRequirements(device, result, &req);
        VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; a.allocationSize = req.size;
        a.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory m; CHECK(vkAllocateMemory(device, &a, nullptr, &m)); CHECK(vkBindImageMemory(device, result, m, 0));
        return result;
    };
    auto buffer = [&](VkDeviceSize size, void** mapped) {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; info.size = size;
        info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer result; CHECK(vkCreateBuffer(device, &info, nullptr, &result));
        VkMemoryRequirements req; vkGetBufferMemoryRequirements(device, result, &req);
        VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; a.allocationSize = req.size;
        a.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkDeviceMemory m; CHECK(vkAllocateMemory(device, &a, nullptr, &m)); CHECK(vkBindBufferMemory(device, result, m, 0));
        CHECK(vkMapMemory(device, m, 0, size, 0, mapped));
        return result;
    };
    VkImage color = image(VK_FORMAT_B8G8R8A8_UNORM), depth = image(VK_FORMAT_R32_SFLOAT);
    void *colorData, *depthData, *readData;
    VkBuffer colorBuffer = buffer(W * H * 4, &colorData), depthBuffer = buffer(W * H * 4, &depthData), readBuffer = buffer(W * H * 4, &readData);
    // Camera 100 units over a grey floor looking at a red wall 400 units away; depth as ReShade's linearisation with
    // far plane 1000 reads it (RESHADE_DEPTH_INPUT_IS_REVERSED=0): d = L F / (1 + L (F - 1)), L = z / F
    const float F = 1000;
    for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
        const float ndcy = 1 - 2.0f * (y + 0.5f) / H;
        float z = 400; uint32_t bgra = 0xffe02020; // wall: B G R A in memory order -> 0xAARRGGBB little endian
        if (ndcy < 0 && -100 / ndcy < 400) { z = -100 / ndcy; bgra = 0xff707070; }
        if (x > W / 2 - 20 && x < W / 2 + 20 && y > H / 2 && y < H / 2 + 50) { z = 250; bgra = 0xff20e020; } // a green box
        const float L = z / F;
        static_cast<uint32_t*>(colorData)[y * W + x] = bgra;
        static_cast<float*>(depthData)[y * W + x] = L * F / (1 + L * (F - 1));
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool; CHECK(vkCreateCommandPool(device, &pci, nullptr, &pool));
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; cai.commandPool = pool; cai.commandBufferCount = 1;
    VkCommandBuffer cmd; CHECK(vkAllocateCommandBuffers(device, &cai, &cmd));
    auto submit = [&](auto&& record) {
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CHECK(vkBeginCommandBuffer(cmd, &b));
        record();
        CHECK(vkEndCommandBuffer(cmd));
        VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO}; s.commandBufferCount = 1; s.pCommandBuffers = &cmd;
        CHECK(vkQueueSubmit(queue, 1, &s, VK_NULL_HANDLE)); CHECK(vkQueueWaitIdle(queue));
    };
    auto barrier = [&](VkImage img, VkImageLayout from, VkImageLayout to) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; b.oldLayout = from; b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = img; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    VkBufferImageCopy region{}; region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; region.imageExtent = {W, H, 1};
    // The game's images sit in their own layouts: colour as a render target would, depth for sampling
    const VkImageLayout colorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, depthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    auto upload = [&] {
        submit([&] {
            barrier(color, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            barrier(depth, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdCopyBufferToImage(cmd, colorBuffer, color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            vkCmdCopyBufferToImage(cmd, depthBuffer, depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            barrier(color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, colorLayout);
            barrier(depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, depthLayout);
        });
    };

    fx_runtime::Settings settings;
    settings.shaderDirectory = argv[1];
    settings.textureDirectory = argv[2];
    for (int i = 3; i < argc; ++i) settings.effects.push_back(argv[i]);
    settings.definitions = {{"RESHADE_DEPTH_INPUT_IS_REVERSED", "0"}, {"RESHADE_DEPTH_LINEARIZATION_FAR_PLANE", "1000.0"},
        {"RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN", "0"}, {"RESHADE_DEPTH_INPUT_IS_LOGARITHMIC", "0"}};
    fx_runtime::Runtime runtime;
    const auto started = std::chrono::steady_clock::now();
    const bool loaded = runtime.Load(functions, physical, device, W, H, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R32_SFLOAT, settings,
        [](const std::string& line) { std::printf("runtime: %s\n", line.c_str()); });
    std::printf("load %s in %.1f s, %zu passes\n", loaded ? "ok" : "FAILED",
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(), runtime.PassCount());
    if (!loaded) return 1;

    uint32_t frames = 6;
    double changed = 0, maxDiff = 0;
    for (uint32_t frame = 0; frame < frames; ++frame) {
        upload();
        const auto t0 = std::chrono::steady_clock::now();
        const bool noDepth = std::getenv("NO_DEPTH") != nullptr;
        submit([&] { runtime.Record(cmd, {{color, colorLayout}, noDepth ? fx_runtime::FrameImage{} : fx_runtime::FrameImage{depth, depthLayout}, 16.6f}); });
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        submit([&] {
            barrier(color, colorLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vkCmdCopyImageToBuffer(cmd, color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readBuffer, 1, &region);
            barrier(color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, colorLayout);
        });
        changed = 0; maxDiff = 0;
        for (uint32_t i = 0; i < W * H; ++i) {
            const uint32_t a = static_cast<uint32_t*>(colorData)[i], b = static_cast<uint32_t*>(readData)[i];
            double d = 0;
            for (int c = 0; c < 24; c += 8) d += std::abs(int((a >> c) & 255) - int((b >> c) & 255));
            if (d > 3) ++changed;
            maxDiff = std::max(maxDiff, d);
        }
        auto px = [&](uint32_t x, uint32_t y) { return static_cast<uint32_t*>(readData)[y * W + x]; };
        std::printf("frame %u: %.0f ms, %.1f%% pixels changed, max diff %.0f; floor by wall %08X, floor near %08X, wall %08X, box %08X\n",
            frame, ms, 100.0 * changed / (W * H), maxDiff, px(W / 4, H / 2 + 12), px(W / 4, H - 5), px(W / 4, 20), px(W / 2, H / 2 + 25));
    }
    std::printf("validation errors: %u\n", validationErrors);
    std::FILE* out = std::fopen("/out/result.ppm", "wb");
    if (out) {
        std::fprintf(out, "P6 %u %u 255\n", W, H);
        for (uint32_t i = 0; i < W * H; ++i) {
            const uint32_t p = static_cast<uint32_t*>(readData)[i];
            const unsigned char rgb[3] = {uint8_t(p >> 16), uint8_t(p >> 8), uint8_t(p)};
            std::fwrite(rgb, 1, 3, out);
        }
        std::fclose(out);
    }
    return validationErrors ? 1 : 0;
}
