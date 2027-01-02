#pragma once
#include "renderer/frame_pacing.hpp"
#include "renderer/residency.hpp"

namespace rt_scene {
struct InputScale {
    unsigned level = 0, samples = 0;
    double total = 0;
    void Update(bool enabled, bool reset, double ms, unsigned fps) {
        if (!enabled || reset || !fps) { *this = {}; return; }
        if (!(ms>0 && ms<200)) return;
        total += ms*fps;
        if (++samples < 24) return;
        if (total > 1100.*samples && level<3) ++level;
        else if (total < 930.*samples && level) --level;
        samples = 0;
        total = 0;
    }
    unsigned Size(unsigned full) const {
        return !level || full<256 ? full : ((full*(16-level)/16) & ~1u);
    }
};
// Render resolution changes only at a frame boundary. Missing timings
// and CPU-only stalls never reduce quality. Give new targets time to warm.
struct SceneBudget {
    bool low{};
    unsigned count{},hold{};
    double sum{};
    void Observe(bool enabled,bool valid,double rasterMs,double dxrMs,unsigned fps) {
        if (!enabled || !fps) { *this={}; return; }
        if (hold) { --hold; return; }
        if (!valid || !(rasterMs>0 && rasterMs<200 && dxrMs>=0 && dxrMs<200)) return;
        sum+=(rasterMs+dxrMs)*fps;
        if (++count<32) return;
        bool next=low ? sum>740.*count : sum>1060.*count;
        if (next!=low) hold=96;
        low=next;
        sum=0;
        count=0;
    }
};
struct StreamBudget {
    using Budget = RenderScene::UploadBudget;
    Budget units{}, data{};
    size_t capacity = 64, bytes = 0;
    unsigned deferred = 0;

    // Reserve room for actors, props and world geometry in both dimensions.
    // Palette updates bypass admission and still obey the hard packet limit.
    void Begin(double ms, unsigned fps, bool continuous, unsigned blasUs=0) {
        // Last retired sample may trail submission by several frames.
        // Leave headroom for rasterization and screen effects.
        const double load = double(blasUs)*fps/1.e6;
        if (!continuous) capacity = 64;
        else if (bytes && (ms*fps > 1150. || load > 0.18)) capacity = std::max<size_t>(32,capacity*3/4);
        else if (deferred && ms*fps < 1050. && load < 0.10) capacity = std::min<size_t>(128,capacity+4);
        bytes = deferred = 0;
        units.Begin(capacity);
        data.Begin(std::min<size_t>(RenderScene::GeometryCapacity,capacity*49152));
        units.remaining.fill(capacity);
        data.remaining.fill(data.free);
    }
    void Release(Budget::Lane lane) {
        units.remaining[lane] = data.remaining[lane] = 0;
    }
    bool Admit(Budget::Lane lane,const RenderScene::Geometry& g) {
        const auto cost = Budget::MeshCost(lane==Budget::Actor,capacity,g.Indices);
        const auto payload = size_t(sizeof(g)+RenderScene::GeometryPayload(g));
        auto u=units, d=data;
        if (!u.Admit(lane,cost) || !d.Admit(lane,payload)) {
            // A legal mesh larger than a lane must eventually be sent alone.
            if (bytes || payload>RenderScene::GeometryCapacity) { ++deferred; return false; }
            d.free=0;
        }
        units=u; data=d;
        bytes+=payload;
        return true;
    }
};
}
