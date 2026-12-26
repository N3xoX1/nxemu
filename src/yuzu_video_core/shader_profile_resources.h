// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <cstring>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

namespace VideoCommon::ShaderProfile {
inline constexpr size_t MaxDecodedResource=512*1024*1024;
inline void ResourceCheck(bool value,const char* reason) {
    if(!value) throw std::runtime_error(reason);
}
inline void CopyMatch(std::span<char> out,size_t& output,size_t distance,size_t length) {
    ResourceCheck(distance && distance<=output && length<=out.size()-output,"Invalid compression backreference");
    const size_t source=output-distance;
    // Copy only initialized bytes, doubling the available repeated pattern each step.
    // Every memcpy is non-overlapping, including distance-one repetitions.
    while(length) {
        const size_t count=std::min(length,output-source);
        std::memcpy(out.data()+output,out.data()+source,count);
        output+=count;length-=count;
    }
}
inline void DecodeYaz0Into(std::string_view raw,std::span<char> out,size_t* consumed=nullptr) {
    ResourceCheck(raw.size()>=16 && raw.substr(0,4)=="Yaz0","Invalid Yaz0 resource");
    const auto byte=[&](size_t pos){ ResourceCheck(pos<raw.size(),"Truncated Yaz0"); return static_cast<unsigned char>(raw[pos]); };
    const size_t full_size=(size_t{byte(4)}<<24)|(size_t{byte(5)}<<16)|(size_t{byte(6)}<<8)|byte(7);
    ResourceCheck(full_size<=MaxDecodedResource,"Yaz0 output too large");
    const size_t size=out.size();
    ResourceCheck(size<=full_size,"Yaz0 prefix outside resource");
    size_t cursor=16,output{};
    while (output<size) {
        const unsigned char flags=byte(cursor++);
        if(flags==0xff) {
            const size_t count=std::min(size_t{8},size-output);
            ResourceCheck(count<=raw.size()-cursor,"Truncated Yaz0 literals");
            std::memcpy(out.data()+output,raw.data()+cursor,count);
            output+=count;cursor+=count;
            continue;
        }
        for (unsigned bit=0;bit<8 && output<size;++bit) {
            if (flags & (128U>>bit)) out[output++]=static_cast<char>(byte(cursor++));
            else {
                const unsigned char a=byte(cursor);
                ++cursor;
                const unsigned char b=byte(cursor);
                ++cursor;
                const size_t distance=((a&15U)<<8)+b+1;
                size_t length=a>>4;
                if (!length) length=byte(cursor++)+18U; else length+=2;
                ResourceCheck(length<=full_size-output,"Invalid Yaz0 backreference");
                CopyMatch(out,output,distance,std::min(length,size-output));
            }
        }
    }
    if(consumed) *consumed=cursor;
}
inline std::string DecodeYaz0(std::string_view raw,size_t prefix=MaxDecodedResource+1) {
    ResourceCheck(raw.size()>=16 && raw.substr(0,4)=="Yaz0","Invalid Yaz0 resource");
    const unsigned char* bytes=reinterpret_cast<const unsigned char*>(raw.data());
    const size_t full_size=(size_t{bytes[4]}<<24)|(size_t{bytes[5]}<<16)|(size_t{bytes[6]}<<8)|bytes[7];
    const size_t size=prefix==MaxDecodedResource+1?full_size:prefix;
    ResourceCheck(full_size<=MaxDecodedResource && size<=full_size,"Yaz0 output bounds");
    std::string out(size,'\0'); DecodeYaz0Into(raw,out); return out;
}
// Decodes one LZ4 block at `output` in `out`, whose earlier bytes matches may reach back to.
// Returns where the decoded bytes end.
inline size_t DecodeLz4Block(std::string_view raw, std::string& out, size_t output) {
    size_t cursor{}; const size_t size=out.size();
    const auto byte=[&](){ ResourceCheck(cursor<raw.size(),"Truncated LZ4"); return static_cast<unsigned char>(raw[cursor++]); };
    const auto length=[&](size_t n){
        if(n==15) { unsigned more; do { more=byte(); n+=more; ResourceCheck(n<=size,"LZ4 length overflow"); } while(more==255); }
        return n;
    };
    while(cursor<raw.size()) {
        const unsigned char token=byte(); const size_t literals=length(token>>4);
        ResourceCheck(literals<=raw.size()-cursor && literals<=size-output,"LZ4 literal bounds");
        std::memcpy(out.data()+output,raw.data()+cursor,literals);cursor+=literals;output+=literals;
        if(cursor==raw.size()) break;
        const unsigned char low=byte(); const size_t distance=low+(size_t{byte()}<<8);
        const size_t count=length(token&15U)+4;
        ResourceCheck(distance && distance<=output && count<=size-output,"LZ4 match bounds");
        char* const to=out.data()+output; const char* const from=to-distance;
        if(distance>=count) std::memcpy(to,from,count);
        else for(size_t done=0;done<count;) { // the match repeats: what is copied doubles
            const size_t step=std::min(distance+done,count-done); std::memcpy(to+done,from,step); done+=step;
        }
        output+=count;
    }
    return output;
}
inline std::string DecodeLz4(std::string_view raw, size_t size) {
    ResourceCheck(size<=MaxDecodedResource,"LZ4 output too large"); std::string out(size,'\0');
    ResourceCheck(DecodeLz4Block(raw,out,0)==size,"LZ4 output size mismatch"); return out;
}
// Whether an LZ4 frame starts here.
inline bool IsLz4Frame(std::string_view raw) { return raw.starts_with(std::string_view{"\x04\x22\x4d\x18",4}); }
inline std::string DecodeLz4Frame(std::string_view raw) {
    constexpr size_t BlockSizes[]{64*1024,256*1024,1024*1024,4*1024*1024};
    const auto get=[&](size_t at){ ResourceCheck(at<=raw.size() && raw.size()-at>=4,"Truncated LZ4 frame"); std::uint32_t v; std::memcpy(&v,raw.data()+at,4); return v; };
    ResourceCheck(IsLz4Frame(raw) && raw.size()>=7,"Not an LZ4 frame");
    const unsigned char flags=static_cast<unsigned char>(raw[4]), descriptor=static_cast<unsigned char>(raw[5]);
    const unsigned block=(descriptor>>4)&7; ResourceCheck((flags>>6)==1 && block>=4 && !(flags&1),"Unknown LZ4 frame");
    size_t at=7+((flags&8)?8:0), output{}; std::string out;
    while(const std::uint32_t stored=get(at)) {
        const size_t size=stored&0x7fffffff; at+=4;
        ResourceCheck(size<=raw.size()-at,"LZ4 frame block bounds");
        ResourceCheck(output<=MaxDecodedResource-BlockSizes[block-4],"LZ4 output too large");
        out.resize(output+BlockSizes[block-4]);
        if(stored>>31) { ResourceCheck(size<=BlockSizes[block-4],"LZ4 frame block size"); std::memcpy(out.data()+output,raw.data()+at,size); output+=size; }
        else output=DecodeLz4Block(raw.substr(at,size),out,output);
        at+=size+((flags&16)?4:0);
    }
    out.resize(output); return out;
}
} // namespace VideoCommon::ShaderProfile
