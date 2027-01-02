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

    bool Ready() const { return uOutput_.image != VK_NULL_HANDLE; }
    bool HasUniversalRt() const { return uRtNormal_.image != VK_NULL_HANDLE && uRtSpecular_.image != VK_NULL_HANDLE; }
    bool HasUniversalRtDiffuse() const { return uRtDiffuse_.image != VK_NULL_HANDLE; }
    bool HasUniversalRtReflection() const { return uRtReflection_.image != VK_NULL_HANDLE; }
    bool HasUniversalFg() const { return uPresent_.image != VK_NULL_HANDLE && uGenerated_.image != VK_NULL_HANDLE; }
    bool IsWine() const { return wine_; }
    bool WaitOnCpu() const { return wine_ && !gameFence_; }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    uint32_t OutputWidth() const { return outputWidth_; }
    uint32_t OutputHeight() const { return outputHeight_; }

    void Flush() { interop_->FlushRenderingCommands(); }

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
        if (ok && h(T::RtNormal) && h(T::RtSpecular)) {
            if (!ImportImage(uRtNormal_, h(T::RtNormal), width, height, VK_FORMAT_B8G8R8A8_UNORM) ||
                !ImportImage(uRtSpecular_, h(T::RtSpecular), width, height, VK_FORMAT_B8G8R8A8_UNORM)) {
                DestroyImage(uRtNormal_);
                DestroyImage(uRtSpecular_);
            } else {
                if (h(T::RtDiffuse) && !ImportImage(uRtDiffuse_, h(T::RtDiffuse), width, height, VK_FORMAT_B8G8R8A8_UNORM))
                    DestroyImage(uRtDiffuse_);
                if (h(T::RtReflection) && !ImportImage(uRtReflection_, h(T::RtReflection), width, height, VK_FORMAT_R16G16B16A16_SFLOAT))
                    DestroyImage(uRtReflection_);
            }
        }
        if (ok && h(T::Present) && h(T::Generated)) {
            const VkFormat fgFmt = (shared.Flags & UpscalerProtocol::ConfigureFlags::EightBitFrames)
                ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R16G16B16A16_SFLOAT;
            if (!ImportImage(uPresent_, h(T::Present), outputWidth, outputHeight, fgFmt) ||
                !ImportImage(uGenerated_, h(T::Generated), outputWidth, outputHeight, fgFmt)) {
                DestroyImage(uPresent_);
                DestroyImage(uGenerated_);
            } else if (h(T::HudLess) && !ImportImage(uHudLess_, h(T::HudLess), outputWidth, outputHeight, fgFmt)) {
                DestroyImage(uHudLess_);
            }
        }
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
    bool SubmitUniversalFrame(Texture* colorTex, Texture* depthTex, Texture* motionTex, Texture* outputTex, uint64_t value,
        Texture* rtNormalTex = nullptr, Texture* rtSpecularTex = nullptr, Texture* rtDiffuseTex = nullptr,
        Texture* rtReflectionOutTex = nullptr)
    {
        GameImage color, depth, motion, dst;
        if (!GetGameImage(colorTex, color) || !GetGameImage(depthTex, depth) ||
            !GetGameImage(motionTex, motion) || !GetGameImage(outputTex, dst))
            return Fail("universal-image-lookup");

        GameImage rtNorm{}, rtSpec{}, rtDiff{}, rtReflOut{};
        const bool copyRtNorm = rtNormalTex && uRtNormal_.image && GetGameImage(rtNormalTex, rtNorm);
        const bool copyRtSpec = rtSpecularTex && uRtSpecular_.image && GetGameImage(rtSpecularTex, rtSpec);
        const bool copyRtDiff = rtDiffuseTex && uRtDiffuse_.image && GetGameImage(rtDiffuseTex, rtDiff);
        const bool copyRtRefl = rtReflectionOutTex && uRtReflection_.image && GetGameImage(rtReflectionOutTex, rtReflOut);
        const auto activeW=color.info.extent.width, activeH=color.info.extent.height;
        const auto compatible=[&](const GameImage& image) {
            return image.info.extent.width==activeW && image.info.extent.height==activeH;
        };
        if (!activeW || !activeH || activeW>width_ || activeH>height_ || !compatible(depth) ||
            !compatible(motion) || (copyRtNorm && !compatible(rtNorm)) || (copyRtSpec && !compatible(rtSpec)) ||
            (copyRtDiff && !compatible(rtDiff)) || (copyRtRefl && !compatible(rtReflOut)))
            return Fail("universal-render-extent");

        auto& slot = NextSlot();
        VkCommandBuffer inputs = slot.inputs;
        Begin(inputs);
        VkImageMemoryBarrier before[12], after[12];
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
        if (copyRtNorm) shareIn(rtNorm, uRtNormal_);
        if (copyRtSpec) shareIn(rtSpec, uRtSpecular_);
        if (copyRtDiff) shareIn(rtDiff, uRtDiffuse_);
        vk_.vkCmdPipelineBarrier(inputs, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
            0, nullptr, count, before);
        // Each game image is exactly the active render extent. Shared
        // allocations stay at capacity, including DXR reflection output.
        const VkImageCopy inCopy = FullCopy(activeW,activeH);
        vk_.vkCmdCopyImage(inputs, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uColor_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inCopy);
        vk_.vkCmdCopyImage(inputs, depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uDepth_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inCopy);
        vk_.vkCmdCopyImage(inputs, motion.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uMotion_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inCopy);
        if (copyRtNorm)
            vk_.vkCmdCopyImage(inputs, rtNorm.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uRtNormal_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inCopy);
        if (copyRtSpec)
            vk_.vkCmdCopyImage(inputs, rtSpec.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uRtSpecular_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inCopy);
        if (copyRtDiff)
            vk_.vkCmdCopyImage(inputs, rtDiff.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uRtDiffuse_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inCopy);
        vk_.vkCmdPipelineBarrier(inputs, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, count, after);
        if (!Check(vk_.vkEndCommandBuffer(inputs), "end-universal-inputs")) return false;

        VkCommandBuffer output = slot.output;
        Begin(output);
        VkImageMemoryBarrier outBefore[4], outAfter[4];
        unsigned outCount = 0;
        const auto shareOut = [&](SharedImage& sharedImg, const GameImage& target) {
            outBefore[outCount] = ImageBarrier(sharedImg.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                0, VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_EXTERNAL, queueFamily_);
            outAfter[outCount++] = ImageBarrier(sharedImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_READ_BIT, 0, queueFamily_, VK_QUEUE_FAMILY_EXTERNAL);
            outBefore[outCount] = ImageBarrier(target.image, target.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            outAfter[outCount++] = ImageBarrier(target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, target.layout,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        };
        shareOut(uOutput_, dst);
        if (copyRtRefl) shareOut(uRtReflection_, rtReflOut);
        vk_.vkCmdPipelineBarrier(output, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
            0, nullptr, outCount, outBefore);
        const VkImageCopy outCopy = FullCopy(outputWidth_, outputHeight_);
        vk_.vkCmdCopyImage(output, uOutput_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &outCopy);
        if (copyRtRefl)
            vk_.vkCmdCopyImage(output, uRtReflection_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rtReflOut.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &inCopy);
        vk_.vkCmdPipelineBarrier(output, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, outCount, outAfter);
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

    template <typename Surface>
    bool SubmitUniversalGenerate(Surface* presentSurf, Surface* hudLessSurf, Surface* generatedSurf, uint64_t value)
    {
        if (!HasUniversalFg()) return false;
        GameImage present{}, hudLess{}, generated{};
        if (!GetGameImage(presentSurf, present) || !GetGameImage(generatedSurf, generated))
            return Fail("fg-image-lookup");
        const bool copyHudLess = hudLessSurf && uHudLess_.image && GetGameImage(hudLessSurf, hudLess);

        auto& slot = NextSlot();
        VkCommandBuffer inputs = slot.inputs;
        Begin(inputs);
        VkImageMemoryBarrier before[4], after[4];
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
        shareIn(present, uPresent_);
        if (copyHudLess) shareIn(hudLess, uHudLess_);
        vk_.vkCmdPipelineBarrier(inputs, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
            0, nullptr, count, before);
        const VkImageCopy copy = FullCopy(outputWidth_, outputHeight_);
        vk_.vkCmdCopyImage(inputs, present.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uPresent_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        if (copyHudLess)
            vk_.vkCmdCopyImage(inputs, hudLess.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uHudLess_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        vk_.vkCmdPipelineBarrier(inputs, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, count, after);
        if (!Check(vk_.vkEndCommandBuffer(inputs), "end-fg-inputs")) return false;

        VkCommandBuffer output = slot.output;
        Begin(output);
        VkImageMemoryBarrier outBefore[2] = {
            ImageBarrier(uGenerated_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                0, VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_EXTERNAL, queueFamily_),
            ImageBarrier(generated.image, generated.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT),
        };
        VkImageMemoryBarrier outAfter[2] = {
            ImageBarrier(uGenerated_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_READ_BIT, 0, queueFamily_, VK_QUEUE_FAMILY_EXTERNAL),
            ImageBarrier(generated.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, generated.layout,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
        };
        vk_.vkCmdPipelineBarrier(output, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
            0, nullptr, 2, outBefore);
        vk_.vkCmdCopyImage(output, uGenerated_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, generated.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        vk_.vkCmdPipelineBarrier(output, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, 2, outAfter);
        if (!Check(vk_.vkEndCommandBuffer(output), "end-fg-output")) return false;

        if (WaitOnCpu()) {
            VkSubmitInfo submit{};
            submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &inputs;
            interop_->LockSubmissionQueue();
            const VkResult submitted = vk_.vkQueueSubmit(queue_, 1, &submit, slot.fence);
            interop_->ReleaseSubmissionQueue();
            if (!Check(submitted, "queue-submit-fg-inputs")) return false;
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
        if (!Check(submitted, "queue-submit-fg")) return false;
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
    SharedImage uColor_{}, uDepth_{}, uMotion_{}, uOutput_{};
    SharedImage uRtNormal_{}, uRtSpecular_{}, uRtDiffuse_{}, uRtReflection_{};
    SharedImage uPresent_{}, uGenerated_{}, uHudLess_{};
    VkSemaphore inputSemaphore_ = VK_NULL_HANDLE;
    VkSemaphore outputSemaphore_ = VK_NULL_HANDLE;
    uint32_t width_ = 0, height_ = 0, outputWidth_ = 0, outputHeight_ = 0;
    bool wine_ = false;
    bool gameFence_ = false;
    unsigned pendingOutputSlot_ = 0;
    bool hasPendingOutput_ = false;

    void DestroyImage(SharedImage& image)
    {
        if (image.image) vk_.vkDestroyImage(device_, image.image, nullptr);
        if (image.memory) vk_.vkFreeMemory(device_, image.memory, nullptr);
        image = {};
    }

    void ReleaseImages()
    {
        for (auto& slot : slots_) {
            if (!slot.submitted) continue;
            vk_.vkWaitForFences(device_, 1, &slot.fence, VK_TRUE, 2000000000ull);
            vk_.vkResetFences(device_, 1, &slot.fence);
            slot.submitted = false;
        }
        for (auto* image : {&uColor_, &uDepth_, &uMotion_, &uOutput_, &uRtNormal_, &uRtSpecular_, &uRtDiffuse_, &uRtReflection_,
                            &uPresent_, &uGenerated_, &uHudLess_})
            DestroyImage(*image);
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
