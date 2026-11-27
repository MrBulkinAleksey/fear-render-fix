#pragma once

// A small runtime for ReShade FX effects over Vulkan: the user's .fx files are compiled at run time with ReShade's own
// compiler (external/reshadefx) to SPIR-V and run inside the game's frame, on the game's own Vulkan device and queue
// (DXVK's, see fx_effects.hpp), before the HUD. It follows ReShade's runtime (source/runtime.cpp) where effects depend
// on it: textures shared between effects by name, COLOR as a copy of the back buffer taken before a technique and after
// every pass that drew into it, DEPTH as a sampled depth texture, render target passes with blend states, compute passes
// with storage textures, mipmaps regenerated after a pass that wrote a texture with several levels, uniforms with the
// special sources effects use (frame count, frame time, timer, random, date), and settings turned into specialization
// constants as ReShade's performance mode does. Stencil passes are not supported (no effect we run uses them).
//
// The runtime does not depend on Direct3D: Load compiles and creates everything (any thread), Record writes a frame's
// passes into a command buffer the caller submits. All of its images stay in VK_IMAGE_LAYOUT_GENERAL; passes are
// separated by full memory barriers.

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

// Third-party headers are not held to this plugin's warning level
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#endif
#include "effect_codegen.hpp"
#include "effect_parser.hpp"
#include "effect_preprocessor.hpp"
#include "stb_image.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fx_runtime {

// UTF-8 text to a path and back, without C++20's deprecated u8path and char8_t strings
inline std::filesystem::path Utf8Path(const std::string& text)
{
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

inline std::string Utf8(const std::filesystem::path& path)
{
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

#define FX_VK_DEVICE_FUNCTIONS(X) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) \
    X(vkBindBufferMemory) X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkCreateSampler) X(vkDestroySampler) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkDestroyPipeline) \
    X(vkCmdPipelineBarrier) X(vkCmdCopyImage) X(vkCmdCopyBufferToImage) X(vkCmdBlitImage) X(vkCmdClearColorImage) \
    X(vkCmdUpdateBuffer) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdDispatch) X(vkCmdDraw) \
    X(vkCmdSetViewport) X(vkCmdSetScissor)

// The Vulkan functions the runtime calls, loaded from the device
struct Functions {
#define FX_VK_MEMBER(name) PFN_##name name = nullptr;
    FX_VK_DEVICE_FUNCTIONS(FX_VK_MEMBER)
#undef FX_VK_MEMBER
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties vkGetPhysicalDeviceFormatProperties = nullptr;
    PFN_vkCmdBeginRendering vkCmdBeginRendering = nullptr;
    PFN_vkCmdEndRendering vkCmdEndRendering = nullptr;

    // nullptr when everything loaded, otherwise the first missing function's name
    const char* Load(PFN_vkGetInstanceProcAddr getInstanceProcAddr, VkInstance instance, VkDevice device)
    {
        const auto getDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(getInstanceProcAddr(instance, "vkGetDeviceProcAddr"));
        if (!getDeviceProcAddr) return "vkGetDeviceProcAddr";
#define FX_VK_LOAD(name) \
        name = reinterpret_cast<PFN_##name>(getDeviceProcAddr(device, #name)); \
        if (!name) return #name;
        FX_VK_DEVICE_FUNCTIONS(FX_VK_LOAD)
#undef FX_VK_LOAD
        vkGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            getInstanceProcAddr(instance, "vkGetPhysicalDeviceMemoryProperties"));
        vkGetPhysicalDeviceFormatProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(
            getInstanceProcAddr(instance, "vkGetPhysicalDeviceFormatProperties"));
        if (!vkGetPhysicalDeviceMemoryProperties || !vkGetPhysicalDeviceFormatProperties) return "vkGetPhysicalDeviceMemoryProperties";
        // Dynamic rendering: core in Vulkan 1.3, which DXVK requires, or the extension's names
        vkCmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(getDeviceProcAddr(device, "vkCmdBeginRendering"));
        vkCmdEndRendering = reinterpret_cast<PFN_vkCmdEndRendering>(getDeviceProcAddr(device, "vkCmdEndRendering"));
        if (!vkCmdBeginRendering || !vkCmdEndRendering) {
            vkCmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(getDeviceProcAddr(device, "vkCmdBeginRenderingKHR"));
            vkCmdEndRendering = reinterpret_cast<PFN_vkCmdEndRendering>(getDeviceProcAddr(device, "vkCmdEndRenderingKHR"));
        }
        if (!vkCmdBeginRendering || !vkCmdEndRendering) return "vkCmdBeginRendering";
        return nullptr;
    }
};
#undef FX_VK_DEVICE_FUNCTIONS

struct Settings {
    std::filesystem::path shaderDirectory;              // the .fx files and their includes
    std::filesystem::path textureDirectory;             // images named by 'source' annotations
    std::vector<std::string> effects;                   // file names in shaderDirectory, run in this order
    std::vector<std::pair<std::string, std::string>> definitions; // preprocessor definitions before the effect's own
    std::map<std::string, std::string> values;          // settings by uniform name: "0.5", "1, 0, 0" or "true"
};

// An image of the frame, owned by the caller, in the given layout before and after Record
struct FrameImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct Frame {
    FrameImage color;   // read before the effects, written with their result
    FrameImage depth;   // single channel float: ReShade's DEPTH, as the effects' RESHADE_DEPTH_* definitions describe it
    float frameTimeMs = 16.6f;
};

class Runtime {
public:
    using LogFunction = std::function<void(const std::string&)>;

    // Width and height of the frame, its colour and depth image formats (the colour one must allow an sRGB view of the same
    // size class when an effect writes or reads COLOR with sRGB conversion).
    bool Load(const Functions& vk, VkPhysicalDevice physicalDevice, VkDevice device, uint32_t width, uint32_t height,
        VkFormat colorFormat, VkFormat depthFormat, const Settings& settings, const LogFunction& log)
    {
        Destroy();
        vk_ = vk;
        physical_ = physicalDevice;
        device_ = device;
        width_ = width;
        height_ = height;
        colorFormat_ = colorFormat;
        depthFormat_ = depthFormat;
        log_ = log;
        vk_.vkGetPhysicalDeviceMemoryProperties(physical_, &memory_);
        start_ = std::chrono::steady_clock::now();
        if (!CreateSpecialTextures()) return Fail("special textures");
        for (const auto& name : settings.effects) {
            auto effect = std::make_unique<Effect>();
            effect->file = name;
            if (!Compile(*effect, settings)) return Fail(("compile " + name).c_str());
            effects_.push_back(std::move(effect));
        }
        for (auto& effect : effects_)
            if (!CreateEffect(*effect, settings)) return Fail(("create " + effect->file).c_str());
        loaded_ = true;
        return true;
    }

    bool Loaded() const { return loaded_; }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    size_t PassCount() const
    {
        size_t count = 0;
        for (const auto& effect : effects_)
            for (const auto& technique : effect->techniques) count += technique.passes.size();
        return count;
    }

    // The frame's passes. The caller's images are copied in and the result copied back to frame.color.
    void Record(VkCommandBuffer cmd, const Frame& frame)
    {
        if (!loaded_) return;
        if (!initialized_) Initialize(cmd);

        const auto& in = frame;
        // The game's images into the back buffer and the depth texture
        VkImageMemoryBarrier toCopy[2] = {
            ImageBarrier(in.color.image, in.color.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
            ImageBarrier(in.depth.image, in.depth.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
        };
        const uint32_t inputs = in.depth.image ? 2 : 1;
        vk_.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, inputs, toCopy);
        CopyImage(cmd, in.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, backBuffer_.image, VK_IMAGE_LAYOUT_GENERAL);
        if (in.depth.image) CopyImage(cmd, in.depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, depth_.image, VK_IMAGE_LAYOUT_GENERAL);
        VkImageMemoryBarrier back[2] = {
            ImageBarrier(in.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
            ImageBarrier(in.depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, in.depth.layout),
        };
        vk_.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, inputs, back);

        // Without a depth image (another size than the output) everything reads as the far plane
        if (!in.depth.image) {
            VkClearColorValue farPlane{};  // ('far' is a macro of windows.h)
            farPlane.float32[0] = 1.0f;
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk_.vkCmdClearColorImage(cmd, depth_.image, VK_IMAGE_LAYOUT_GENERAL, &farPlane, 1, &range);
        }

        // Uniforms of this frame
        ++frameCount_;
        for (auto& effect : effects_) {
            UpdateUniforms(*effect, frame.frameTimeMs);
            vk_.vkCmdUpdateBuffer(cmd, effect->uniformBuffer, 0, effect->uniformData.size(), effect->uniformData.data());
        }
        Barrier(cmd);

        for (auto& effect : effects_) {
            for (auto& technique : effect->techniques) {
                if (!technique.enabled) continue;
                bool copyBackBuffer = true;
                for (auto& pass : technique.passes) {
                    if (copyBackBuffer) {
                        CopyImage(cmd, backBuffer_.image, VK_IMAGE_LAYOUT_GENERAL, color_.image, VK_IMAGE_LAYOUT_GENERAL);
                        Barrier(cmd);
                    }
                    RunPass(cmd, *effect, pass);
                    copyBackBuffer = pass.backBuffer;
                    Barrier(cmd);
                    for (Texture* texture : pass.mipmaps) {
                        GenerateMipmaps(cmd, *texture);
                        Barrier(cmd);
                    }
                }
            }
        }

        // The result back into the game's image, in the layout it had
        CopyImage(cmd, backBuffer_.image, VK_IMAGE_LAYOUT_GENERAL, in.color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkImageMemoryBarrier done = ImageBarrier(in.color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, in.color.layout);
        vk_.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, 1, &done);
    }

    // The device must be idle (or the runtime's command buffers finished)
    void Destroy()
    {
        if (!device_) return;
        for (auto& effect : effects_) DestroyEffect(*effect);
        effects_.clear();
        for (auto& entry : textures_) DestroyTexture(*entry.second);
        textures_.clear();
        for (Texture* special : {&backBuffer_, &color_, &depth_, &empty_}) DestroyTexture(*special);
        for (auto& entry : samplers_) vk_.vkDestroySampler(device_, entry.second, nullptr);
        samplers_.clear();
        loaded_ = initialized_ = false;
        device_ = VK_NULL_HANDLE;
    }

    ~Runtime() { Destroy(); }

private:
    struct Texture {
        std::string name;
        reshadefx::texture info{};
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED, srgbFormat = VK_FORMAT_UNDEFINED;
        uint32_t width = 1, height = 1, depth = 1, levels = 1;
        bool oneDimensional = false;          // texture1D / sampler1D / storage1D
        VkImageView sampled[2]{};             // all levels: as stored, through sRGB conversion
        VkImageView target[2]{};              // level 0, for rendering
        std::vector<VkImageView> storage;     // one per level
        VkBuffer staging = VK_NULL_HANDLE;    // the 'source' image to upload once
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        VkExtent3D stagingExtent{};
    };

    struct Pass {
        reshadefx::pass info;
        VkPipeline pipeline = VK_NULL_HANDLE;
        bool compute = false;
        bool backBuffer = false;               // draws into the back buffer
        VkDescriptorSet samplerSet = VK_NULL_HANDLE, storageSet = VK_NULL_HANDLE;
        std::vector<Texture*> targets;
        std::vector<Texture*> mipmaps;
        uint32_t viewportWidth = 0, viewportHeight = 0;
    };

    struct Technique {
        std::string name;
        bool enabled = true;
        std::vector<Pass> passes;
    };

    enum class Special { none, frameTime, frameCount, timer, random, pingPong, date, unknown };

    struct Effect {
        std::string file;
        reshadefx::effect_module module;
        std::unordered_map<std::string, std::string> code;   // SPIR-V of each entry point
        std::vector<uint8_t> uniformData;
        std::vector<std::pair<const reshadefx::uniform*, Special>> uniforms;
        std::vector<uint32_t> specData;
        VkBuffer uniformBuffer = VK_NULL_HANDLE;
        VkDeviceMemory uniformMemory = VK_NULL_HANDLE;
        VkDescriptorSetLayout setLayouts[3]{};
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet uniformSet = VK_NULL_HANDLE;
        uint32_t samplerSlots = 0, storageSlots = 0;
        std::vector<Technique> techniques;
    };

    bool Fail(const char* what)
    {
        Log(std::string("error: ") + what);
        return false;
    }

    void Log(const std::string& text) const
    {
        if (log_) log_(text);
    }

    bool Check(VkResult result, const char* what) const
    {
        if (result == VK_SUCCESS) return true;
        Log(std::string("error: ") + what + " VkResult " + std::to_string(int(result)));
        return false;
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Compilation

    bool Compile(Effect& effect, const Settings& settings)
    {
        reshadefx::preprocessor pp;
        // Settings first: add_macro_definition keeps the first definition of a name
        for (const auto& definition : settings.definitions)
            if (!definition.first.empty()) pp.add_macro_definition(definition.first, definition.second.empty() ? "1" : definition.second);
        pp.add_macro_definition("__RESHADE__", "60400");
        pp.add_macro_definition("__RESHADE_PERMUTATION__", "0");
        pp.add_macro_definition("__RESHADE_PERFORMANCE_MODE__", "1");
        pp.add_macro_definition("__VENDOR__", "0");
        pp.add_macro_definition("__DEVICE__", "0");
        pp.add_macro_definition("__RENDERER__", "135168"); // Vulkan 1.3
        pp.add_macro_definition("__APPLICATION__", "0");
        pp.add_macro_definition("BUFFER_WIDTH", std::to_string(width_));
        pp.add_macro_definition("BUFFER_HEIGHT", std::to_string(height_));
        pp.add_macro_definition("BUFFER_RCP_WIDTH", "(1.0 / BUFFER_WIDTH)");
        pp.add_macro_definition("BUFFER_RCP_HEIGHT", "(1.0 / BUFFER_HEIGHT)");
        pp.add_macro_definition("BUFFER_COLOR_SPACE", "1");
        pp.add_macro_definition("BUFFER_COLOR_FORMAT", colorFormat_ == VK_FORMAT_B8G8R8A8_UNORM ? "87" : "28");
        pp.add_macro_definition("BUFFER_COLOR_BIT_DEPTH", "8");
        pp.add_include_path(settings.shaderDirectory);
        pp.append_string(
            "#define tex2Doffset(s, coords, offset) tex2D(s, coords, offset)\n"
            "#define tex2Dlodoffset(s, coords, offset) tex2Dlod(s, coords, offset)\n"
            "#define tex2Dgather(s, t, c) tex2Dgather##c(s, t)\n"
            "#define tex2Dgatheroffset(s, t, o, c) tex2Dgather##c(s, t, o)\n"
            "#define tex2Dgather0 tex2DgatherR\n"
            "#define tex2Dgather1 tex2DgatherG\n"
            "#define tex2Dgather2 tex2DgatherB\n"
            "#define tex2Dgather3 tex2DgatherA\n");
        const bool preprocessed = pp.append_file(settings.shaderDirectory / Utf8Path(effect.file));
        if (!pp.errors().empty()) Log(effect.file + ": " + pp.errors());
        if (!preprocessed) return false;

        std::unique_ptr<reshadefx::codegen> codegen(reshadefx::create_codegen_spirv(true, false, true, false, false));
        reshadefx::parser parser;
        const bool parsed = parser.parse(pp.output(), codegen.get());
        if (!parser.errors().empty()) Log(effect.file + ": " + parser.errors());
        if (!parsed) return false;
        effect.module = codegen->module();
        for (const auto& entry : effect.module.entry_points) {
            std::string binary, assembly, errors;
            if (!codegen->assemble_code_for_entry_point(entry.first, binary, assembly, errors)) {
                Log(effect.file + ": " + entry.first + ": " + errors);
                return false;
            }
            effect.code.emplace(entry.first, std::move(binary));
        }
        // Each setting (vectors come as one constant per component) with its default, for [Effects.Values]
        for (size_t i = 0; i < effect.module.spec_constants.size();) {
            const auto& first = effect.module.spec_constants[i];
            std::string line = effect.file + ": setting " + first.name + " =";
            size_t j = i;
            for (; j < effect.module.spec_constants.size() && effect.module.spec_constants[j].name == first.name; ++j) {
                const auto& c = effect.module.spec_constants[j];
                char value[32];
                if (c.type.is_floating_point()) std::snprintf(value, sizeof(value), "%g", double(c.initializer_value.as_float[0]));
                else if (c.type.is_boolean()) std::snprintf(value, sizeof(value), "%s", c.initializer_value.as_uint[0] ? "true" : "false");
                else if (c.type.is_signed()) std::snprintf(value, sizeof(value), "%d", int(c.initializer_value.as_int[0]));
                else std::snprintf(value, sizeof(value), "%u", unsigned(c.initializer_value.as_uint[0]));
                line += (j == i ? " " : ", ") + std::string(value);
            }
            Log(line);
            i = j;
        }
        size_t passes = 0;
        for (const auto& technique : effect.module.techniques) passes += technique.passes.size();
        Log(effect.file + ": compiled, " + std::to_string(effect.module.techniques.size()) + " techniques, " +
            std::to_string(passes) + " passes, " + std::to_string(effect.module.entry_points.size()) + " entry points, " +
            std::to_string(effect.module.spec_constants.size()) + " settings");
        return true;
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Resources

    uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags wanted) const
    {
        for (uint32_t i = 0; i < memory_.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
        return UINT32_MAX;
    }

    static VkFormat ToVkFormat(reshadefx::texture_format format, VkFormat* srgb)
    {
        using F = reshadefx::texture_format;
        *srgb = VK_FORMAT_UNDEFINED;
        switch (format) {
        case F::r8: return VK_FORMAT_R8_UNORM;
        case F::r16f: return VK_FORMAT_R16_SFLOAT;
        case F::r16: return VK_FORMAT_R16_UNORM;
        case F::r32f: return VK_FORMAT_R32_SFLOAT;
        case F::r32u: return VK_FORMAT_R32_UINT;
        case F::r32i: return VK_FORMAT_R32_SINT;
        case F::rg8: return VK_FORMAT_R8G8_UNORM;
        case F::rg16f: return VK_FORMAT_R16G16_SFLOAT;
        case F::rg16: return VK_FORMAT_R16G16_UNORM;
        case F::rg32f: return VK_FORMAT_R32G32_SFLOAT;
        case F::rgba8: *srgb = VK_FORMAT_R8G8B8A8_SRGB; return VK_FORMAT_R8G8B8A8_UNORM;
        case F::rgba16f: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case F::rgba16: return VK_FORMAT_R16G16B16A16_UNORM;
        case F::rgba32f: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case F::rgba32u: return VK_FORMAT_R32G32B32A32_UINT;
        case F::rgba32i: return VK_FORMAT_R32G32B32A32_SINT;
        case F::rgb10a2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case F::rg11b10f: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        default: return VK_FORMAT_UNDEFINED;
        }
    }

    VkImageView CreateView(const Texture& texture, VkFormat format, uint32_t level, uint32_t levels, VkImageUsageFlags usage)
    {
        VkImageViewUsageCreateInfo usageInfo{};
        usageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
        usageInfo.usage = usage;
        VkImageViewCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        info.pNext = &usageInfo;
        info.image = texture.image;
        info.viewType = texture.oneDimensional ? VK_IMAGE_VIEW_TYPE_1D : texture.depth > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
        info.format = format;
        info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, levels, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        return Check(vk_.vkCreateImageView(device_, &info, nullptr, &view), "create image view") ? view : VK_NULL_HANDLE;
    }

    // An image with views for sampling (all levels), rendering (level 0) and storage (each level)
    bool CreateImage(Texture& texture, bool renderTarget, bool storage)
    {
        const bool mutableFormat = texture.srgbFormat != VK_FORMAT_UNDEFINED;
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.flags = mutableFormat ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0;
        info.imageType = texture.oneDimensional ? VK_IMAGE_TYPE_1D : texture.depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        info.format = texture.format;
        info.extent = {texture.width, texture.height, texture.depth};
        info.mipLevels = texture.levels;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
            (renderTarget ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0) | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!Check(vk_.vkCreateImage(device_, &info, nullptr, &texture.image), ("create image " + texture.name).c_str())) return false;
        VkMemoryRequirements requirements{};
        vk_.vkGetImageMemoryRequirements(device_, texture.image, &requirements);
        VkMemoryAllocateInfo allocate{};
        allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (allocate.memoryTypeIndex == UINT32_MAX) return Fail("no device memory type");
        if (!Check(vk_.vkAllocateMemory(device_, &allocate, nullptr, &texture.memory), "allocate image memory") ||
            !Check(vk_.vkBindImageMemory(device_, texture.image, texture.memory, 0), "bind image memory")) return false;

        const VkImageUsageFlags readOnly = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        const VkImageUsageFlags targetUsage = renderTarget ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0;
        texture.sampled[0] = CreateView(texture, texture.format, 0, texture.levels, readOnly | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0));
        texture.sampled[1] = mutableFormat ? CreateView(texture, texture.srgbFormat, 0, texture.levels, readOnly) : texture.sampled[0];
        if (!texture.sampled[0] || !texture.sampled[1]) return false;
        if (renderTarget) {
            texture.target[0] = CreateView(texture, texture.format, 0, 1, targetUsage | readOnly);
            texture.target[1] = mutableFormat ? CreateView(texture, texture.srgbFormat, 0, 1, targetUsage | readOnly) : texture.target[0];
            if (!texture.target[0] || !texture.target[1]) return false;
        }
        if (storage) {
            for (uint32_t level = 0; level < texture.levels; ++level) {
                texture.storage.push_back(CreateView(texture, texture.format, level, 1, VK_IMAGE_USAGE_STORAGE_BIT));
                if (!texture.storage.back()) return false;
            }
        }
        return true;
    }

    void DestroyTexture(Texture& texture)
    {
        if (!device_) return;
        for (int i = 0; i < 2; ++i) {
            if (texture.sampled[i] && (i == 0 || texture.sampled[1] != texture.sampled[0]))
                vk_.vkDestroyImageView(device_, texture.sampled[i], nullptr);
            if (texture.target[i] && (i == 0 || texture.target[1] != texture.target[0]))
                vk_.vkDestroyImageView(device_, texture.target[i], nullptr);
        }
        for (VkImageView view : texture.storage) if (view) vk_.vkDestroyImageView(device_, view, nullptr);
        if (texture.image) vk_.vkDestroyImage(device_, texture.image, nullptr);
        if (texture.memory) vk_.vkFreeMemory(device_, texture.memory, nullptr);
        if (texture.staging) vk_.vkDestroyBuffer(device_, texture.staging, nullptr);
        if (texture.stagingMemory) vk_.vkFreeMemory(device_, texture.stagingMemory, nullptr);
        texture = Texture{};
    }

    static VkFormat SrgbOf(VkFormat format)
    {
        switch (format) {
        case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
        case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
        default: return VK_FORMAT_UNDEFINED;
        }
    }

    // The back buffer the effects draw into, COLOR (its copy) and DEPTH, plus a black texture for unknown semantics
    bool CreateSpecialTextures()
    {
        const auto make = [&](Texture& texture, const char* name, VkFormat format, uint32_t width, uint32_t height, bool target) {
            texture.name = name;
            texture.format = format;
            texture.srgbFormat = SrgbOf(format);
            texture.width = width;
            texture.height = height;
            return CreateImage(texture, target, false);
        };
        return make(backBuffer_, "back buffer", colorFormat_, width_, height_, true) &&
            make(color_, "COLOR", colorFormat_, width_, height_, false) &&
            make(depth_, "DEPTH", depthFormat_, width_, height_, false) &&
            make(empty_, "empty", VK_FORMAT_R8G8B8A8_UNORM, 1, 1, false);
    }

    // A texture of the effect: shared with an earlier effect's of the same name, or new
    Texture* EffectTexture(const reshadefx::texture& info, const Settings& settings)
    {
        if (const auto found = textures_.find(info.unique_name); found != textures_.end()) {
            Texture& existing = *found->second;
            if (existing.info.width != info.width || existing.info.height != info.height || existing.info.format != info.format ||
                existing.info.levels != info.levels || existing.info.depth != info.depth) {
                Log("error: texture " + info.unique_name + " declared differently by two effects");
                return nullptr;
            }
            return &existing;
        }
        auto texture = std::make_unique<Texture>();
        texture->name = info.unique_name;
        texture->info = info;
        texture->format = ToVkFormat(info.format, &texture->srgbFormat);
        if (texture->format == VK_FORMAT_UNDEFINED) {
            Log("error: texture " + info.unique_name + " has an unsupported format " + std::to_string(int(info.format)));
            return nullptr;
        }
        // Storage access on an sRGB-capable format: the sRGB views leave the storage usage out
        texture->oneDimensional = info.type == reshadefx::texture_type::texture_1d;
        texture->width = std::max(info.width, 1u);
        texture->height = texture->oneDimensional ? 1u : std::max(info.height, 1u);
        texture->depth = texture->oneDimensional ? 1u : std::max<uint32_t>(info.depth, 1u);
        texture->levels = std::max<uint32_t>(info.levels, 1u);
        if (!CreateImage(*texture, info.render_target, info.storage_access)) return nullptr;
        for (const auto& annotation : info.annotations)
            if (annotation.name == "source") LoadSource(*texture, settings.textureDirectory / Utf8Path(annotation.value.string_data));
        Texture* result = texture.get();
        textures_.emplace(info.unique_name, std::move(texture));
        return result;
    }

    // A 'source' image into a staging buffer; Initialize copies it into the texture
    void LoadSource(Texture& texture, const std::filesystem::path& path)
    {
        int channels = 0;
        switch (texture.format) {
        case VK_FORMAT_R8_UNORM: channels = 1; break;
        case VK_FORMAT_R8G8_UNORM: channels = 2; break;
        case VK_FORMAT_R8G8B8A8_UNORM: channels = 4; break;
        default:
            Log("error: texture " + texture.name + ": images load only into r8, rg8 and rgba8 textures");
            return;
        }
        std::FILE* file = nullptr;
#ifdef _WIN32
        file = _wfopen(path.wstring().c_str(), L"rb");
#else
        file = std::fopen(path.string().c_str(), "rb");
#endif
        if (!file) {
            Log("error: texture " + texture.name + ": cannot open " + Utf8(path));
            return;
        }
        int width = 0, height = 0, present = 0;
        stbi_uc* pixels = stbi_load_from_file(file, &width, &height, &present, channels);
        std::fclose(file);
        if (!pixels) {
            Log("error: texture " + texture.name + ": cannot decode " + Utf8(path));
            return;
        }
        if (uint32_t(width) != texture.width || uint32_t(height) != texture.height * texture.depth) {
            Log("error: texture " + texture.name + ": " + Utf8(path) + " is " + std::to_string(width) + "x" +
                std::to_string(height) + ", the texture " + std::to_string(texture.width) + "x" + std::to_string(texture.height));
            stbi_image_free(pixels);
            return;
        }
        const VkDeviceSize size = VkDeviceSize(width) * height * channels;
        void* mapped = nullptr;
        if (CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, texture.staging, texture.stagingMemory) &&
            Check(vk_.vkMapMemory(device_, texture.stagingMemory, 0, size, 0, &mapped), "map staging")) {
            std::memcpy(mapped, pixels, size_t(size));
            vk_.vkUnmapMemory(device_, texture.stagingMemory);
            texture.stagingExtent = {texture.width, texture.height, texture.depth};
        }
        stbi_image_free(pixels);
    }

    bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, VkBuffer& buffer,
        VkDeviceMemory& memory)
    {
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = size;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (!Check(vk_.vkCreateBuffer(device_, &info, nullptr, &buffer), "create buffer")) return false;
        VkMemoryRequirements requirements{};
        vk_.vkGetBufferMemoryRequirements(device_, buffer, &requirements);
        VkMemoryAllocateInfo allocate{};
        allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = MemoryType(requirements.memoryTypeBits, properties);
        if (allocate.memoryTypeIndex == UINT32_MAX) return Fail("no buffer memory type");
        return Check(vk_.vkAllocateMemory(device_, &allocate, nullptr, &memory), "allocate buffer memory") &&
            Check(vk_.vkBindBufferMemory(device_, buffer, memory, 0), "bind buffer memory");
    }

    VkSampler Sampler(const reshadefx::sampler& info)
    {
        const uint64_t key = uint64_t(info.filter) | uint64_t(info.address_u) << 8 | uint64_t(info.address_v) << 16 |
            uint64_t(info.address_w) << 24 | uint64_t(std::hash<float>()(info.min_lod) & 0xFFF) << 32 |
            uint64_t(std::hash<float>()(info.max_lod) & 0xFFF) << 44 | uint64_t(std::hash<float>()(info.lod_bias) & 0xFF) << 56;
        if (const auto found = samplers_.find(key); found != samplers_.end()) return found->second;
        const auto address = [](reshadefx::texture_address_mode mode) {
            switch (mode) {
            case reshadefx::texture_address_mode::wrap: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
            case reshadefx::texture_address_mode::mirror: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            case reshadefx::texture_address_mode::border: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            }
        };
        const unsigned filter = unsigned(info.filter);
        VkSamplerCreateInfo create{};
        create.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        const bool anisotropic = info.filter == reshadefx::filter_mode::anisotropic;
        create.magFilter = (filter & 0x4) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        create.minFilter = (filter & 0x10) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        create.mipmapMode = (filter & 0x1) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        create.addressModeU = address(info.address_u);
        create.addressModeV = address(info.address_v);
        create.addressModeW = address(info.address_w);
        create.mipLodBias = info.lod_bias;
        create.anisotropyEnable = anisotropic ? VK_TRUE : VK_FALSE;
        create.maxAnisotropy = anisotropic ? 16.0f : 1.0f;
        create.minLod = std::max(info.min_lod, 0.0f);
        create.maxLod = info.max_lod >= FLT_MAX ? VK_LOD_CLAMP_NONE : std::max(info.max_lod, create.minLod);
        create.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        VkSampler sampler = VK_NULL_HANDLE;
        if (!Check(vk_.vkCreateSampler(device_, &create, nullptr, &sampler), "create sampler")) return VK_NULL_HANDLE;
        samplers_.emplace(key, sampler);
        return sampler;
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Effects

    static std::string Annotation(const std::vector<reshadefx::annotation>& annotations, const char* name)
    {
        for (const auto& annotation : annotations)
            if (annotation.name == name) return annotation.value.string_data;
        return {};
    }

    // Settings: the effect's defaults, replaced by Settings::values by uniform name
    void BuildSpecData(Effect& effect, const Settings& settings)
    {
        for (const auto& constant : effect.module.spec_constants) {
            uint32_t bits = constant.initializer_value.as_uint[0];
            if (const auto found = settings.values.find(constant.name); found != settings.values.end()) {
                // Component constant.offset of a comma separated list
                std::string text = found->second;
                for (uint32_t skip = 0; skip < constant.offset; ++skip) {
                    const size_t comma = text.find(',');
                    text = comma == std::string::npos ? std::string() : text.substr(comma + 1);
                }
                text = text.substr(0, text.find(','));
                while (!text.empty() && text.front() == ' ') text.erase(text.begin());
                if (!text.empty()) {
                    if (constant.type.is_boolean()) {
                        bits = (text == "true" || text == "1") ? 1u : 0u;
                    } else if (constant.type.is_floating_point()) {
                        const float value = std::strtof(text.c_str(), nullptr);
                        std::memcpy(&bits, &value, 4);
                    } else if (constant.type.is_signed()) {
                        const int32_t value = int32_t(std::strtol(text.c_str(), nullptr, 10));
                        std::memcpy(&bits, &value, 4);
                    } else {
                        bits = uint32_t(std::strtoul(text.c_str(), nullptr, 10));
                    }
                }
            }
            effect.specData.push_back(bits);
        }
    }

    bool CreateEffect(Effect& effect, const Settings& settings)
    {
        const auto& module = effect.module;
        for (const auto& texture : module.textures)
            if (texture.semantic.empty() && !EffectTexture(texture, settings)) return false;
        BuildSpecData(effect, settings);

        // Uniforms: initial values, and which come from a special source each frame
        effect.uniformData.assign((std::max(module.total_uniform_size, 16u) + 15) & ~15u, 0);
        for (const auto& uniform : module.uniforms) {
            if (uniform.has_initializer_value && uniform.offset + uniform.size <= effect.uniformData.size())
                std::memcpy(effect.uniformData.data() + uniform.offset, uniform.initializer_value.as_uint,
                    std::min<size_t>(uniform.size, sizeof(uniform.initializer_value.as_uint)));
            const std::string source = Annotation(uniform.annotations, "source");
            Special special = Special::none;
            if (source == "frametime") special = Special::frameTime;
            else if (source == "framecount") special = Special::frameCount;
            else if (source == "timer") special = Special::timer;
            else if (source == "random") special = Special::random;
            else if (source == "pingpong") special = Special::pingPong;
            else if (source == "date") special = Special::date;
            else if (!source.empty()) special = Special::unknown;
            if (special != Special::none) effect.uniforms.emplace_back(&uniform, special);
        }
        if (!CreateBuffer(effect.uniformData.size(), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, effect.uniformBuffer, effect.uniformMemory)) return false;

        // Layout: set 0 the uniforms, set 1 the samplers with their textures, set 2 the storages
        size_t passCount = 0;
        for (const auto& technique : module.techniques) {
            passCount += technique.passes.size();
            for (const auto& pass : technique.passes) {
                for (const auto& binding : pass.sampler_bindings) effect.samplerSlots = std::max(effect.samplerSlots, binding.entry_point_binding + 1);
                for (const auto& binding : pass.texture_bindings) effect.samplerSlots = std::max(effect.samplerSlots, binding.entry_point_binding + 1);
                for (const auto& binding : pass.storage_bindings) effect.storageSlots = std::max(effect.storageSlots, binding.entry_point_binding + 1);
            }
        }
        const auto setLayout = [&](VkDescriptorType type, uint32_t count, VkDescriptorSetLayout& layout) {
            std::vector<VkDescriptorSetLayoutBinding> bindings(count);
            for (uint32_t i = 0; i < count; ++i) {
                bindings[i].binding = i;
                bindings[i].descriptorType = type;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags = VK_SHADER_STAGE_ALL;
            }
            VkDescriptorSetLayoutCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            info.bindingCount = count;
            info.pBindings = bindings.data();
            return Check(vk_.vkCreateDescriptorSetLayout(device_, &info, nullptr, &layout), "create descriptor set layout");
        };
        if (!setLayout(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, effect.setLayouts[0]) ||
            !setLayout(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, effect.samplerSlots, effect.setLayouts[1]) ||
            !setLayout(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, effect.storageSlots, effect.setLayouts[2])) return false;
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 3;
        layoutInfo.pSetLayouts = effect.setLayouts;
        if (!Check(vk_.vkCreatePipelineLayout(device_, &layoutInfo, nullptr, &effect.layout), "create pipeline layout")) return false;

        std::vector<VkDescriptorPoolSize> sizes = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}};
        if (effect.samplerSlots) sizes.push_back({VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, uint32_t(passCount * effect.samplerSlots)});
        if (effect.storageSlots) sizes.push_back({VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, uint32_t(passCount * effect.storageSlots)});
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = uint32_t(1 + 2 * passCount);
        poolInfo.poolSizeCount = uint32_t(sizes.size());
        poolInfo.pPoolSizes = sizes.data();
        if (!Check(vk_.vkCreateDescriptorPool(device_, &poolInfo, nullptr, &effect.pool), "create descriptor pool")) return false;
        effect.uniformSet = AllocateSet(effect, 0);
        if (!effect.uniformSet) return false;
        VkDescriptorBufferInfo bufferInfo{effect.uniformBuffer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = effect.uniformSet;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        write.pBufferInfo = &bufferInfo;
        vk_.vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);

        for (const auto& technique : module.techniques) {
            Technique& created = effect.techniques.emplace_back();
            created.name = technique.name;
            for (const auto& pass : technique.passes)
                if (!CreatePass(effect, pass, created.passes.emplace_back())) return false;
        }
        return true;
    }

    VkDescriptorSet AllocateSet(Effect& effect, int index)
    {
        VkDescriptorSetAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        info.descriptorPool = effect.pool;
        info.descriptorSetCount = 1;
        info.pSetLayouts = &effect.setLayouts[index];
        VkDescriptorSet set = VK_NULL_HANDLE;
        return Check(vk_.vkAllocateDescriptorSets(device_, &info, &set), "allocate descriptor set") ? set : VK_NULL_HANDLE;
    }

    Texture* FindTexture(const std::string& name, const Effect& effect)
    {
        for (const auto& texture : effect.module.textures) {
            if (texture.unique_name != name) continue;
            if (texture.semantic == "COLOR") return &color_;
            if (texture.semantic == "DEPTH") return &depth_;
            if (!texture.semantic.empty()) return &empty_;
            break;
        }
        const auto found = textures_.find(name);
        return found != textures_.end() ? found->second.get() : nullptr;
    }

    VkShaderModule ShaderModule(const Effect& effect, const std::string& entry)
    {
        const auto found = effect.code.find(entry);
        if (found == effect.code.end()) return VK_NULL_HANDLE;
        VkShaderModuleCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        info.codeSize = found->second.size();
        info.pCode = reinterpret_cast<const uint32_t*>(found->second.data());
        VkShaderModule module = VK_NULL_HANDLE;
        return Check(vk_.vkCreateShaderModule(device_, &info, nullptr, &module), "create shader module") ? module : VK_NULL_HANDLE;
    }

    bool CreatePass(Effect& effect, const reshadefx::pass& info, Pass& pass)
    {
        pass.info = info;
        pass.compute = !info.cs_entry_point.empty();
        if (info.stencil_enable) {
            Log("error: " + effect.file + ": stencil passes are not supported");
            return false;
        }

        std::vector<VkSpecializationMapEntry> entries(effect.specData.size());
        for (uint32_t i = 0; i < entries.size(); ++i) entries[i] = {i, i * 4, 4};
        VkSpecializationInfo specialization{};
        specialization.mapEntryCount = uint32_t(entries.size());
        specialization.pMapEntries = entries.data();
        specialization.dataSize = effect.specData.size() * 4;
        specialization.pData = effect.specData.data();

        if (pass.compute) {
            VkShaderModule module = ShaderModule(effect, info.cs_entry_point);
            if (!module) return Fail(("compute shader " + info.cs_entry_point).c_str());
            VkComputePipelineCreateInfo create{};
            create.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            create.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            create.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            create.stage.module = module;
            create.stage.pName = info.cs_entry_point.c_str();
            create.stage.pSpecializationInfo = &specialization;
            create.layout = effect.layout;
            const bool ok = Check(vk_.vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &create, nullptr, &pass.pipeline),
                ("compute pipeline " + info.cs_entry_point).c_str());
            vk_.vkDestroyShaderModule(device_, module, nullptr);
            if (!ok) return false;
        } else {
            VkFormat formats[8]{};
            uint32_t targetCount = 0;
            if (info.render_target_names[0].empty()) {
                pass.backBuffer = true;
                formats[0] = info.srgb_write_enable && backBuffer_.srgbFormat ? backBuffer_.srgbFormat : backBuffer_.format;
                targetCount = 1;
                pass.viewportWidth = width_;
                pass.viewportHeight = height_;
            } else {
                for (; targetCount < 8 && !info.render_target_names[targetCount].empty(); ++targetCount) {
                    Texture* target = FindTexture(info.render_target_names[targetCount], effect);
                    if (!target || !target->target[0]) return Fail(("render target " + info.render_target_names[targetCount]).c_str());
                    pass.targets.push_back(target);
                    formats[targetCount] = info.srgb_write_enable && target->srgbFormat ? target->srgbFormat : target->format;
                    if (info.generate_mipmaps && target->levels > 1 &&
                        std::find(pass.mipmaps.begin(), pass.mipmaps.end(), target) == pass.mipmaps.end())
                        pass.mipmaps.push_back(target);
                }
                pass.viewportWidth = info.viewport_width ? info.viewport_width : pass.targets[0]->width;
                pass.viewportHeight = info.viewport_height ? info.viewport_height : pass.targets[0]->height;
            }

            VkShaderModule vs = ShaderModule(effect, info.vs_entry_point);
            VkShaderModule ps = info.ps_entry_point.empty() ? VK_NULL_HANDLE : ShaderModule(effect, info.ps_entry_point);
            if (!vs || (!info.ps_entry_point.empty() && !ps)) {
                if (vs) vk_.vkDestroyShaderModule(device_, vs, nullptr);
                if (ps) vk_.vkDestroyShaderModule(device_, ps, nullptr);
                return Fail(("graphics shaders " + info.vs_entry_point + " " + info.ps_entry_point).c_str());
            }
            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs;
            stages[0].pName = info.vs_entry_point.c_str();
            stages[0].pSpecializationInfo = &specialization;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = ps;
            stages[1].pName = info.ps_entry_point.c_str();
            stages[1].pSpecializationInfo = &specialization;

            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            VkPipelineInputAssemblyStateCreateInfo assembly{};
            assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
            switch (info.topology) {
            case reshadefx::primitive_topology::point_list: assembly.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
            case reshadefx::primitive_topology::line_list: assembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
            case reshadefx::primitive_topology::line_strip: assembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
            case reshadefx::primitive_topology::triangle_strip: assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
            default: assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
            }
            VkPipelineViewportStateCreateInfo viewport{};
            viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            viewport.viewportCount = 1;
            viewport.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE;
            raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
            raster.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo multisample{};
            multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            const auto factor = [](reshadefx::blend_factor value) {
                using B = reshadefx::blend_factor;
                switch (value) {
                case B::zero: return VK_BLEND_FACTOR_ZERO;
                case B::source_color: return VK_BLEND_FACTOR_SRC_COLOR;
                case B::one_minus_source_color: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
                case B::dest_color: return VK_BLEND_FACTOR_DST_COLOR;
                case B::one_minus_dest_color: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
                case B::source_alpha: return VK_BLEND_FACTOR_SRC_ALPHA;
                case B::one_minus_source_alpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                case B::dest_alpha: return VK_BLEND_FACTOR_DST_ALPHA;
                case B::one_minus_dest_alpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
                default: return VK_BLEND_FACTOR_ONE;
                }
            };
            const auto op = [](reshadefx::blend_op value) {
                using O = reshadefx::blend_op;
                switch (value) {
                case O::subtract: return VK_BLEND_OP_SUBTRACT;
                case O::reverse_subtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
                case O::min: return VK_BLEND_OP_MIN;
                case O::max: return VK_BLEND_OP_MAX;
                default: return VK_BLEND_OP_ADD;
                }
            };
            VkPipelineColorBlendAttachmentState blends[8]{};
            for (uint32_t i = 0; i < targetCount; ++i) {
                blends[i].blendEnable = info.blend_enable[i] ? VK_TRUE : VK_FALSE;
                blends[i].srcColorBlendFactor = factor(info.source_color_blend_factor[i]);
                blends[i].dstColorBlendFactor = factor(info.dest_color_blend_factor[i]);
                blends[i].colorBlendOp = op(info.color_blend_op[i]);
                blends[i].srcAlphaBlendFactor = factor(info.source_alpha_blend_factor[i]);
                blends[i].dstAlphaBlendFactor = factor(info.dest_alpha_blend_factor[i]);
                blends[i].alphaBlendOp = op(info.alpha_blend_op[i]);
                blends[i].colorWriteMask = info.render_target_write_mask[i] & 0xF;
            }
            VkPipelineColorBlendStateCreateInfo blend{};
            blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            blend.attachmentCount = targetCount;
            blend.pAttachments = blends;
            const VkDynamicState dynamics[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dynamic{};
            dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
            dynamic.dynamicStateCount = 2;
            dynamic.pDynamicStates = dynamics;
            VkPipelineRenderingCreateInfo rendering{};
            rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
            rendering.colorAttachmentCount = targetCount;
            rendering.pColorAttachmentFormats = formats;
            VkGraphicsPipelineCreateInfo create{};
            create.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            create.pNext = &rendering;
            create.stageCount = ps ? 2 : 1;
            create.pStages = stages;
            create.pVertexInputState = &vertexInput;
            create.pInputAssemblyState = &assembly;
            create.pViewportState = &viewport;
            create.pRasterizationState = &raster;
            create.pMultisampleState = &multisample;
            create.pColorBlendState = &blend;
            create.pDynamicState = &dynamic;
            create.layout = effect.layout;
            const bool ok = Check(vk_.vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &create, nullptr, &pass.pipeline),
                ("graphics pipeline " + info.ps_entry_point).c_str());
            vk_.vkDestroyShaderModule(device_, vs, nullptr);
            if (ps) vk_.vkDestroyShaderModule(device_, ps, nullptr);
            if (!ok) return false;
        }

        // Descriptors: each sampler with its texture, each storage at its level
        std::vector<VkDescriptorImageInfo> images;
        std::vector<VkWriteDescriptorSet> writes;
        // Pointers into it go into the writes: room for all of them up front
        images.reserve(effect.samplerSlots + info.storage_bindings.size());
        if (effect.samplerSlots) {
            pass.samplerSet = AllocateSet(effect, 1);
            if (!pass.samplerSet) return false;
            // Every slot needs a valid descriptor for this layout: unused ones get the black texture
            for (uint32_t slot = 0; slot < effect.samplerSlots; ++slot) {
                const reshadefx::sampler_binding* binding = nullptr;
                for (const auto& b : info.sampler_bindings) if (b.entry_point_binding == slot) binding = &b;
                VkSampler sampler = VK_NULL_HANDLE;
                VkImageView view = empty_.sampled[0];
                if (binding) {
                    const auto& samplerInfo = effect.module.samplers[binding->index];
                    sampler = Sampler(samplerInfo);
                    Texture* texture = FindTexture(samplerInfo.texture_name, effect);
                    if (!texture) return Fail(("sampler texture " + samplerInfo.texture_name).c_str());
                    bool srgb = false;
                    for (const auto& t : info.texture_bindings) if (t.entry_point_binding == slot) srgb = t.srgb;
                    view = texture->sampled[srgb ? 1 : 0];
                } else {
                    reshadefx::sampler fallback{};
                    sampler = Sampler(fallback);
                }
                if (!sampler) return false;
                images.push_back({sampler, view, VK_IMAGE_LAYOUT_GENERAL});
                VkWriteDescriptorSet& write = writes.emplace_back();
                write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                write.dstSet = pass.samplerSet;
                write.dstBinding = slot;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                write.pImageInfo = &images.back();
            }
        }
        if (effect.storageSlots) {
            pass.storageSet = AllocateSet(effect, 2);
            if (!pass.storageSet) return false;
            for (const auto& binding : info.storage_bindings) {
                const auto& storage = effect.module.storages[binding.index];
                Texture* texture = FindTexture(storage.texture_name, effect);
                if (!texture || storage.level >= texture->storage.size())
                    return Fail(("storage texture " + storage.texture_name).c_str());
                images.push_back({VK_NULL_HANDLE, texture->storage[storage.level], VK_IMAGE_LAYOUT_GENERAL});
                VkWriteDescriptorSet& write = writes.emplace_back();
                write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                write.dstSet = pass.storageSet;
                write.dstBinding = binding.entry_point_binding;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                write.pImageInfo = &images.back();
                if (info.generate_mipmaps && texture->levels > 1 &&
                    std::find(pass.mipmaps.begin(), pass.mipmaps.end(), texture) == pass.mipmaps.end())
                    pass.mipmaps.push_back(texture);
            }
        }
        if (!writes.empty()) vk_.vkUpdateDescriptorSets(device_, uint32_t(writes.size()), writes.data(), 0, nullptr);
        return true;
    }

    void DestroyEffect(Effect& effect)
    {
        for (auto& technique : effect.techniques)
            for (auto& pass : technique.passes)
                if (pass.pipeline) vk_.vkDestroyPipeline(device_, pass.pipeline, nullptr);
        if (effect.pool) vk_.vkDestroyDescriptorPool(device_, effect.pool, nullptr);
        if (effect.layout) vk_.vkDestroyPipelineLayout(device_, effect.layout, nullptr);
        for (auto layout : effect.setLayouts) if (layout) vk_.vkDestroyDescriptorSetLayout(device_, layout, nullptr);
        if (effect.uniformBuffer) vk_.vkDestroyBuffer(device_, effect.uniformBuffer, nullptr);
        if (effect.uniformMemory) vk_.vkFreeMemory(device_, effect.uniformMemory, nullptr);
    }

    void UpdateUniforms(Effect& effect, float frameTimeMs)
    {
        const float timer = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start_).count();
        for (const auto& [uniform, special] : effect.uniforms) {
            uint8_t* data = effect.uniformData.data() + uniform->offset;
            const size_t room = std::min<size_t>(uniform->size, effect.uniformData.size() - uniform->offset);
            switch (special) {
            case Special::frameTime: Store(data, room, frameTimeMs, uniform->type); break;
            case Special::frameCount: {
                const uint32_t count = uint32_t(frameCount_);
                if (uniform->type.is_boolean()) Store(data, room, float(count % 2), uniform->type);
                else if (uniform->type.is_floating_point()) Store(data, room, float(count % 16777216), uniform->type);
                else if (room >= 4) std::memcpy(data, &count, 4);
                break;
            }
            case Special::timer: Store(data, room, std::fmod(timer, 16777216.0f), uniform->type); break;
            case Special::random: {
                int low = 0, high = 32767;
                for (const auto& a : uniform->annotations) {
                    if (a.name == "min") low = a.type.is_floating_point() ? int(a.value.as_float[0]) : a.value.as_int[0];
                    if (a.name == "max") high = a.type.is_floating_point() ? int(a.value.as_float[0]) : a.value.as_int[0];
                }
                const int value = low + int(random_() % uint32_t(std::max(high - low + 1, 1)));
                Store(data, room, float(value), uniform->type);
                break;
            }
            case Special::pingPong: {
                // ReShade: min/max range, step, smoothing; a simple triangle wave between the bounds
                float low = 0, high = 1, step = 1;
                for (const auto& a : uniform->annotations) {
                    if (a.name == "min") low = a.value.as_float[0];
                    if (a.name == "max") high = a.value.as_float[0];
                    if (a.name == "step") step = a.value.as_float[0];
                }
                const float span = std::max(high - low, 1e-6f);
                const float phase = std::fmod(timer * 0.001f * step, 2.0f * span);
                const float values[2] = {low + (phase < span ? phase : 2.0f * span - phase), phase < span ? 1.0f : -1.0f};
                if (room >= 8) std::memcpy(data, values, 8);
                break;
            }
            case Special::date: {
                const std::time_t now = std::time(nullptr);
                std::tm local{};
#ifdef _WIN32
                localtime_s(&local, &now);
#else
                localtime_r(&now, &local);
#endif
                const int32_t values[4] = {local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                    local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec};
                std::memcpy(data, values, std::min<size_t>(room, 16));
                break;
            }
            default: break;
            }
        }
    }

    // A scalar into a uniform of float, int, uint or bool type
    static void Store(uint8_t* data, size_t room, float value, const reshadefx::type& type)
    {
        if (room < 4) return;
        if (type.is_floating_point()) {
            std::memcpy(data, &value, 4);
        } else if (type.is_boolean()) {
            const uint32_t flag = value != 0.0f ? 1u : 0u;
            std::memcpy(data, &flag, 4);
        } else if (type.is_signed()) {
            const int32_t whole = int32_t(value);
            std::memcpy(data, &whole, 4);
        } else {
            const uint32_t whole = uint32_t(std::max(value, 0.0f));
            std::memcpy(data, &whole, 4);
        }
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Recording

    static VkImageMemoryBarrier ImageBarrier(VkImage image, VkImageLayout from, VkImageLayout to, uint32_t levels = 1)
    {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
        return barrier;
    }

    void Barrier(VkCommandBuffer cmd) const
    {
        VkMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vk_.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier,
            0, nullptr, 0, nullptr);
    }

    void CopyImage(VkCommandBuffer cmd, VkImage from, VkImageLayout fromLayout, VkImage to, VkImageLayout toLayout) const
    {
        VkImageCopy copy{};
        copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = {width_, height_, 1};
        vk_.vkCmdCopyImage(cmd, from, fromLayout, to, toLayout, 1, &copy);
    }

    // First frame: every image into the general layout, cleared, 'source' images uploaded
    void Initialize(VkCommandBuffer cmd)
    {
        std::vector<Texture*> all = {&backBuffer_, &color_, &depth_, &empty_};
        for (auto& entry : textures_) all.push_back(entry.second.get());
        std::vector<VkImageMemoryBarrier> barriers;
        for (Texture* texture : all)
            barriers.push_back(ImageBarrier(texture->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, texture->levels));
        vk_.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, uint32_t(barriers.size()), barriers.data());
        const VkClearColorValue zero{};
        for (Texture* texture : all) {
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, texture->levels, 0, 1};
            vk_.vkCmdClearColorImage(cmd, texture->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        }
        Barrier(cmd);
        for (Texture* texture : all) {
            if (!texture->staging) continue;
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = texture->stagingExtent;
            vk_.vkCmdCopyBufferToImage(cmd, texture->staging, texture->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
            Barrier(cmd);
            if (texture->levels > 1) {
                GenerateMipmaps(cmd, *texture);
                Barrier(cmd);
            }
        }
        initialized_ = true;
    }

    void GenerateMipmaps(VkCommandBuffer cmd, const Texture& texture) const
    {
        int32_t w = int32_t(texture.width), h = int32_t(texture.height), d = int32_t(texture.depth);
        for (uint32_t level = 1; level < texture.levels; ++level) {
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1};
            blit.srcOffsets[1] = {w, h, d};
            w = std::max(w / 2, 1);
            h = std::max(h / 2, 1);
            d = std::max(d / 2, 1);
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
            blit.dstOffsets[1] = {w, h, d};
            vk_.vkCmdBlitImage(cmd, texture.image, VK_IMAGE_LAYOUT_GENERAL, texture.image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                VK_FILTER_LINEAR);
            Barrier(cmd);
        }
    }

    void RunPass(VkCommandBuffer cmd, Effect& effect, Pass& pass)
    {
        const VkPipelineBindPoint point = pass.compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
        const auto bindSets = [&] {
            VkDescriptorSet sets[3] = {effect.uniformSet, pass.samplerSet, pass.storageSet};
            vk_.vkCmdBindDescriptorSets(cmd, point, effect.layout, 0, 1, &sets[0], 0, nullptr);
            if (sets[1]) vk_.vkCmdBindDescriptorSets(cmd, point, effect.layout, 1, 1, &sets[1], 0, nullptr);
            if (sets[2]) vk_.vkCmdBindDescriptorSets(cmd, point, effect.layout, 2, 1, &sets[2], 0, nullptr);
        };
        if (pass.compute) {
            vk_.vkCmdBindPipeline(cmd, point, pass.pipeline);
            bindSets();
            vk_.vkCmdDispatch(cmd, pass.info.viewport_width, pass.info.viewport_height, pass.info.viewport_dispatch_z);
            return;
        }
        VkRenderingAttachmentInfo attachments[8]{};
        uint32_t count = 0;
        const auto attach = [&](VkImageView view) {
            VkRenderingAttachmentInfo& a = attachments[count++];
            a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            a.imageView = view;
            a.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            a.loadOp = pass.info.clear_render_targets ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        };
        const int srgb = pass.info.srgb_write_enable ? 1 : 0;
        if (pass.backBuffer) attach(backBuffer_.target[srgb]);
        else for (Texture* target : pass.targets) attach(target->target[srgb]);
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea = {{0, 0}, {pass.viewportWidth, pass.viewportHeight}};
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = count;
        rendering.pColorAttachments = attachments;
        vk_.vkCmdBeginRendering(cmd, &rendering);
        vk_.vkCmdBindPipeline(cmd, point, pass.pipeline);
        bindSets();
        // Flipped vertically, as ReShade's Vulkan back end does: effects are written for Direct3D's clip space, +y up
        const VkViewport viewport{0, float(pass.viewportHeight), float(pass.viewportWidth), -float(pass.viewportHeight), 0, 1};
        const VkRect2D scissor{{0, 0}, {pass.viewportWidth, pass.viewportHeight}};
        vk_.vkCmdSetViewport(cmd, 0, 1, &viewport);
        vk_.vkCmdSetScissor(cmd, 0, 1, &scissor);
        vk_.vkCmdDraw(cmd, pass.info.num_vertices, 1, 0, 0);
        vk_.vkCmdEndRendering(cmd);
    }

    Functions vk_{};
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory_{};
    uint32_t width_ = 0, height_ = 0;
    VkFormat colorFormat_ = VK_FORMAT_UNDEFINED, depthFormat_ = VK_FORMAT_UNDEFINED;
    LogFunction log_;
    std::vector<std::unique_ptr<Effect>> effects_;
    std::unordered_map<std::string, std::unique_ptr<Texture>> textures_;
    std::unordered_map<uint64_t, VkSampler> samplers_;
    Texture backBuffer_, color_, depth_, empty_;
    bool loaded_ = false, initialized_ = false;
    uint64_t frameCount_ = 0;
    std::chrono::steady_clock::time_point start_{};
    std::minstd_rand random_{12345};
};

} // namespace fx_runtime
