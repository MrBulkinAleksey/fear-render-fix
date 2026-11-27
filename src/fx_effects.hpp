#pragma once

// The effects runtime (fx_runtime.hpp) on DXVK's own Vulkan device: effects are compiled and their resources created on
// a worker thread; each frame the scene and the depth texture are handed over as DXVK's images and the passes are
// submitted to DXVK's queue, between the game's work before and after (the same queue keeps the order, the runtime's
// barriers the memory). Three command buffers take turns, each behind its fence.

#include "dxvk_bridge.hpp"
#include "fx_runtime.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fx_effects {

enum class State { off, loading, ready, failed };

class Host {
public:
    // The failure of the last step, for the log
    std::string failure;

    template <typename Device>
    bool Init(Device* d3d9)
    {
        if (interop_) return true;
        dxvk_bridge::InteropDevice* interop = nullptr;
        if (FAILED(d3d9->lpVtbl->QueryInterface(d3d9, dxvk_bridge::InteropDeviceId, reinterpret_cast<void**>(&interop))) || !interop)
            return Fail("no DXVK interop (the effects need DXVK)");
        interop->GetVulkanHandles(&instance_, &physical_, &device_);
        uint32_t queueIndex = 0;
        interop->GetSubmissionQueue(&queue_, &queueIndex, &family_);
        // DXVK's loader: vulkan-1.dll on Windows, winevulkan.dll when DXVK runs under Wine without it
        HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
        if (!loader) loader = GetModuleHandleW(L"winevulkan.dll");
        getInstanceProcAddr_ = loader ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            reinterpret_cast<void*>(GetProcAddress(loader, "vkGetInstanceProcAddr"))) : nullptr;
        if (!instance_ || !device_ || !queue_ || !getInstanceProcAddr_) {
            interop->Release();
            return Fail("no Vulkan handles");
        }
        if (const char* missing = functions_.Load(getInstanceProcAddr_, instance_, device_)) {
            interop->Release();
            return Fail(std::string("missing ") + missing);
        }
        const auto deviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(getInstanceProcAddr_(instance_, "vkGetDeviceProcAddr"));
#define FX_LOAD(name) name##_ = reinterpret_cast<PFN_##name>(deviceProc(device_, #name)); if (!name##_) { interop->Release(); return Fail("missing " #name); }
        FX_LOAD(vkCreateCommandPool) FX_LOAD(vkAllocateCommandBuffers) FX_LOAD(vkBeginCommandBuffer) FX_LOAD(vkEndCommandBuffer)
        FX_LOAD(vkResetCommandBuffer) FX_LOAD(vkQueueSubmit) FX_LOAD(vkCreateFence) FX_LOAD(vkWaitForFences) FX_LOAD(vkResetFences)
#undef FX_LOAD
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = family_;
        if (vkCreateCommandPool_(device_, &poolInfo, nullptr, &pool_) != VK_SUCCESS) {
            interop->Release();
            return Fail("create command pool");
        }
        for (auto& slot : slots_) {
            VkCommandBufferAllocateInfo allocate{};
            allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            allocate.commandPool = pool_;
            allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocate.commandBufferCount = 1;
            VkFenceCreateInfo fenceInfo{};
            fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            if (vkAllocateCommandBuffers_(device_, &allocate, &slot.cmd) != VK_SUCCESS ||
                vkCreateFence_(device_, &fenceInfo, nullptr, &slot.fence) != VK_SUCCESS) {
                interop->Release();
                return Fail("create command buffers");
            }
        }
        interop_ = interop;
        return true;
    }

    State Current() const { return state_.load(std::memory_order_acquire); }
    size_t Passes() const { return passes_.load(std::memory_order_relaxed); }

    // Compiles and creates everything on a worker thread; the previous runtime is waited for and destroyed first
    void StartLoad(const fx_runtime::Settings& settings, uint32_t width, uint32_t height, VkFormat colorFormat)
    {
        if (!interop_ || Current() == State::loading) return;
        WaitIdle();
        if (worker_.joinable()) worker_.join();
        runtime_.reset();
        state_.store(State::loading, std::memory_order_release);
        worker_ = std::thread([this, settings, width, height, colorFormat] {
            auto runtime = std::make_unique<fx_runtime::Runtime>();
            const bool loaded = runtime->Load(functions_, physical_, device_, width, height, colorFormat, VK_FORMAT_R32_SFLOAT,
                settings, [this](const std::string& line) { Queue(line); });
            passes_.store(loaded ? runtime->PassCount() : 0, std::memory_order_relaxed);
            if (loaded) runtime_ = std::move(runtime);
            state_.store(loaded ? State::ready : State::failed, std::memory_order_release);
        });
    }

    // Stops the effects: the GPU work is waited for, the runtime destroyed
    void Unload()
    {
        if (worker_.joinable()) worker_.join();
        WaitIdle();
        runtime_.reset();
        passes_.store(0, std::memory_order_relaxed);
        state_.store(State::off, std::memory_order_release);
    }

    // The worker's log lines, for the render thread to write
    std::vector<std::string> TakeLog()
    {
        std::lock_guard<std::mutex> lock(logMutex_);
        return std::exchange(log_, {});
    }

    uint32_t Width() const { return runtime_ ? runtime_->Width() : 0; }
    uint32_t Height() const { return runtime_ ? runtime_->Height() : 0; }

    // Runs the effects on scene with depth (an R32F texture in the effects' encoding). No D3D9 call may come between
    // the flush inside and the submission.
    template <typename Surface, typename Texture>
    bool Run(Surface* scene, Texture* depth, float frameTimeMs)
    {
        if (Current() != State::ready || !runtime_) return false;
        if (worker_.joinable()) worker_.join();
        interop_->FlushRenderingCommands();
        dxvk_bridge::GameImage color, depthImage;
        if (!dxvk_bridge::GetGameImage(scene, color) || !dxvk_bridge::GetGameImage(depth, depthImage)) return Fail("game image lookup");
        if (color.info.extent.width != runtime_->Width() || color.info.extent.height != runtime_->Height() ||
            depthImage.info.format != VK_FORMAT_R32_SFLOAT)
            return Fail("game image size or format");
        Slot& slot = slots_[next_];
        next_ = (next_ + 1) % 3;
        if (slot.submitted) {
            vkWaitForFences_(device_, 1, &slot.fence, VK_TRUE, UINT64_MAX);
            vkResetFences_(device_, 1, &slot.fence);
            slot.submitted = false;
        }
        vkResetCommandBuffer_(slot.cmd, 0);
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer_(slot.cmd, &begin);
        runtime_->Record(slot.cmd, {{color.image, color.layout}, {depthImage.image, depthImage.layout}, frameTimeMs});
        vkEndCommandBuffer_(slot.cmd);
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &slot.cmd;
        interop_->LockSubmissionQueue();
        const VkResult result = vkQueueSubmit_(queue_, 1, &submit, slot.fence);
        interop_->ReleaseSubmissionQueue();
        if (result != VK_SUCCESS) return Fail("queue submit " + std::to_string(int(result)));
        slot.submitted = true;
        return true;
    }

private:
    struct Slot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool submitted = false;
    };

    bool Fail(std::string what)
    {
        failure = std::move(what);
        return false;
    }

    void Queue(const std::string& line)
    {
        std::lock_guard<std::mutex> lock(logMutex_);
        log_.push_back(line);
    }

    void WaitIdle()
    {
        for (auto& slot : slots_) {
            if (!slot.submitted) continue;
            vkWaitForFences_(device_, 1, &slot.fence, VK_TRUE, UINT64_MAX);
            vkResetFences_(device_, 1, &slot.fence);
            slot.submitted = false;
        }
    }

    dxvk_bridge::InteropDevice* interop_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t family_ = 0;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr_ = nullptr;
    fx_runtime::Functions functions_{};
    PFN_vkCreateCommandPool vkCreateCommandPool_ = nullptr;
    PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers_ = nullptr;
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer_ = nullptr;
    PFN_vkEndCommandBuffer vkEndCommandBuffer_ = nullptr;
    PFN_vkResetCommandBuffer vkResetCommandBuffer_ = nullptr;
    PFN_vkQueueSubmit vkQueueSubmit_ = nullptr;
    PFN_vkCreateFence vkCreateFence_ = nullptr;
    PFN_vkWaitForFences vkWaitForFences_ = nullptr;
    PFN_vkResetFences vkResetFences_ = nullptr;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    Slot slots_[3]{};
    unsigned next_ = 0;
    std::unique_ptr<fx_runtime::Runtime> runtime_;
    std::thread worker_;
    std::atomic<State> state_{State::off};
    std::atomic<size_t> passes_{0};
    std::mutex logMutex_;
    std::vector<std::string> log_;
};

} // namespace fx_effects
