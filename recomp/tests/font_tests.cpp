#include <orfd/font.hpp>

#include <algorithm>
#include <functional>
#include <iostream>
#include <stdexcept>

namespace {
using Code=orfd::FontErrorCode;
unsigned groups=0;
void check(bool yes,const char* s){if(!yes)throw std::runtime_error(s);}
void expect(Code c,const std::function<void()>& f){++groups;try{f();}catch(const orfd::FontError& e){check(e.code()==c,"wrong font error");return;}throw std::runtime_error("font error missing");}
void tests(){
    expect(Code::invalid_size,[]{(void)orfd::BitmapFont::from_bytes({});});
    expect(Code::invalid_size,[]{(void)orfd::BitmapFont::from_bytes(std::vector<std::uint8_t>(419849));});
    expect(Code::invalid_size,[]{(void)orfd::BitmapFont::from_bytes(std::vector<std::uint8_t>(419851));});
    std::vector<std::uint8_t> bytes(orfd::BitmapFont::resource_size);
    for(std::size_t i=0;i<bytes.size();++i)bytes[i]=static_cast<std::uint8_t>((i*17+3)&255);
    auto font=orfd::BitmapFont::from_bytes(bytes);
    ++groups;
    // Independent boundary vectors for the original four double-byte ranges.
    for(const auto code:{0xa140,0xa3bf,0xa440,0xc67e,0xc940,0xf9fe,0xc6a1,0xc8d3,0x20,0x7e}){
        const auto off=orfd::BitmapFont::glyph_offset(static_cast<std::uint16_t>(code));
        const auto glyph=font.glyph(static_cast<std::uint16_t>(code));
        check(glyph.height==15&&glyph.width==(code<128?8U:16U),"glyph dimensions");
        check(glyph.bitmap.size()==(code<128?15U:30U),"glyph byte count");
        check(std::equal(glyph.bitmap.begin(),glyph.bitmap.end(),bytes.begin()+static_cast<std::ptrdiff_t>(off)),"glyph rows preserve MSB order");
    }
    check(orfd::BitmapFont::glyph_offset(0xa440)==0,"first common");
    check(orfd::BitmapFont::glyph_offset(0xa47e)==62*30,"low trail last");
    check(orfd::BitmapFont::glyph_offset(0xa4a1)==63*30,"high trail first");
    check(orfd::BitmapFont::glyph_offset(0xa540)==157*30,"next lead");
    check(orfd::BitmapFont::glyph_offset(0xc940)==0x278ee,"rare base");
    check(orfd::BitmapFont::glyph_offset(0xa140)==0x5fe74,"symbol base");
    check(orfd::BitmapFont::glyph_offset(0xc6a1)==0x635e2+63*30,"extension base retains column");
    check(orfd::BitmapFont::glyph_offset(0xc8d3)==419820,"last real full extension glyph");
    check(orfd::BitmapFont::glyph_offset('A')==0x62e44+'A'*15,"ascii offset");
    check(font.parse_plain_text({'A',0xa4,0x40,' '})==std::vector<std::uint16_t>({'A',0xa440,' '}),"mixed text bytes");
    check(font.parse_plain_text({}).empty(),"empty text");
    check(font.parse_field_text({0xfe,0xa8,0xa4,0x40})==std::vector<std::uint16_t>({0xa140,0xa440}),"FIELD4be2 source-backed fallback for out-of-range double byte");
    expect(Code::unsupported_code,[&]{(void)font.parse_field_text({0xc8,0xd4});});
    expect(Code::truncated_text,[&]{(void)font.parse_field_text({0xfe});});
    expect(Code::truncated_text,[&]{(void)font.parse_plain_text({0xa4});});
    expect(Code::unsupported_code,[&]{(void)font.parse_plain_text({0xa4,0x7f});});
    expect(Code::unsupported_code,[&]{(void)font.parse_plain_text({0});});
    expect(Code::unsupported_code,[&]{(void)font.parse_plain_text({0x1b});});
    expect(Code::limit_exceeded,[&]{(void)font.parse_plain_text(std::vector<std::uint8_t>(4097,'A'));});
    for(const auto code:{0x1f,0x7f,0x80,0xa13f,0xa17f,0xa1a0,0xa1ff,0xa3c0,0xc67f,0xc6a0,0xc8d4,0xc8fe,0xc93f,0xf9ff,0xffff})
        expect(Code::unsupported_code,[&]{(void)font.glyph(static_cast<std::uint16_t>(code));});
    ++groups;
    std::size_t supported=0;
    for(unsigned code=0;code<=65535;++code){
        try{
            const auto glyph=font.glyph(static_cast<std::uint16_t>(code));
            const auto offset=orfd::BitmapFont::glyph_offset(static_cast<std::uint16_t>(code));
            check(offset+glyph.bitmap.size()<=bytes.size(),"exhaustive glyph range");++supported;
        }catch(const orfd::FontError& e){check(e.code()==Code::unsupported_code,"exhaustive wrong exception");}
    }
    std::cout<<"supported original codes: "<<supported<<'\n';
}
} // namespace
int main(){try{tests();std::cout<<"PASS "<<groups<<" font groups; all 65536 codes checked\n";return 0;}
catch(const std::exception& e){std::cerr<<"FAIL: "<<e.what()<<'\n';return 1;}}
