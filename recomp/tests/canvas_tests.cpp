#include <orfd/canvas.hpp>

#include <algorithm>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
unsigned groups = 0;
void check(bool yes, const char* what) { if (!yes) throw std::runtime_error(what); }
orfd::GemImage image(unsigned w = 4, unsigned h = 3) {
    orfd::GemImage out; out.width = w; out.height = h; out.indices.resize(w*h); return out;
}
void rejects(const std::function<void()>& f) {
    ++groups;
    try { f(); } catch (const std::invalid_argument&) { return; } catch (const std::out_of_range&) { return; }
    throw std::runtime_error("bad drawing input accepted");
}
void tests() {
    ++groups;
    orfd::IndexedCanvas c(image());
    c.fill(-1,-1,3,3,4);
    check(c.image().indices == std::vector<std::uint8_t>({4,4,0,0,4,4,0,0,0,0,0,0}), "fill clip");
    c.fill(std::numeric_limits<std::int32_t>::min(),0,std::numeric_limits<std::uint32_t>::max(),1,2);
    check(c.image().indices[3] == 2, "wide fill avoids coordinate overflow");
    c.fill(std::numeric_limits<std::int32_t>::max(),0,100,3,1);
    c.fill(0,std::numeric_limits<std::int32_t>::min(),4,1,1);
    c.fill(0,0,0,100,1);
    const auto saved = c.image().indices;
    c.fill(-10,-10,1,1,1); check(c.image().indices == saved, "offscreen no write");
    rejects([&]{ c.fill(0,0,1,1,16); });
    auto src = image(2,2); src.indices = {1,14,2,3};src.transparent = 14;src.palette[1] = {9,8,7};
    c.blit(src,{0,0,2,2},1,1);
    check(c.image().indices[5] == 1 && c.image().indices[6] == 0 && c.image().indices[9] == 2 && c.image().indices[10] == 3,"transparent blit");
    check(c.image().palette[1].r==0,"shared palette is retained");
    c.blit(src,{0,0,2,2},-1,-1,false);check(c.image().indices[0]==3,"negative destination blit");
    c.blit(src,{1,0,1,1},0,0,false);check(c.image().indices[0]==14,"forced opaque copy");
    c.blit(src,{2,2,0,0},0,0);
    rejects([&]{ c.blit(src,{1,0,2,1},0,0); });
    rejects([&]{ c.blit(src,{0,3,0,0},0,0); });
    rejects([&]{ c.blit(c.image(),{0,0,1,1},1,1); });
    src.indices[0]=16;rejects([&]{ c.blit(src,{0,0,1,1},0,0); });
    c.mono({0xa0,0x50},4,2,0,0,15);
    check(c.image().indices[0]==15&&c.image().indices[2]==15&&c.image().indices[5]==15&&c.image().indices[7]==15,"MSB mono and stride");
    c.mono({0x01,0x80},9,1,-7,2,7);
    check(c.image().indices[8]==7&&c.image().indices[9]==7,"9-pixel mono negative clip");
    c.mono({},0,2,0,0,0);
    rejects([&]{c.mono({0},9,1,0,0,0);});
    rejects([&]{c.mono({0},1,1,0,0,16);});
    rejects([&]{c.mono({},std::numeric_limits<unsigned>::max(),1,0,0,0);});
    auto bad=image();bad.indices.pop_back();rejects([&]{orfd::IndexedCanvas x(bad);});
    bad=image();bad.transparent=16;rejects([&]{orfd::IndexedCanvas x(bad);});
    bad=image();bad.palette[0].r=16;rejects([&]{orfd::IndexedCanvas x(bad);});
    bad=image();bad.width=0;rejects([&]{orfd::IndexedCanvas x(bad);});
    bad=image();bad.width=65535;bad.height=65535;rejects([&]{orfd::IndexedCanvas x(bad);});
    c.fill(0,0,4,3,2);c.checker(0,0,4,3,8);
    check(c.image().indices==std::vector<std::uint8_t>({8,2,8,2,2,8,2,8,8,2,8,2}),"checker retains unmasked original");
    c.replace_color(-1,-1,3,3,8,13);
    check(c.image().indices[0]==13&&c.image().indices[5]==13&&c.image().indices[2]==8&&c.image().indices[1]==2,"sampled-color clipped substitution");
    rejects([&]{c.checker(0,0,1,1,16);});rejects([&]{c.replace_color(0,0,1,1,16,0);});rejects([&]{c.replace_color(0,0,1,1,0,16);});
    const auto result=std::move(c).finish();check(result.width==4&&result.height==3,"own result");
    ++groups;
    // Deterministic clipping oracle over extreme and near-edge coordinates.
    for (const auto x : {-2147483647,-10,-1,0,3,4,2147483647})
        for (const auto y : {-2147483647,-3,-1,0,2,3,2147483647}) {
            orfd::IndexedCanvas target(image());target.fill(x,y,3,2,5);
            for(std::int64_t py=0;py<3;++py)for(std::int64_t px=0;px<4;++px) {
                const bool in=px>=x&&px<static_cast<std::int64_t>(x)+3&&py>=y&&py<static_cast<std::int64_t>(y)+2;
                check(target.image().indices[static_cast<std::size_t>(py*4+px)]==(in?5:0),"clip oracle");
            }
        }
}
} // namespace
int main() {try {tests();std::cout<<"PASS "<<groups<<" canvas groups (49 clipping oracle cases)\n";return 0;}
catch(const std::exception& e){std::cerr<<"FAIL: "<<e.what()<<'\n';return 1;}}
