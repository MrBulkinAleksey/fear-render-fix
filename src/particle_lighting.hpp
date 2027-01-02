#pragma once
#include "rt_link.hpp"
#include "renderer/scene.hpp"
#include <algorithm>
#include <array>
#include <cmath>

namespace rt_scene {
struct ScatteringArea {
    float x{},y{},z{},radius{},gain{},limit{};
    float Weight(const float* pos) const {
        if (!(radius>0.f && gain>=0.f && gain<=4.f && limit>0.f && limit<=100.f)) return 0;
        float dx=pos[0]-x,dy=pos[1]-y,dz=pos[2]-z;
        const float distance=std::sqrt(dx*dx+dy*dy+dz*dz);
        if (!std::isfinite(distance)) return 0;
        return std::clamp(5.f*(1.f-distance/radius),0.f,1.f);
    }
    void Apply(RenderScene::FrameData& frame) const {
        if (!(radius>0.f && gain>=0.f && gain<=4.f && limit>0.f && limit<=100.f)) return;
        frame.FogLightDensity *= 1.f+(gain-1.f)*Weight(frame.EyePosition);
        for (unsigned i=0;i<frame.LightCount;++i) {
            auto& light=frame.Lights[i];
            const float peak=std::max({light.Color[0],light.Color[1],light.Color[2]});
            if (peak>limit) {
                const float scale=1.f+(limit/peak-1.f)*Weight(light.Position);
                for (auto& channel : light.Color) channel*=scale;
            }
        }
    }
};

// Only short, warm additive bursts may illuminate neighbouring materials.
// Keep a small pool of independent linear fades in helper metres.
struct FlashPool {
    struct Pulse {
        float pos[3]{}, color[3]{}, radius{}, remaining{}, life{};
    };
    std::array<Pulse,4> pulses{};
    // Track emitters independently of the shorter light envelope. Compare
    // peak sprite energy between frames, never siblings in the same draw.
    struct Emitter {
        float pos[3]{}, energy{}, previous{}, absent{};
        bool large{}, used{};
    };
    std::array<Emitter,32> sources{};
    static float DistanceSq(const float* a,const float* b) {
        float x=a[0]-b[0],y=a[1]-b[1],z=a[2]-b[2];
        return x*x+y*y+z*z;
    }
    void Advance(float ms,bool reset) {
        for (auto& e : sources) {
            if (reset) e={};
            if (!e.used) continue;
            if (e.energy>0) {
                e.previous=e.energy;
                e.absent=0;
            } else if ((e.absent+=ms)>=45.f) e={};
            e.energy=0;
        }
        for (auto& p : pulses)
            p.remaining=reset ? 0.f : std::max(0.f,p.remaining-ms);
    }
    void Observe(const rt_link::Particle& sprite) {
        if (!(sprite.alpha< -0.4f && sprite.radius>=8 && sprite.color[0]>0.75f &&
            sprite.color[1]>0.18f && sprite.color[2]<0.65f*sprite.color[0])) return;
        const float pos[]={0.01f*sprite.position[0],-0.01f*sprite.position[2],0.01f*sprite.position[1]};
        const bool large=sprite.radius>=55.f;
        const float energy=-sprite.alpha*sprite.color[0];
        Emitter* match=nullptr;
        Emitter* freeSlot=nullptr;
        float best=large ? 1.f : 0.16f;
        for (auto& e : sources) {
            if (!e.used) { freeSlot=&e; continue; }
            if (e.large!=large) continue;
            const float distance=DistanceSq(e.pos,pos);
            if (distance<best) { best=distance; match=&e; }
        }
        if (!match) match=freeSlot;
        if (!match || match->energy>=energy) return;
        match->used=true;
        match->large=large;
        std::copy_n(pos,3,match->pos);
        match->energy=energy;
        if (energy<=1.55f*match->previous) return;
        Pulse* slot=nullptr;
        for (auto& p : pulses) {
            if (p.remaining>0 && DistanceSq(p.pos,pos)<0.16f) {
                if (p.life==75.f && large) { slot=&p; break; }
                return;
            }
            if (!slot && !p.remaining) slot=&p;
        }
        if (!slot) return;
        slot->life=slot->remaining=large ? 600.f : 75.f;
        slot->radius=large ? 5.f : 1.8f;
        for (unsigned j=0;j<3;++j) {
            slot->pos[j]=pos[j];
            slot->color[j]=sprite.color[j]*(-sprite.alpha)*(large ? 1.2f : 0.65f);
        }
    }
    void Submit(RenderScene::FrameData& frame) const {
        const auto nativeCount=frame.LightCount;
        for (const auto& p : pulses) {
            if (p.remaining<=0 || frame.LightCount>=RenderScene::MaxLights) continue;
            // Approximate contact illumination from native lights before
            // adding any transient. Never feed an impulse back into itself.
            float irradiance=0;
            bool duplicate=false;
            for (unsigned i=0;i<nativeCount;++i) {
                const auto& src=frame.Lights[i];
                float d=DistanceSq(src.Position,p.pos);
                if (d<0.0225f) { duplicate=true; break; }
                float w=std::max(0.f,1.f-std::sqrt(d)*src.InverseRadius);
                irradiance+=w*w*(src.Color[0]*0.213f+src.Color[1]*0.715f+src.Color[2]*0.072f);
            }
            if (duplicate) continue;
            auto& light=frame.Lights[frame.LightCount++];
            light={};
            light.InverseRadius=1.f/p.radius;
            light.Flags=RenderScene::LightFlags::MovingSource | RenderScene::LightFlags::Emergency;
            float fade=p.remaining/p.life;
            for (unsigned j=0;j<3;++j) {
                light.Position[j]=p.pos[j];
                light.Color[j]=p.color[j]*fade*fade*std::clamp(1.2f/(1.f+irradiance),0.18f,1.2f);
            }
        }
    }
};
}
