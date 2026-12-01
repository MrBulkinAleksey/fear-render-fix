#pragma once

// The helper's ray-traced scene (see rt_link.hpp): a bottom-level acceleration structure for each geometry the game
// sends, built once, and a top-level one over the frame's instances, built on every payload. Its own command lists on
// the helper's queue, ahead of the FSR work of the same Evaluate; nothing waits for the GPU but a slot reused after
// three payloads or an epoch change. Nothing is traced yet.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "rt_link.hpp"

namespace rt_server {

using Microsoft::WRL::ComPtr;
using LogFunction = void (*)(const char* format, ...);

class Scene {
public:
    // False when this GPU or driver has no DXR 1.1; why says so
    bool Init(ID3D12Device* device, ID3D12CommandQueue* queue, LogFunction log, char* why, std::size_t whySize)
    {
        log_ = log;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(device_.GetAddressOf())))) {
            std::snprintf(why, whySize, "no ID3D12Device5 (update Windows and the GPU driver)");
            return false;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
        if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
            options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
            std::snprintf(why, whySize, "no DXR 1.1 on this GPU or driver (tier %d)", int(options.RaytracingTier));
            device_.Reset();
            return false;
        }
        queue_ = queue;
        for (auto& allocator : allocators_)
            Check(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
                "CreateCommandAllocator");
        Check(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr,
            IID_PPV_ARGS(list_.GetAddressOf())), "CreateCommandList");
        Check(list_->Close(), "Close command list");
        Check(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf())), "CreateFence");
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event_) throw std::runtime_error("CreateEvent failed");

        // The top level is sized once for the most instances a payload may hold
        for (auto& instances : instances_) {
            instances = Buffer(D3D12_HEAP_TYPE_UPLOAD, rt_link::MaxInstances * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
                D3D12_RESOURCE_STATE_GENERIC_READ, false);
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        inputs.NumDescs = UINT(rt_link::MaxInstances);
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
        device_->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
        tlas_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, prebuild.ResultDataMaxSizeInBytes,
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true);
        tlasScratch_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, prebuild.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
        log_("Ray tracing: DXR 1.1, top level %.1f MB for %zu instances", double(prebuild.ResultDataMaxSizeInBytes) / 1048576.0,
            rt_link::MaxInstances);
        return true;
    }

    ~Scene()
    {
        if (fence_ && value_) WaitFor(value_);
        if (event_) CloseHandle(event_);
    }

    bool Ready() const { return device_ != nullptr; }

    // The top level of the last payload, for the trace to come
    ID3D12Resource* TopLevel() const { return built_ ? tlas_.Get() : nullptr; }

    // Reads a new payload, if there is one, and queues its builds
    void Update(rt_link::Header& header, const std::uint8_t* base)
    {
        if (!device_ || header.magic != rt_link::Magic || header.version != rt_link::Version || header.serial == header.seenSerial)
            return;
        const auto start = std::chrono::steady_clock::now();
        header.seenSerial = header.serial;
        if (header.epoch != epoch_) {
            // A level went: nothing of the old one may be built on or traced again
            if (value_) WaitFor(value_);
            if (!blas_.empty()) log_("Ray tracing: epoch %u, %zu bottom levels dropped", header.epoch, blas_.size());
            blas_.clear();
            retired_.clear();
            blasBytes_ = 0;
            triangles_ = 0;
            built_ = false;
            epoch_ = header.epoch;
        }
        Retire();

        const unsigned slot = slot_;
        slot_ = (slot_ + 1) % Slots;
        if (slotValues_[slot]) WaitFor(slotValues_[slot]);
        Check(allocators_[slot]->Reset(), "Reset command allocator");
        Check(list_->Reset(allocators_[slot].Get(), nullptr), "Reset command list");

        // New geometries: one upload buffer each holds what the build reads, kept until the GPU has built from it
        const std::uint8_t* geometry = base + rt_link::GeometryOffset;
        const std::size_t geometryBytes = std::min<std::size_t>(header.geometryBytes, rt_link::GeometryBytes);
        std::size_t offset = 0;
        unsigned built = 0;
        for (std::uint32_t i = 0; i < header.geometryCount; ++i) {
            if (offset + sizeof(rt_link::GeometryRecord) > geometryBytes) break;
            rt_link::GeometryRecord record;
            std::memcpy(&record, geometry + offset, sizeof(record));
            const std::size_t bytes = rt_link::RecordBytes(record.vertexCount, record.triangleCount);
            if (!record.vertexCount || !record.triangleCount || offset + bytes > geometryBytes) break;
            if (!blas_.contains(record.key)) {
                BuildBottom(record, geometry + offset + sizeof(record));
                ++built;
            }
            offset += bytes;
        }
        if (built) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = nullptr;
            list_->ResourceBarrier(1, &barrier);
        }

        // The frame's instances over the bottom levels the helper has
        auto* descs = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(instanceMaps_[slot]);
        if (!descs) {
            const D3D12_RANGE none{0, 0};
            Check(instances_[slot]->Map(0, &none, &instanceMaps_[slot]), "Map instances");
            descs = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(instanceMaps_[slot]);
        }
        const auto* records = reinterpret_cast<const rt_link::InstanceRecord*>(base + rt_link::InstancesOffset);
        const std::uint32_t count = std::min<std::uint32_t>(header.instanceCount, std::uint32_t(rt_link::MaxInstances));
        UINT placed = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto found = blas_.find(records[i].geometry);
            if (found == blas_.end()) continue;
            D3D12_RAYTRACING_INSTANCE_DESC desc{};
            std::memcpy(desc.Transform, records[i].objectToWorld, sizeof(desc.Transform));
            desc.InstanceID = placed;
            desc.InstanceMask = 0xff;
            desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            desc.AccelerationStructure = found->second.result->GetGPUVirtualAddress();
            descs[placed++] = desc;
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        build.Inputs.NumDescs = placed;
        build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        build.Inputs.InstanceDescs = instances_[slot]->GetGPUVirtualAddress();
        build.DestAccelerationStructureData = tlas_->GetGPUVirtualAddress();
        build.ScratchAccelerationStructureData = tlasScratch_->GetGPUVirtualAddress();
        list_->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = tlas_.Get();
        list_->ResourceBarrier(1, &barrier);

        Check(list_->Close(), "Close command list");
        ID3D12CommandList* lists[] = {list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        Check(queue_->Signal(fence_.Get(), ++value_), "Signal");
        slotValues_[slot] = value_;
        for (auto& retired : pending_) retired.value = value_;
        retired_.insert(retired_.end(), std::make_move_iterator(pending_.begin()), std::make_move_iterator(pending_.end()));
        pending_.clear();
        built_ = true;

        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        header.state = rt_link::State::Ready;
        header.blasCount = std::uint32_t(blas_.size());
        header.instancesBuilt = placed;
        header.blasBytes = blasBytes_;
        header.triangles = triangles_;
        header.buildMs = float(ms);
        header.builds = builds_;

        ++statsPayloads_;
        statsBuilt_ += built;
        statsMs_ += ms;
        statsMaxMs_ = std::max(statsMaxMs_, ms);
        if (statsPayloads_ >= 600) {
            log_("Ray tracing over %u payloads: %u bottom levels built (%zu in all, %.1f MB, %llu triangles), %u instances in the "
                "last top level, CPU %.3f ms per payload on average, %.3f at most", statsPayloads_, statsBuilt_, blas_.size(),
                double(blasBytes_) / 1048576.0, (unsigned long long)triangles_, placed, statsMs_ / statsPayloads_, statsMaxMs_);
            statsPayloads_ = statsBuilt_ = 0;
            statsMs_ = statsMaxMs_ = 0;
        }
    }

private:
    static constexpr unsigned Slots = 3;

    struct Bottom {
        ComPtr<ID3D12Resource> result;
    };
    struct Retired {
        ComPtr<ID3D12Resource> resource;
        std::uint64_t value = 0;
    };

    static void Check(HRESULT result, const char* what)
    {
        if (FAILED(result)) {
            char text[160];
            std::snprintf(text, sizeof(text), "%s failed (%08lX)", what, static_cast<unsigned long>(result));
            throw std::runtime_error(text);
        }
    }

    ComPtr<ID3D12Resource> Buffer(D3D12_HEAP_TYPE heap, UINT64 bytes, D3D12_RESOURCE_STATES state, bool unorderedAccess)
    {
        const D3D12_HEAP_PROPERTIES properties{heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = std::max<UINT64>(bytes, 256);
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = unorderedAccess ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> resource;
        Check(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
            IID_PPV_ARGS(resource.GetAddressOf())), "Create buffer");
        return resource;
    }

    void BuildBottom(const rt_link::GeometryRecord& record, const std::uint8_t* data)
    {
        const UINT64 positionBytes = UINT64(record.vertexCount) * 12;
        const UINT64 indexBytes = UINT64(record.triangleCount) * 12;
        auto upload = Buffer(D3D12_HEAP_TYPE_UPLOAD, positionBytes + indexBytes, D3D12_RESOURCE_STATE_GENERIC_READ, false);
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        Check(upload->Map(0, &none, &mapped), "Map geometry");
        std::memcpy(mapped, data, positionBytes + indexBytes);
        upload->Unmap(0, nullptr);

        D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
        geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        geometry.Triangles.VertexBuffer.StartAddress = upload->GetGPUVirtualAddress();
        geometry.Triangles.VertexBuffer.StrideInBytes = 12;
        geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        geometry.Triangles.VertexCount = record.vertexCount;
        geometry.Triangles.IndexBuffer = upload->GetGPUVirtualAddress() + positionBytes;
        geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        geometry.Triangles.IndexCount = record.triangleCount * 3;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        build.Inputs.NumDescs = 1;
        build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        build.Inputs.pGeometryDescs = &geometry;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
        device_->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &prebuild);
        Bottom bottom;
        bottom.result = Buffer(D3D12_HEAP_TYPE_DEFAULT, prebuild.ResultDataMaxSizeInBytes,
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true);
        auto scratch = Buffer(D3D12_HEAP_TYPE_DEFAULT, prebuild.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
        build.DestAccelerationStructureData = bottom.result->GetGPUVirtualAddress();
        build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
        list_->BuildRaytracingAccelerationStructure(&build, 0, nullptr);

        blasBytes_ += prebuild.ResultDataMaxSizeInBytes;
        triangles_ += record.triangleCount;
        ++builds_;
        blas_.emplace(record.key, std::move(bottom));
        pending_.push_back({std::move(upload), 0});
        pending_.push_back({std::move(scratch), 0});
    }

    // Upload and scratch buffers whose builds the GPU has finished
    void Retire()
    {
        const std::uint64_t completed = fence_->GetCompletedValue();
        std::erase_if(retired_, [&](const Retired& retired) { return retired.value <= completed; });
    }

    void WaitFor(std::uint64_t value)
    {
        if (fence_->GetCompletedValue() >= value) return;
        Check(fence_->SetEventOnCompletion(value, event_), "SetEventOnCompletion");
        if (WaitForSingleObject(event_, 10000) != WAIT_OBJECT_0) throw std::runtime_error("The ray tracing builds timed out");
    }

    LogFunction log_ = nullptr;
    ComPtr<ID3D12Device5> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandAllocator> allocators_[Slots];
    ComPtr<ID3D12GraphicsCommandList4> list_;
    ComPtr<ID3D12Fence> fence_;
    HANDLE event_ = nullptr;
    std::uint64_t value_ = 0;
    std::uint64_t slotValues_[Slots]{};
    unsigned slot_ = 0;

    ComPtr<ID3D12Resource> instances_[Slots];
    void* instanceMaps_[Slots]{};
    ComPtr<ID3D12Resource> tlas_, tlasScratch_;
    bool built_ = false;

    std::unordered_map<std::uint64_t, Bottom> blas_;
    std::vector<Retired> pending_, retired_;
    std::uint32_t epoch_ = 0xffffffffu;
    std::uint64_t blasBytes_ = 0, triangles_ = 0;
    std::uint32_t builds_ = 0;

    unsigned statsPayloads_ = 0, statsBuilt_ = 0;
    double statsMs_ = 0, statsMaxMs_ = 0;
};

} // namespace rt_server
