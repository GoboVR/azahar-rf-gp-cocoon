// Licensed under GPLv2 or any later version
#include <cassert>
#include <iostream>
#include "../../../src/core/frontend/gp_bezel.h"
struct Rect { unsigned x,y,r,b; };
struct TestLayout { unsigned width = 800, height = 960; Rect top_screen{}, bottom_screen{}; };
int main() {
    using namespace Frontend::Bezel;
    TestLayout layout;
    Geometry g{400,480,0,0,400,240,40,240,320,240};
    assert(Valid(g));
    Set(false,g);
    Apply(layout,true,false);
    assert(!layout.top_screen.r);
    Apply(layout,false,false);
    assert(layout.top_screen.r==800 && layout.top_screen.b==480);
    assert(layout.bottom_screen.x==80 && layout.bottom_screen.y==480);
    Apply(layout,false,true);
    assert(layout.top_screen.x==80 && layout.bottom_screen.b==480);
    Set(false,{});
    layout={};
    Apply(layout,false,false);
    assert(!layout.top_screen.r);
    for (int i=0;i<10;i++){
        auto bad=g;
        bad[i]=-1;
        assert(!Valid(bad));
        bad[i]=2147483647;
        assert(!Valid(bad));
    }
    std::cout<<"PASS temporary geometry, scaling, swap, rotation, reset and bounds\n";
}
