#include "rt_stream.hpp"
#include <cassert>
int main() {
    using namespace RenderScene;
    for (float t : {0.f,250.f,251.f,500.f,1000.f})
        assert(ResolveTemporalTiming(t,false).reset);
    assert(!ResolveTemporalTiming(249.f,false).reset);
    assert(ResolveTemporalTiming(16.f,true).reset);
    rt_scene::InputScale scale;
    for (unsigned i=0;i<120;++i) scale.Update(true,false,20,60);
    assert(scale.Size(1920)==1560 && scale.Size(1080)==876);
    for (unsigned i=0;i<24;++i) scale.Update(true,false,12,60);
    assert(scale.Size(1920)==1680);
    scale.Update(false,false,20,60);
    assert(scale.Size(1920)==1920);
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
