#pragma once
#include <renderer/scene.hpp>
#include <algorithm>
#include <array>
#include <cmath>

namespace rt_scene {
class StaticMarks {
    using Mark=RenderScene::SurfaceMark;
    struct Record {
        Mark mark{};
        float age{};
        unsigned seen{};
        bool confirmed{};
    };
    std::array<Record,64> cache{};
    unsigned stamp=1;
public:
    // The host resubmits decals every frame. Require a second observation in
    // the same world plane, retaining dry entries when they leave the view.
    void Observe(const Mark& m) {
        if (!(m.Radius>=0.015f && m.Radius<=0.65f)) return;
        Record* oldest=&cache.front();
        for (auto& r:cache) {
            if (!r.seen) { oldest=&r; break; }
            if (stamp-r.seen>stamp-oldest->seen) oldest=&r;
            if (std::abs(m.Radius-r.mark.Radius)>0.003f) continue;
            float d2=0, alignment=0;
            for (int i=0;i<3;i++) {
                float d=m.Center[i]-r.mark.Center[i];
                d2+=d*d;
                alignment+=m.Normal[i]*r.mark.Normal[i];
            }
            if (!(d2<0.000025f && std::abs(alignment)>0.99f)) continue;
            r.confirmed|=stamp-r.seen==1;
            r.seen=stamp;
            return;
        }
        if (oldest->seen!=stamp) *oldest={m,0,stamp,false};
    }
    void Submit(float ms,bool reset,RenderScene::Effects& fx) {
        if (reset || stamp==0xffffffffu) {
            *this={};
            fx.SetSurfaceMarks(nullptr,0);
            return;
        }
        Mark active[RenderScene::MaxSurfaceMarks]{};
        unsigned n=0;
        for (auto& r:cache) {
            if (!r.seen) break;
            r.age=std::min(22.f,r.age+std::clamp(ms,0.f,250.f)*0.001f);
            if (!r.confirmed || r.seen!=stamp || r.age>=22) continue;
            Mark candidate=r.mark;
            candidate.Freshness*=1.f-r.age/22.f;
            unsigned i=0;
            while (i<n && active[i].Freshness>=candidate.Freshness) ++i;
            if (i>=RenderScene::MaxSurfaceMarks) continue;
            n=std::min(n+1,RenderScene::MaxSurfaceMarks);
            for (unsigned j=n-1;j>i;--j) active[j]=active[j-1];
            active[i]=candidate;
        }
        fx.SetSurfaceMarks(active,n);
        ++stamp;
    }
};
}
