#pragma once

// The game's side of the FSR exchange under DXVK: the helper's shared D3D12 textures and fences imported into DXVK's
// Vulkan device, and the copies between them and the game's surfaces submitted to DXVK's own queue. The same scheme as
// FusionFix's upscaler bridge, which runs on Windows AMD and NVIDIA drivers.

#define VK_NO_PROTOTYPES
#include <vulkan/vk_platform.h>
#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_win32.h>

#include <array>
#include <cstdint>
#include <cstring>

#include "fsr_link.hpp"
#include "rt_link.hpp"
#include "dx12_helper_client.hpp"

namespace dxvk_bridge {

// DXVK's d3d9_interfaces.h, declared here for this plugin's C-style D3D9 headers
struct InteropTexture {
    virtual HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) = 0;
    virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
    virtual ULONG STDMETHODCALLTYPE Release() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanImageInfo(VkImage* image, VkImageLayout* layout, VkImageCreateInfo* info) = 0;
};

struct InteropDevice {
    virtual HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) = 0;
    virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
    virtual ULONG STDMETHODCALLTYPE Release() = 0;
    virtual void STDMETHODCALLTYPE GetVulkanHandles(VkInstance* instance, VkPhysicalDevice* physicalDevice, VkDevice* device) = 0;
    virtual void STDMETHODCALLTYPE GetSubmissionQueue(VkQueue* queue, uint32_t* queueIndex, uint32_t* queueFamilyIndex) = 0;
    virtual void STDMETHODCALLTYPE TransitionTextureLayout(InteropTexture* texture, const VkImageSubresourceRange* subresources,
        VkImageLayout oldLayout, VkImageLayout newLayout) = 0;
    virtual void STDMETHODCALLTYPE FlushRenderingCommands() = 0;
    virtual void STDMETHODCALLTYPE LockSubmissionQueue() = 0;
    virtual void STDMETHODCALLTYPE ReleaseSubmissionQueue() = 0;
};

constexpr GUID InteropTextureId{0xd56344f5, 0x8d35, 0x46fd, {0x80, 0x6d, 0x94, 0xc3, 0x51, 0xb4, 0x72, 0xc1}};
constexpr GUID InteropDeviceId{0x2eaa4b89, 0x0107, 0x4bdb, {0x87, 0xf7, 0x0f, 0x54, 0x1c, 0x49, 0x3c, 0xe0}};

struct Vulkan {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 vkGetPhysicalDeviceProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkCreateImage vkCreateImage = nullptr;
    PFN_vkDestroyImage vkDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
    PFN_vkAllocateMemory vkAllocateMemory = nullptr;
    PFN_vkFreeMemory vkFreeMemory = nullptr;
    PFN_vkBindImageMemory vkBindImageMemory = nullptr;
    PFN_vkGetMemoryWin32HandlePropertiesKHR vkGetMemoryWin32HandlePropertiesKHR = nullptr;
    PFN_vkCreateSemaphore vkCreateSemaphore = nullptr;
    PFN_vkDestroySemaphore vkDestroySemaphore = nullptr;
    PFN_vkImportSemaphoreWin32HandleKHR vkImportSemaphoreWin32HandleKHR = nullptr;
    PFN_vkGetSemaphoreWin32HandleKHR vkGetSemaphoreWin32HandleKHR = nullptr;
    PFN_vkSignalSemaphore vkSignalSemaphore = nullptr;
    PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
    PFN_vkCmdCopyImage vkCmdCopyImage = nullptr;
    PFN_vkQueueSubmit vkQueueSubmit = nullptr;
    PFN_vkCreateFence vkCreateFence = nullptr;
    PFN_vkWaitForFences vkWaitForFences = nullptr;
    PFN_vkResetFences vkResetFences = nullptr;

    bool LoadFrom(HMODULE loader, VkInstance instance, VkDevice device, bool wine, int& failCode)
    {
        if (!loader) { failCode = 1; return false; }
        vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            reinterpret_cast<void*>(GetProcAddress(loader, "vkGetInstanceProcAddr")));
        if (!vkGetInstanceProcAddr) { failCode = 2; return false; }
#define FEAR_VK_INSTANCE(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name))
#define FEAR_VK_DEVICE(name) name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name))
        FEAR_VK_INSTANCE(vkGetDeviceProcAddr);
        if (!vkGetDeviceProcAddr) { failCode = 3; return false; }
        FEAR_VK_INSTANCE(vkGetPhysicalDeviceProperties2);
        if (!vkGetPhysicalDeviceProperties2) {
            vkGetPhysicalDeviceProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
                vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2KHR"));
        }
        if (!vkGetPhysicalDeviceProperties2) { failCode = 4; return false; }
        FEAR_VK_INSTANCE(vkGetPhysicalDeviceMemoryProperties);
        if (!vkGetPhysicalDeviceMemoryProperties) { failCode = 5; return false; }
        FEAR_VK_DEVICE(vkCreateImage);
        FEAR_VK_DEVICE(vkDestroyImage);
        FEAR_VK_DEVICE(vkGetImageMemoryRequirements);
        FEAR_VK_DEVICE(vkAllocateMemory);
        FEAR_VK_DEVICE(vkFreeMemory);
        FEAR_VK_DEVICE(vkBindImageMemory);
        FEAR_VK_DEVICE(vkGetMemoryWin32HandlePropertiesKHR);
        FEAR_VK_DEVICE(vkCreateSemaphore);
        FEAR_VK_DEVICE(vkDestroySemaphore);
        FEAR_VK_DEVICE(vkImportSemaphoreWin32HandleKHR);
        FEAR_VK_DEVICE(vkGetSemaphoreWin32HandleKHR);
        FEAR_VK_DEVICE(vkSignalSemaphore);
        FEAR_VK_DEVICE(vkCreateCommandPool);
        FEAR_VK_DEVICE(vkAllocateCommandBuffers);
        FEAR_VK_DEVICE(vkBeginCommandBuffer);
        FEAR_VK_DEVICE(vkEndCommandBuffer);
        FEAR_VK_DEVICE(vkResetCommandBuffer);
        FEAR_VK_DEVICE(vkCmdPipelineBarrier);
        FEAR_VK_DEVICE(vkCmdCopyImage);
        FEAR_VK_DEVICE(vkQueueSubmit);
        FEAR_VK_DEVICE(vkCreateFence);
        FEAR_VK_DEVICE(vkWaitForFences);
        FEAR_VK_DEVICE(vkResetFences);
#undef FEAR_VK_INSTANCE
#undef FEAR_VK_DEVICE
        const void* const core[] = {
            reinterpret_cast<const void*>(vkCreateImage), reinterpret_cast<const void*>(vkDestroyImage),
            reinterpret_cast<const void*>(vkGetImageMemoryRequirements), reinterpret_cast<const void*>(vkAllocateMemory),
            reinterpret_cast<const void*>(vkFreeMemory), reinterpret_cast<const void*>(vkBindImageMemory),
            reinterpret_cast<const void*>(vkCreateSemaphore), reinterpret_cast<const void*>(vkDestroySemaphore),
            reinterpret_cast<const void*>(vkCreateCommandPool), reinterpret_cast<const void*>(vkAllocateCommandBuffers),
            reinterpret_cast<const void*>(vkBeginCommandBuffer), reinterpret_cast<const void*>(vkEndCommandBuffer),
            reinterpret_cast<const void*>(vkResetCommandBuffer), reinterpret_cast<const void*>(vkCmdPipelineBarrier),
            reinterpret_cast<const void*>(vkCmdCopyImage), reinterpret_cast<const void*>(vkQueueSubmit),
            reinterpret_cast<const void*>(vkCreateFence), reinterpret_cast<const void*>(vkWaitForFences),
            reinterpret_cast<const void*>(vkResetFences),
        };
        for (int i = 0; i < static_cast<int>(sizeof(core) / sizeof(core[0])); ++i) {
            if (!core[i]) { failCode = 100 + i; return false; }
        }
        if (!wine) {
            if (!vkGetMemoryWin32HandlePropertiesKHR) { failCode = 200; return false; }
            if (!vkImportSemaphoreWin32HandleKHR) { failCode = 201; return false; }
            if (!vkSignalSemaphore) { failCode = 202; return false; }
        }
        failCode = 0;
        return true;
    }

    bool Load(VkInstance instance, VkDevice device, bool wine, int& failCode)
    {
        const wchar_t* first = wine ? L"winevulkan.dll" : L"vulkan-1.dll";
        const wchar_t* second = wine ? L"vulkan-1.dll" : L"winevulkan.dll";
        int code1 = 0, code2 = 0;
        if (LoadFrom(GetModuleHandleW(first), instance, device, wine, code1)) return true;
        if (LoadFrom(GetModuleHandleW(second), instance, device, wine, code2)) return true;
        failCode = (wine ? 1000000 : 0) + code1 * 1000 + code2;
        return false;
    }
};

struct GameImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageCreateInfo info{};
};

// A D3D9 surface or texture of DXVK, which can also be the back buffer
template <typename Resource>
bool GetGameImage(Resource* resource, GameImage& out)
{
    InteropTexture* interop = nullptr;
    if (!resource || FAILED(resource->lpVtbl->QueryInterface(resource, InteropTextureId, reinterpret_cast<void**>(&interop))) ||
        !interop) return false;
    out.info = {};
    out.info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    const HRESULT result = interop->GetVulkanImageInfo(&out.image, &out.layout, &out.info);
    interop->Release();
    return SUCCEEDED(result) && out.image != VK_NULL_HANDLE;
}

inline VkImageMemoryBarrier ImageBarrier(VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
    VkAccessFlags srcAccess, VkAccessFlags dstAccess,
    uint32_t srcQueueFamily = VK_QUEUE_FAMILY_IGNORED, uint32_t dstQueueFamily = VK_QUEUE_FAMILY_IGNORED)
{
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = srcQueueFamily;
    barrier.dstQueueFamilyIndex = dstQueueFamily;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return barrier;
}

inline VkImageCopy FullCopy(uint32_t width, uint32_t height)
{
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {width, height, 1};
    return copy;
}

class Bridge {
public:
    // The last failure: the step and the Vulkan result, for the log
    const char* failure = nullptr;
    int result = 0;
    LUID luid{};

    static bool DetectWine()
    {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return (ntdll && GetProcAddress(ntdll, "wine_get_version")) || GetModuleHandleW(L"winevulkan.dll") != nullptr;
    }

    template <typename Device>
    bool Init(Device* d3d9)
    {
        wine_ = DetectWine();
        if (FAILED(d3d9->lpVtbl->QueryInterface(d3d9, InteropDeviceId, reinterpret_cast<void**>(&interop_))) || !interop_) {
            interop_ = nullptr;
            return Fail("no-dxvk-interop");
        }
        interop_->GetVulkanHandles(&instance_, &physicalDevice_, &device_);
        uint32_t queueIndex = 0;
        interop_->GetSubmissionQueue(&queue_, &queueIndex, &queueFamily_);
        if (!instance_ || !physicalDevice_ || !device_ || !queue_) return Fail("no-vulkan-handles");
        int loadCode = 0;
        if (!vk_.Load(instance_, device_, wine_, loadCode)) return Fail("vulkan-external-functions", loadCode);

        VkPhysicalDeviceIDProperties id{};
        id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &id;
        vk_.vkGetPhysicalDeviceProperties2(physicalDevice_, &properties);
        if (!id.deviceLUIDValid) return Fail("no-device-luid");
        std::memcpy(&luid, id.deviceLUID, sizeof(luid));

        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = queueFamily_;
        if (!Check(vk_.vkCreateCommandPool(device_, &poolInfo, nullptr, &pool_), "create-command-pool")) return false;
        for (auto& slot : slots_) {
            VkCommandBuffer buffers[2]{};
            VkCommandBufferAllocateInfo allocate{};
            allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            allocate.commandPool = pool_;
            allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocate.commandBufferCount = 2;
            if (!Check(vk_.vkAllocateCommandBuffers(device_, &allocate, buffers), "allocate-command-buffers")) return false;
            slot.inputs = buffers[0];
            slot.output = buffers[1];
            VkFenceCreateInfo fenceInfo{};
            fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            if (!Check(vk_.vkCreateFence(device_, &fenceInfo, nullptr, &slot.fence), "create-fence")) return false;
        }
        return true;
    }

    bool Ready() const { return images_[fsr_link::Output].image != VK_NULL_HANDLE; }
    bool IsWine() const { return wine_; }
    bool WaitOnCpu() const { return wine_ && !gameFence_; }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    uint32_t OutputWidth() const { return outputWidth_; }
    uint32_t OutputHeight() const { return outputHeight_; }

    // Wine/Proton: create two exportable timeline semaphores on DXVK's device and duplicate their handles into the
    // helper before Configure. If unavailable, falls back to CPU sync.
    bool PrepareGameFence(fsr_link::Shared& shared, HANDLE helperProcess)
    {
        DestroySemaphores();
        shared.inputFenceHandle = 0;
        shared.outputFenceHandle = 0;
        if (!wine_ || !helperProcess || !vk_.vkGetSemaphoreWin32HandleKHR) return false;
        if (!ExportSemaphore(inputSemaphore_, helperProcess, shared.inputFenceHandle) ||
            !ExportSemaphore(outputSemaphore_, helperProcess, shared.outputFenceHandle)) {
            DestroySemaphores();
            shared.inputFenceHandle = 0;
            shared.outputFenceHandle = 0;
            return false;
        }
        return true;
    }

    // The textures and fences of a Configure answer. The game owns the handles and closes them, imported or not.
    bool Import(fsr_link::Shared& shared, uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight)
    {
        // Release previous images (under Wine, keep the game semaphores PrepareGameFence just created if GameFence held)
        ReleaseImages();
        gameFence_ = wine_ && (shared.configureFlags & fsr_link::ConfigureGameFence) != 0;
        if (!gameFence_) DestroySemaphores();

        bool ok = true;
        for (unsigned i = 0; i < fsr_link::TextureCount && ok; ++i) {
            // The occlusion and the bounce at half the render size, the reflections at the render size (fsr_server.hpp)
            if (i == fsr_link::Generated && !shared.textureHandles[i]) continue;
            const bool output = i == fsr_link::Output || i == fsr_link::Generated, shadows = i == fsr_link::LampShadows;
            const bool lighting = i >= fsr_link::Occlusion, half = lighting && !shadows && i != fsr_link::Reflection;
            ok = ImportImage(images_[i], reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared.textureHandles[i])),
                shadows ? rt_link::ShadowWidth : output ? outputWidth : half ? (width + 1) / 2 : width,
                shadows ? rt_link::ShadowHeight : output ? outputHeight : half ? (height + 1) / 2 : height,
                lighting ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM);
        }
        if (!wine_) {
            ok = ok && ImportFence(inputSemaphore_, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared.inputFenceHandle))) &&
                ImportFence(outputSemaphore_, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared.outputFenceHandle)));
        }
        for (auto& handle : shared.textureHandles) {
            if (handle) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)));
            handle = 0;
        }
        for (auto* handle : {&shared.inputFenceHandle, &shared.outputFenceHandle}) {
            if (*handle) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(*handle)));
            *handle = 0;
        }
        if (!ok) {
            ReleaseImports();
            return false;
        }
        width_ = width;
        height_ = height;
        outputWidth_ = outputWidth;
        outputHeight_ = outputHeight;
        return true;
    }

    // DXVK's recorded work is submitted first, so the game images are current. Before the images are looked up, too:
    // DXVK can give a resource new storage, which only its command thread knows about.
    void Flush() { interop_->FlushRenderingCommands(); }

    // Copies the scene and the packed depth into the shared textures and signals the input fence at value, then queues the
    // copy of the helper's output into target behind the output fence at the same value. Flush first; no D3D9 call may come
    // in between.
    // objectMotion may be null: the helper then uses the camera's motion everywhere.
    // A null target requests only the FP16 lighting copies for the pending scene composite.
    template <typename Surface, typename Texture>
    bool SubmitFrame(Surface* scene, Texture* packedDepth, Texture* objectMotion, Surface* target, uint64_t value,
        const std::array<Texture*, fsr_link::LightingTextures>& lighting = {}, Texture* reflectionNormals = nullptr,
        Texture* nativeColor = nullptr, Texture* reflectionSpecular = nullptr, Texture* reflectionSource = nullptr,
        Texture* ambientColor = nullptr, Surface* generated = nullptr)
    {
        GameImage intermediate, color, depth, moving, destination, normals, native, specular, reflected, ambient;
        std::array<GameImage, fsr_link::LightingTextures> lightingImages{};
        if (generated && (!GetGameImage(generated, intermediate) || !Matches(intermediate, outputWidth_, outputHeight_)))
            return Fail("generated-image");
        if (!GetGameImage(scene, color) || !GetGameImage(packedDepth, depth) || (target && !GetGameImage(target, destination)) ||
            (objectMotion && !GetGameImage(objectMotion, moving)) ||
            (reflectionNormals && !GetGameImage(reflectionNormals, normals)) ||
            (reflectionSpecular && !GetGameImage(reflectionSpecular, specular)) ||
            (reflectionSource && !GetGameImage(reflectionSource, reflected)) ||
            (ambientColor && !GetGameImage(ambientColor, ambient)) ||
            (nativeColor && !GetGameImage(nativeColor, native))) {
            return Fail("game-image-lookup");
        }
        for (unsigned i = 0; i < lighting.size(); ++i) {
            if (!lighting[i]) continue;
            auto& image = lightingImages[i];
            if (!GetGameImage(lighting[i], image)) return Fail("game-lighting-image");
            const bool shadows = fsr_link::Occlusion + i == fsr_link::LampShadows;
            const bool full = fsr_link::Occlusion + i == fsr_link::Reflection;
            const uint32_t width = shadows ? rt_link::ShadowWidth : full ? width_ : (width_ + 1) / 2;
            const uint32_t height = shadows ? rt_link::ShadowHeight : full ? height_ : (height_ + 1) / 2;
            if (image.info.format != VK_FORMAT_R16G16B16A16_SFLOAT || image.info.extent.width != width ||
                image.info.extent.height != height) {
                result = static_cast<int>(image.info.format);
                return Fail("game-lighting-format");
            }
        }
        if (!Matches(color, width_, height_) || !Matches(depth, width_, height_) ||
            (objectMotion && !Matches(moving, width_, height_)) ||
            (reflectionNormals && !Matches(normals, width_, height_)) ||
            (reflectionSpecular && !Matches(specular, width_, height_)) ||
            (reflectionSource && !Matches(reflected, width_, height_)) ||
            (ambientColor && !Matches(ambient, width_, height_)) ||
            (nativeColor && !Matches(native, width_, height_)) || (target && !Matches(destination, outputWidth_, outputHeight_))) {
            result = static_cast<int>(color.info.format) * 1000 + static_cast<int>(depth.info.format);
            return Fail("game-image-format");
        }

        auto& slot = NextSlot();
        VkCommandBuffer inputs = slot.inputs;
        Begin(inputs);
        VkImageMemoryBarrier before[2 * fsr_link::Output], after[2 * fsr_link::Output];
        unsigned count = 0;
        const auto shareInput = [&](const GameImage& source, unsigned index) {
            before[count] = ImageBarrier(source.image, source.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            after[count++] = ImageBarrier(source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, source.layout,
                VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
            before[count] = ImageBarrier(images_[index].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT);
            // Handed over to D3D12, where it is in the common state
            after[count++] = ImageBarrier(images_[index].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, 0, queueFamily_, VK_QUEUE_FAMILY_EXTERNAL);
        };
        shareInput(color, fsr_link::Color);
        shareInput(depth, fsr_link::PackedDepth);
        if (objectMotion) shareInput(moving, fsr_link::ObjectMotion);
        if (reflectionNormals) shareInput(normals, fsr_link::ReflectionNormals);
        if (reflectionSpecular) shareInput(specular, fsr_link::ReflectionSpecular);
        if (reflectionSource) shareInput(reflected, fsr_link::ReflectionSource);
        if (nativeColor) shareInput(native, fsr_link::NativeColor);
        if (ambientColor) shareInput(ambient, fsr_link::AmbientColor);
        vk_.vkCmdPipelineBarrier(inputs, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
            0, nullptr, count, before);
        const VkImageCopy inputCopy = FullCopy(width_, height_);
        vk_.vkCmdCopyImage(inputs, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images_[fsr_link::Color].image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inputCopy);
        vk_.vkCmdCopyImage(inputs, depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images_[fsr_link::PackedDepth].image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inputCopy);
        if (objectMotion) {
            vk_.vkCmdCopyImage(inputs, moving.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images_[fsr_link::ObjectMotion].image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inputCopy);
        }
        if (reflectionNormals) {
            vk_.vkCmdCopyImage(inputs, normals.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                images_[fsr_link::ReflectionNormals].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inputCopy);
        }
        if (reflectionSpecular) {
            vk_.vkCmdCopyImage(inputs, specular.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                images_[fsr_link::ReflectionSpecular].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inputCopy);
        }
        if (reflectionSource) {
            vk_.vkCmdCopyImage(inputs, reflected.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                images_[fsr_link::ReflectionSource].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inputCopy);
        }
        if (nativeColor) {
            vk_.vkCmdCopyImage(inputs, native.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                images_[fsr_link::NativeColor].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inputCopy);
        }
        if (ambientColor) {
            vk_.vkCmdCopyImage(inputs, ambient.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                images_[fsr_link::AmbientColor].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inputCopy);
        }
        vk_.vkCmdPipelineBarrier(inputs, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, count, after);
        vk_.vkEndCommandBuffer(inputs);

        VkCommandBuffer output = slot.output;
        Begin(output);
        const VkImage shared = images_[fsr_link::Output].image;
        VkImageMemoryBarrier take[4 + 2 * fsr_link::LightingTextures], give[4 + 2 * fsr_link::LightingTextures];
        uint32_t barriers = 0;
        const auto addCopy = [&](VkImage shared, const GameImage& game) {
            take[barriers] = ImageBarrier(shared, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0,
                VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_EXTERNAL, queueFamily_);
            give[barriers++] = ImageBarrier(shared, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_READ_BIT, 0, queueFamily_, VK_QUEUE_FAMILY_EXTERNAL);
            take[barriers] = ImageBarrier(game.image, game.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            give[barriers++] = ImageBarrier(game.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, game.layout,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        };
        if (target) addCopy(shared, destination);
        if (generated) addCopy(images_[fsr_link::Generated].image, intermediate);
        for (unsigned i = 0; i < lighting.size(); ++i)
            if (lighting[i]) addCopy(images_[fsr_link::Occlusion + i].image, lightingImages[i]);
        vk_.vkCmdPipelineBarrier(output, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
            0, nullptr, barriers, take);
        if (target) {
            const VkImageCopy outputCopy = FullCopy(outputWidth_, outputHeight_);
            if (generated) vk_.vkCmdCopyImage(output, images_[fsr_link::Generated].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                intermediate.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &outputCopy);
            vk_.vkCmdCopyImage(output, shared, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination.image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &outputCopy);
        }
        for (unsigned i = 0; i < lighting.size(); ++i) {
            if (!lighting[i]) continue;
            const auto& image = lightingImages[i];
            const VkImageCopy copy = FullCopy(image.info.extent.width, image.info.extent.height);
            vk_.vkCmdCopyImage(output, images_[fsr_link::Occlusion + i].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        }
        vk_.vkCmdPipelineBarrier(output, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, barriers, give);
        vk_.vkEndCommandBuffer(output);

        if (WaitOnCpu()) {
            // Wine without shared semaphores: submit the input copies and wait on the CPU so the helper sees them,
            // then FinishOutput submits the output copies once the helper has answered Evaluate.
            VkSubmitInfo submit{};
            submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &inputs;
            interop_->LockSubmissionQueue();
            const VkResult submitted = vk_.vkQueueSubmit(queue_, 1, &submit, slot.fence);
            interop_->ReleaseSubmissionQueue();
            if (!Check(submitted, "queue-submit-inputs")) return false;
            const VkResult waited = vk_.vkWaitForFences(device_, 1, &slot.fence, VK_TRUE, 2000000000ull);
            vk_.vkResetFences(device_, 1, &slot.fence);
            if (!Check(waited, "wait-inputs")) return false;
            pendingOutputSlot_ = slot_;
            hasPendingOutput_ = true;
            return true;
        }

        // Two batches: the copies in and the input fence, then the wait for the helper and the copy out
        const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkTimelineSemaphoreSubmitInfo signalValue{}, waitValue{};
        signalValue.sType = waitValue.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        signalValue.signalSemaphoreValueCount = 1;
        signalValue.pSignalSemaphoreValues = &value;
        waitValue.waitSemaphoreValueCount = 1;
        waitValue.pWaitSemaphoreValues = &value;
        VkSubmitInfo submits[2]{};
        submits[0].sType = submits[1].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submits[0].pNext = &signalValue;
        submits[0].commandBufferCount = 1;
        submits[0].pCommandBuffers = &inputs;
        submits[0].signalSemaphoreCount = 1;
        submits[0].pSignalSemaphores = &inputSemaphore_;
        submits[1].pNext = &waitValue;
        submits[1].waitSemaphoreCount = 1;
        submits[1].pWaitSemaphores = &outputSemaphore_;
        submits[1].pWaitDstStageMask = &waitStage;
        submits[1].commandBufferCount = 1;
        submits[1].pCommandBuffers = &output;

        interop_->LockSubmissionQueue();
        const VkResult submitted = vk_.vkQueueSubmit(queue_, 2, submits, slot.fence);
        interop_->ReleaseSubmissionQueue();
        if (!Check(submitted, "queue-submit")) return false;
        slot.submitted = true;
        return true;
    }

    // Wine CPU-sync: submit the output copy recorded by SubmitFrame once the helper has answered Evaluate.
    bool FinishOutput()
    {
        if (!hasPendingOutput_) return true;
        hasPendingOutput_ = false;
        auto& slot = slots_[pendingOutputSlot_];
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &slot.output;
        interop_->LockSubmissionQueue();
        const VkResult submitted = vk_.vkQueueSubmit(queue_, 1, &submit, slot.fence);
        interop_->ReleaseSubmissionQueue();
        if (!Check(submitted, "queue-submit-output")) return false;
        slot.submitted = true;
        return true;
    }

    // The helper will not signal value any more: the copy that waits for it is let go from the CPU
    void SignalFromCpu(uint64_t value)
    {
        if (!outputSemaphore_ || !vk_.vkSignalSemaphore) return;
        VkSemaphoreSignalInfo signal{};
        signal.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
        signal.semaphore = outputSemaphore_;
        signal.value = value;
        vk_.vkSignalSemaphore(device_, &signal);
    }

    bool PrepareUniversalGameFence(UpscalerProtocol::Shared& shared, HANDLE helperProcess)
    {
        DestroySemaphores();
        shared.InputFenceHandle = 0;
        shared.OutputFenceHandle = 0;
        if (!wine_ || !helperProcess || !vk_.vkGetSemaphoreWin32HandleKHR) return false;
        if (!ExportSemaphore(inputSemaphore_, helperProcess, shared.InputFenceHandle) ||
            !ExportSemaphore(outputSemaphore_, helperProcess, shared.OutputFenceHandle)) {
            DestroySemaphores();
            shared.InputFenceHandle = 0;
            shared.OutputFenceHandle = 0;
            return false;
        }
        return true;
    }

    bool ImportUniversal(UpscalerProtocol::Shared& shared, uint32_t width, uint32_t height,
        uint32_t outputWidth, uint32_t outputHeight)
    {
        ReleaseImages();
        gameFence_ = wine_ && (shared.Flags & UpscalerProtocol::ConfigureFlags::GameFence) != 0;
        if (!gameFence_) DestroySemaphores();

        using T = UpscalerProtocol::Texture;
        auto h = [&](T t) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared.TextureHandles[static_cast<size_t>(t)])); };
        bool ok =
            ImportImage(uColor_, h(T::Color), width, height, VK_FORMAT_R16G16B16A16_SFLOAT) &&
            ImportImage(uDepth_, h(T::Depth), width, height, VK_FORMAT_R32_SFLOAT) &&
            ImportImage(uMotion_, h(T::Motion), width, height, VK_FORMAT_R16G16_SFLOAT) &&
            ImportImage(uOutput_, h(T::Output), outputWidth, outputHeight, VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!wine_) {
            ok = ok &&
                ImportFence(inputSemaphore_, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared.InputFenceHandle))) &&
                ImportFence(outputSemaphore_, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared.OutputFenceHandle)));
        }
        for (auto& handle : shared.TextureHandles) {
            if (handle) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)));
            handle = 0;
        }
        for (auto* handle : {&shared.InputFenceHandle, &shared.OutputFenceHandle}) {
            if (*handle) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(*handle)));
            *handle = 0;
        }
        if (!ok) {
            ReleaseImports();
            return false;
        }
        width_ = width;
        height_ = height;
        outputWidth_ = outputWidth;
        outputHeight_ = outputHeight;
        return true;
    }

    template <typename Texture>
    bool SubmitUniversalFrame(Texture* colorTex, Texture* depthTex, Texture* motionTex, Texture* outputTex, uint64_t value)
    {
        GameImage color, depth, motion, dst;
        if (!GetGameImage(colorTex, color) || !GetGameImage(depthTex, depth) ||
            !GetGameImage(motionTex, motion) || !GetGameImage(outputTex, dst))
            return Fail("universal-image-lookup");

        auto& slot = NextSlot();
        VkCommandBuffer inputs = slot.inputs;
        Begin(inputs);
        VkImageMemoryBarrier before[6], after[6];
        unsigned count = 0;
        const auto shareIn = [&](const GameImage& src, SharedImage& sharedImg) {
            before[count] = ImageBarrier(src.image, src.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            after[count++] = ImageBarrier(src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, src.layout,
                VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
            before[count] = ImageBarrier(sharedImg.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT);
            after[count++] = ImageBarrier(sharedImg.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, 0, queueFamily_, VK_QUEUE_FAMILY_EXTERNAL);
        };
        shareIn(color, uColor_);
        shareIn(depth, uDepth_);
        shareIn(motion, uMotion_);
        vk_.vkCmdPipelineBarrier(inputs, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
            0, nullptr, count, before);
        const VkImageCopy inCopy = FullCopy(width_, height_);
        vk_.vkCmdCopyImage(inputs, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uColor_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inCopy);
        vk_.vkCmdCopyImage(inputs, depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uDepth_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inCopy);
        vk_.vkCmdCopyImage(inputs, motion.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uMotion_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inCopy);
        vk_.vkCmdPipelineBarrier(inputs, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, count, after);
        if (!Check(vk_.vkEndCommandBuffer(inputs), "end-universal-inputs")) return false;

        VkCommandBuffer output = slot.output;
        Begin(output);
        VkImageMemoryBarrier outBefore[2] = {
            ImageBarrier(uOutput_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                0, VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_EXTERNAL, queueFamily_),
            ImageBarrier(dst.image, dst.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT),
        };
        VkImageMemoryBarrier outAfter[2] = {
            ImageBarrier(uOutput_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_READ_BIT, 0, queueFamily_, VK_QUEUE_FAMILY_EXTERNAL),
            ImageBarrier(dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst.layout,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
        };
        vk_.vkCmdPipelineBarrier(output, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
            0, nullptr, 2, outBefore);
        const VkImageCopy outCopy = FullCopy(outputWidth_, outputHeight_);
        vk_.vkCmdCopyImage(output, uOutput_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &outCopy);
        vk_.vkCmdPipelineBarrier(output, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, 2, outAfter);
        if (!Check(vk_.vkEndCommandBuffer(output), "end-universal-output")) return false;

        if (WaitOnCpu()) {
            VkSubmitInfo submit{};
            submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &inputs;
            interop_->LockSubmissionQueue();
            const VkResult submitted = vk_.vkQueueSubmit(queue_, 1, &submit, slot.fence);
            interop_->ReleaseSubmissionQueue();
            if (!Check(submitted, "queue-submit-universal-inputs")) return false;
            vk_.vkWaitForFences(device_, 1, &slot.fence, VK_TRUE, 2000000000ull);
            vk_.vkResetFences(device_, 1, &slot.fence);
            pendingOutputSlot_ = slot_;
            hasPendingOutput_ = true;
            return true;
        }

        VkTimelineSemaphoreSubmitInfo signalInfo{};
        signalInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        signalInfo.signalSemaphoreValueCount = 1;
        signalInfo.pSignalSemaphoreValues = &value;
        VkTimelineSemaphoreSubmitInfo waitInfo{};
        waitInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        waitInfo.waitSemaphoreValueCount = 1;
        waitInfo.pWaitSemaphoreValues = &value;
        const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;

        VkSubmitInfo submits[2]{};
        submits[0].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submits[0].pNext = &signalInfo;
        submits[0].commandBufferCount = 1;
        submits[0].pCommandBuffers = &inputs;
        submits[0].signalSemaphoreCount = 1;
        submits[0].pSignalSemaphores = &inputSemaphore_;

        submits[1].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submits[1].pNext = &waitInfo;
        submits[1].waitSemaphoreCount = 1;
        submits[1].pWaitSemaphores = &outputSemaphore_;
        submits[1].pWaitDstStageMask = &waitStage;
        submits[1].commandBufferCount = 1;
        submits[1].pCommandBuffers = &output;

        interop_->LockSubmissionQueue();
        const VkResult submitted = vk_.vkQueueSubmit(queue_, 2, submits, slot.fence);
        interop_->ReleaseSubmissionQueue();
        if (!Check(submitted, "queue-submit-universal")) return false;
        slot.submitted = true;
        return true;
    }

    void ReleaseImports()
    {
        ReleaseImages();
        DestroySemaphores();
        gameFence_ = false;
        hasPendingOutput_ = false;
        width_ = height_ = outputWidth_ = outputHeight_ = 0;
    }

private:
    struct Slot {
        VkCommandBuffer inputs = VK_NULL_HANDLE;
        VkCommandBuffer output = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool submitted = false;
    };

    struct SharedImage {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
    };

    InteropDevice* interop_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t queueFamily_ = 0;
    Vulkan vk_;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    std::array<Slot, 4> slots_{};
    unsigned slot_ = 0;
    std::array<SharedImage, fsr_link::TextureCount> images_{};
    SharedImage uColor_{}, uDepth_{}, uMotion_{}, uOutput_{};
    VkSemaphore inputSemaphore_ = VK_NULL_HANDLE;
    VkSemaphore outputSemaphore_ = VK_NULL_HANDLE;
    uint32_t width_ = 0, height_ = 0, outputWidth_ = 0, outputHeight_ = 0;
    bool wine_ = false;
    bool gameFence_ = false;
    unsigned pendingOutputSlot_ = 0;
    bool hasPendingOutput_ = false;

    void ReleaseImages()
    {
        for (auto& slot : slots_) {
            if (!slot.submitted) continue;
            vk_.vkWaitForFences(device_, 1, &slot.fence, VK_TRUE, 2000000000ull);
            vk_.vkResetFences(device_, 1, &slot.fence);
            slot.submitted = false;
        }
        for (auto& image : images_) {
            if (image.image) vk_.vkDestroyImage(device_, image.image, nullptr);
            if (image.memory) vk_.vkFreeMemory(device_, image.memory, nullptr);
            image = {};
        }
        for (auto* image : {&uColor_, &uDepth_, &uMotion_, &uOutput_}) {
            if (image->image) vk_.vkDestroyImage(device_, image->image, nullptr);
            if (image->memory) vk_.vkFreeMemory(device_, image->memory, nullptr);
            *image = {};
        }
    }

    void DestroySemaphores()
    {
        for (auto* semaphore : {&inputSemaphore_, &outputSemaphore_}) {
            if (*semaphore) vk_.vkDestroySemaphore(device_, *semaphore, nullptr);
            *semaphore = VK_NULL_HANDLE;
        }
    }

    bool ExportSemaphore(VkSemaphore& semaphore, HANDLE helperProcess, uint64_t& target)
    {
        VkExportSemaphoreCreateInfo exportInfo{};
        exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
        exportInfo.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        VkSemaphoreTypeCreateInfo type{};
        type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        type.pNext = &exportInfo;
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        info.pNext = &type;
        if (vk_.vkCreateSemaphore(device_, &info, nullptr, &semaphore) != VK_SUCCESS) {
            semaphore = VK_NULL_HANDLE;
            return false;
        }
        HANDLE handle = nullptr;
        VkSemaphoreGetWin32HandleInfoKHR get{};
        get.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR;
        get.semaphore = semaphore;
        get.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        HANDLE duplicate = nullptr;
        if (vk_.vkGetSemaphoreWin32HandleKHR(device_, &get, &handle) != VK_SUCCESS || !handle ||
            !DuplicateHandle(GetCurrentProcess(), handle, helperProcess, &duplicate, 0, FALSE,
                DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE)) {
            return false;
        }
        target = reinterpret_cast<uintptr_t>(duplicate);
        return true;
    }

    bool Fail(const char* step, int code = 0)
    {
        failure = step;
        result = code;
        return false;
    }

    bool Check(VkResult value, const char* step)
    {
        return value == VK_SUCCESS || Fail(step, value);
    }

    static bool Matches(const GameImage& image, uint32_t width, uint32_t height)
    {
        return image.info.format == VK_FORMAT_B8G8R8A8_UNORM && image.info.samples == VK_SAMPLE_COUNT_1_BIT &&
            image.info.extent.width == width && image.info.extent.height == height;
    }

    void Begin(VkCommandBuffer buffer)
    {
        vk_.vkResetCommandBuffer(buffer, 0);
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk_.vkBeginCommandBuffer(buffer, &begin);
    }

    Slot& NextSlot()
    {
        slot_ = (slot_ + 1) % slots_.size();
        auto& slot = slots_[slot_];
        if (slot.submitted) {
            vk_.vkWaitForFences(device_, 1, &slot.fence, VK_TRUE, 2000000000ull);
            vk_.vkResetFences(device_, 1, &slot.fence);
            slot.submitted = false;
        }
        return slot;
    }

    // Windows: D3D12 resource handle. Wine/Proton: opaque Win32 handle with SAMPLED usage (matching vkd3d-proton).
    bool ImportImage(SharedImage& target, HANDLE handle, uint32_t width, uint32_t height, VkFormat format)
    {
        if (!handle) return Fail("import-missing-handle");
        const auto handleType = wine_ ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT
                                      : VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        VkExternalMemoryImageCreateInfo external{};
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        external.handleTypes = handleType;
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.pNext = &external;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {width, height, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
            (wine_ ? VK_IMAGE_USAGE_SAMPLED_BIT : 0u);
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!Check(vk_.vkCreateImage(device_, &info, nullptr, &target.image), "import-create-image")) return false;

        VkMemoryRequirements requirements{};
        vk_.vkGetImageMemoryRequirements(device_, target.image, &requirements);
        uint32_t types = requirements.memoryTypeBits;
        if (!wine_) {
            VkMemoryWin32HandlePropertiesKHR handleProperties{};
            handleProperties.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
            if (!Check(vk_.vkGetMemoryWin32HandlePropertiesKHR(device_, handleType, handle, &handleProperties), "import-handle-properties")) {
                return false;
            }
            types &= handleProperties.memoryTypeBits;
        }
        VkPhysicalDeviceMemoryProperties memory{};
        vk_.vkGetPhysicalDeviceMemoryProperties(physicalDevice_, &memory);
        uint32_t typeIndex = UINT32_MAX;
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            const auto flags = memory.memoryTypes[i].propertyFlags;
            if (!(types & (1u << i)) || !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
            if (typeIndex == UINT32_MAX || flags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) typeIndex = i;
            if (flags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) break;
        }
        if (typeIndex == UINT32_MAX) return Fail("import-memory-type", static_cast<int>(types));

        VkMemoryDedicatedAllocateInfo dedicated{};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.image = target.image;
        VkImportMemoryWin32HandleInfoKHR import{};
        import.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
        import.pNext = &dedicated;
        import.handleType = handleType;
        import.handle = handle;
        VkMemoryAllocateInfo allocate{};
        allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocate.pNext = &import;
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = typeIndex;
        return Check(vk_.vkAllocateMemory(device_, &allocate, nullptr, &target.memory), "import-allocate-memory") &&
            Check(vk_.vkBindImageMemory(device_, target.image, target.memory, 0), "import-bind-memory");
    }

    // A D3D12 fence of the helper as a timeline semaphore
    bool ImportFence(VkSemaphore& semaphore, HANDLE handle)
    {
        if (!handle) return Fail("import-missing-fence");
        VkSemaphoreTypeCreateInfo type{};
        type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        info.pNext = &type;
        if (!Check(vk_.vkCreateSemaphore(device_, &info, nullptr, &semaphore), "fence-create-semaphore")) {
            semaphore = VK_NULL_HANDLE;
            return false;
        }
        VkImportSemaphoreWin32HandleInfoKHR import{};
        import.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR;
        import.semaphore = semaphore;
        import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
        import.handle = handle;
        return Check(vk_.vkImportSemaphoreWin32HandleKHR(device_, &import), "fence-import");
    }
};

} // namespace dxvk_bridge
