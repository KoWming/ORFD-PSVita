#include <orfd/gem.hpp>

#include <algorithm>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using Bytes = std::vector<std::uint8_t>;
using Tuple = std::array<std::uint8_t, 4>;
using Code = orfd::GemErrorCode;
unsigned groups = 0;
void check(bool yes, const char* why) { if (!yes) throw std::runtime_error(why); }
void le16(Bytes& b, std::size_t p, unsigned n) { b.at(p) = static_cast<std::uint8_t>(n); b.at(p+1) = static_cast<std::uint8_t>(n >> 8U); }
void le32(Bytes& b, std::size_t p, std::uint32_t n) { for (unsigned i=0;i<4;++i) b.at(p+i)=static_cast<std::uint8_t>(n>>(8U*i)); }
Bytes fixture(unsigned stride, unsigned height, std::vector<Tuple> tuples, Bytes commands) {
    Bytes b(41, 0); b[0]='G';b[1]='e';b[2]='m';b[3]=2;b[4]=4;
    le16(b,6,0xffff);le16(b,8,stride);le16(b,10,height);
    b[16]=0x31;b[17]=0x24;b[18]=0x56;
    for (const auto t:tuples) b.insert(b.end(),t.begin(),t.end());
    le32(b,12,static_cast<std::uint32_t>(b.size()));
    b.insert(b.end(),commands.begin(),commands.end()); return b;
}
Bytes minimal() { return fixture(1,1,{{0x80,0x40,0x20,0x10}},{0,0}); }
void expect(Code c,const std::function<void()>& f) {
    ++groups;
    try { f(); } catch(const orfd::GemError& e) {
        if(e.code()==c) return;
        throw std::runtime_error(std::string("wrong error ")+orfd::gem_error_code_name(e.code())+": "+e.what());
    }
    throw std::runtime_error("missing expected GemError");
}
void success() {
    ++groups;
    auto image=orfd::decode_gem(minimal());
    check(image.width==8&&image.height==1&&image.tuple_count==1&&image.writes==1,"minimal metadata");
    check(image.indices==Bytes({1,2,4,8,0,0,0,0}),"plane bit order/MSB");
    check(image.palette[0].r==1&&image.palette[0].g==2&&image.palette[0].b==3,"palette first");
    check(image.palette[1].r==5&&image.palette[1].g==6&&image.palette[1].b==4,"palette second");
    check(image.rgb()[0]==81&&image.rgb()[1]==97&&image.rgb()[2]==65,"DOS DAC bit expansion");
    check(image.rgb(orfd::GemColorMode::full_range_rgb4)[0]==85,"full range explicit");
    for(std::size_t i=0;i<8;++i) check(image.opaque(i),"opaque ffff");
    auto b=minimal();le16(b,6,1);image=orfd::decode_gem(b);
    check(!image.opaque(0)&&image.opaque(1),"transparent index");
    // Run lengths: inline small, high/low extended, and explicit BE16.
    for(const Bytes& commands:{Bytes{0x41,0,0},Bytes{0x60,0x01,0,0},Bytes{0x40,0,1,0,0}}) {
        image=orfd::decode_gem(fixture(1,2,{{255,0,0,0}},commands));
        check(image.indices==Bytes(16,1),"count encodings");
    }
    // Column-major byte-cell stream converts to row-major pixels.
    image=orfd::decode_gem(fixture(2,2,{{255,0,0,0},{0,255,0,0},{0,0,255,0}}, {0x0b,0}));
    check(image.indices[0]==1&&image.indices[8]==2&&image.indices[16]==1&&image.indices[24]==4,"column traversal");
    // Jump command plus record reset/anchor covers alternating cells.
    image=orfd::decode_gem(fixture(1,4,{{255,0,0,0},{0,255,0,0}}, {0x82,0,0x81,0x82,0,0}));
    check(image.indices[0]==1&&image.indices[8]==2&&image.indices[16]==1&&image.indices[24]==2,"jump anchor");
    image=orfd::decode_gem(fixture(1,5,{{255,0,0,0},{0,255,0,0}}, {0x22,0,0x81,0x21,0,0}));
    check(image.indices[32]==1&&image.indices[24]==2,"step two");
    image=orfd::decode_gem(fixture(1,8,{{255,0,0,0},{0,255,0,0},{0,0,255,0},{0,0,0,255}},
        {0x11,0,0x81,0x11,0,0x81,0x11,0,0x81,0x11,0,0}));
    check(image.indices[0]==1&&image.indices[8]==2&&image.indices[16]==4&&image.indices[24]==8&&image.indices[56]==8,"step four/reset");
    // A nonempty raw comment is allowed but never interpreted as a path/string encoding.
    b=minimal();b.insert(b.begin()+40,{'A','B','C'});le32(b,12,48);
    check(orfd::decode_gem(b).comment=="ABC","comment");
}
void errors() {
    for(std::size_t n=0;n<41;++n) expect(Code::truncated,[n]{ (void)orfd::decode_gem(Bytes(n)); });
    auto change=[&](std::size_t p,std::uint8_t value,Code c){auto b=minimal();b[p]=value;expect(c,[&]{(void)orfd::decode_gem(b);});};
    change(0,'X',Code::unsupported);change(3,3,Code::unsupported);change(4,3,Code::unsupported);change(5,1,Code::unsupported);
    change(6,16,Code::unsupported);change(8,0,Code::invalid_header);change(10,0,Code::invalid_header);
    change(12,0,Code::invalid_header);change(12,255,Code::invalid_header);
    change(40,'A',Code::invalid_header); // Finds a tuple NUL later; dictionary then misaligned.
    auto b=minimal();b.pop_back();expect(Code::truncated,[&]{(void)orfd::decode_gem(b);});
    b=minimal();b.push_back(0);expect(Code::invalid_stream,[&]{(void)orfd::decode_gem(b);});
    expect(Code::invalid_stream,[]{(void)orfd::decode_gem(fixture(1,1,{{0,0,0,0},{1,1,1,1}},{0,0}));});
    expect(Code::incomplete_image,[]{(void)orfd::decode_gem(fixture(1,2,{{0,0,0,0}},{0,0}));});
    expect(Code::out_of_bounds,[]{(void)orfd::decode_gem(fixture(1,1,{{0,0,0,0}},{0x81,0,0}));});
    expect(Code::duplicate_position,[]{(void)orfd::decode_gem(fixture(1,4,{{0,0,0,0},{1,1,1,1}},{0x82,0,0x82,0,0}));});
    expect(Code::invalid_stream,[]{(void)orfd::decode_gem(fixture(1,2,{{0,0,0,0}},{0x40,0,0,0,0}));});
    expect(Code::unsupported,[]{(void)orfd::decode_gem(fixture(1,1,{{0,0,0,0}},{4,0,0}));});
    expect(Code::truncated,[]{(void)orfd::decode_gem(fixture(1,2,{{0,0,0,0}},{0x40,0}));});
    expect(Code::truncated,[]{(void)orfd::decode_gem(fixture(1,2,{{0,0,0,0}},{0x60}));});
    expect(Code::invalid_stream,[]{(void)orfd::decode_gem(fixture(1,4,{{0,0,0,0}},{0x0b,0}));});
    auto limits=orfd::GemLimits{};limits.max_input_bytes=1;
    expect(Code::limit_exceeded,[&]{(void)orfd::decode_gem(minimal(),limits);});
    limits={};limits.max_width=7;expect(Code::limit_exceeded,[&]{(void)orfd::decode_gem(minimal(),limits);});
    limits={};limits.max_height=0;expect(Code::limit_exceeded,[&]{(void)orfd::decode_gem(minimal(),limits);});
    limits={};limits.max_pixels=7;expect(Code::limit_exceeded,[&]{(void)orfd::decode_gem(minimal(),limits);});
    limits={};limits.max_commands=0;expect(Code::limit_exceeded,[&]{(void)orfd::decode_gem(minimal(),limits);});
    for(std::size_t n=41;n<minimal().size();++n) {
        auto truncated=minimal();truncated.resize(n);++groups;
        try {(void)orfd::decode_gem(truncated);throw std::runtime_error("truncation accepted");} catch(const orfd::GemError&) {}
    }
}
void fuzz() {
    std::uint32_t rng=0x12345678;
    auto next=[&]{rng=rng*1664525U+1013904223U;return rng;};
    for(unsigned i=0;i<5000;++i){
        auto b=minimal();
        for(unsigned j=0;j<1+i%4;++j)b[next()%b.size()]=static_cast<std::uint8_t>(next());
        try {
            const auto image=orfd::decode_gem(b);
            check(image.indices.size()==static_cast<std::size_t>(image.width)*image.height,"fuzz dimensions");
            check(std::all_of(image.indices.begin(),image.indices.end(),[](auto x){return x<16;}),"fuzz indices");
        } catch(const orfd::GemError&) {}
    }
    ++groups;
}
} // namespace
int main(){try{success();errors();fuzz();std::cout<<"PASS "<<groups<<" GEM groups; 5000 bounded mutations\n";return 0;}
catch(const std::exception& e){std::cerr<<"FAIL after "<<groups<<" groups: "<<e.what()<<'\n';return 1;}}
