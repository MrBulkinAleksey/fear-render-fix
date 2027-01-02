#include "rt_stream.hpp"
#include "particle_lighting.hpp"
#include "surface_marks.hpp"
#include <cassert>
int main() {
    using namespace RenderScene;
    rt_scene::StaticMarks marks;
    Effects fx{};
    SurfaceMark spot{{1,2,3},0.1f,{0,0,1},1.f};
    for (int i=0;i<100;++i) {
        marks.Observe(spot);
        marks.Observe(spot);
        marks.Submit(250,false,fx);
        assert(fx.Paint.Valid==((i>0 && i<87) ? -1.f : 0.f));
    }
    marks.Submit(16,true,fx);
    for (int i=0;i<100;++i) {
        spot.Center[0]+=0.025f;
        marks.Observe(spot);
        marks.Submit(16,false,fx);
        assert(fx.Paint.Valid==0.f);
    }
    rt_scene::FlashPool flashes;
    static FrameData frame{};
    rt_link::Particle burst{{100,200,300},25,{1,0.8f,0.2f},-0.8f};
    for (int fps : {30,60,120,144}) {
        rt_scene::FlashPool pool;
        int rises=0;
        float last=0;
        for (int i=0;i<fps;++i) {
            pool.Advance(1000.f/fps,false);
            pool.Observe(burst);
            pool.Observe(burst);
            frame.LightCount=0;
            pool.Submit(frame);
            float next=frame.LightCount ? frame.Lights[0].Color[0] : 0;
            rises+=next>last;
            last=next;
        }
        assert(rises==1);
        for (int i=0;i<10;++i) pool.Advance(16,false);
        pool.Observe(burst);
        pool.Submit(frame);
        assert(frame.LightCount==1);
        frame.LightCount=0;
    }
    flashes.Observe(burst);
    flashes.Submit(frame);
    assert(frame.LightCount==1 && frame.Lights[0].Position[1]==-3.f);
    flashes.Submit(frame);
    assert(frame.LightCount==1);
    flashes.Advance(76,false);
    frame.LightCount=0;
    flashes.Submit(frame);
    assert(frame.LightCount==0);
    burst.radius=80;
    flashes.Observe(burst);
    flashes.Advance(100,false);
    flashes.Submit(frame);
    assert(frame.LightCount==1);
    frame.FogLightDensity=0.01f;
    rt_scene::ScatteringArea area{0,0,0,10,0.5f,0.2f};
    area.Apply(frame);
    assert(frame.FogLightDensity==0.005f && frame.Lights[0].Color[0]<0.201f);
    flashes.Advance(0,true);
    frame.LightCount=0;
    flashes.Submit(frame);
    assert(frame.LightCount==0);
    for (float t : {0.f,250.f,251.f,500.f,1000.f})
        assert(ResolveTemporalTiming(t,false).reset);
    assert(!ResolveTemporalTiming(249.f,false).reset);
    assert(ResolveTemporalTiming(16.f,true).reset);
    rt_scene::InputScale scale;
    for (unsigned i=0;i<120;++i) scale.Update(true,false,20,60);
    assert(scale.Size(1920)==1560 && scale.Size(1080)==876);
    for (unsigned i=0;i<96;++i) scale.Update(true,false,0,60);
    assert(scale.Size(1920)==1560);
    for (unsigned i=0;i<24;++i) scale.Update(true,false,12,60);
    assert(scale.Size(1920)==1680);
    scale.Update(false,false,20,60);
    assert(scale.Size(1920)==1920);
    rt_scene::SceneBudget scene;
    for (int i=0;i<64;i++) scene.Observe(true,true,6,2,60);
    assert(!scene.low);
    for (int i=0;i<32;i++) scene.Observe(true,true,12,8,60);
    assert(scene.low);
    for (int i=0;i<96;i++) scene.Observe(true,true,4,0,60);
    assert(scene.low);
    for (int i=0;i<32;i++) scene.Observe(true,true,5,3,60);
    assert(!scene.low);
    for (int i=0;i<48;i++) scene.Observe(true,false,30,30,60);
    assert(!scene.low);
    rt_scene::StreamBudget b;
    b.Begin(16,60,false);
    Geometry g{1,1000,3000,0,0};
    while(b.Admit(UploadBudget::Actor,g)) {}
    assert(b.Admit(UploadBudget::Rigid,g));
    assert(b.Admit(UploadBudget::World,g));
    b.Begin(33,60,true);
    assert(b.capacity==48);
    assert(b.Admit(UploadBudget::Actor,g));
    b.Begin(12,60,true,3500);
    assert(b.capacity==36);
    b.deferred=1;
    b.Begin(12,60,true,500);
    assert(b.capacity==40);
    g.Vertices=300000;
    assert(b.Admit(UploadBudget::World,g));
    assert(!b.Admit(UploadBudget::World,g));
}
