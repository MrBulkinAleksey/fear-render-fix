#include "rt_skin.hpp"
#include <cassert>
#include <limits>

int main()
{
    rt_scene::SkinnedMesh mesh{{1,2,3}, {0.4f,0.6f,0}, {0,1,255}, {}, true};
    float rows[][4] = {{0,-1,0,10},{1,0,0,20},{0,0,1,-1},{1,0,0,4},{0,2,0,1},{0,0,1,0}};
    std::vector<float> cpu, palette;
    std::vector<std::uint32_t> skin;
    assert(rt_scene::PoseSkinned(mesh,rows,6,cpu));
    assert(rt_scene::PackInfluences(mesh,2,skin));
    assert(rt_scene::PackPalette(rows,6,palette));
    assert(skin.size()==2 && skin[1]==256 && palette.size()==24);
    for (unsigned r=0; r<3; ++r) {
        float x=0;
        for (unsigned j=0; j<2; ++j) {
            auto m=palette.data()+12*((skin[1]>>(8*j))&255)+r;
            x+=float((skin[0]>>(8*j))&255)*(m[0]+2*m[3]+3*m[6]+m[9])/255.f;
        }
        assert(std::abs(cpu[r]-x)<0.00001f);
    }
    assert(!rt_scene::PackInfluences(mesh,1,skin));
    assert(!rt_scene::PackInfluences(mesh,193,skin));
    mesh.weights[0]=0.5f;
    assert(!rt_scene::PackInfluences(mesh,2,skin));
    rows[0][0]=std::numeric_limits<float>::quiet_NaN();
    assert(!rt_scene::PackPalette(rows,6,palette));
}
