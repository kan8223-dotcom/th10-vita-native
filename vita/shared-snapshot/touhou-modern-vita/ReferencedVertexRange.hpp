#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
namespace touhou::staging {
// One contiguous enclosure, not a reordered/compacted mesh. A pass retains
// exactly its original bytes, topology and vertex order after subtracting first.
struct ReferencedVertexRange {
    std::uint32_t first=std::numeric_limits<std::uint32_t>::max(),end=0;
    bool add(std::uint32_t start,std::uint32_t count,std::uint32_t limit){
        if(start>limit||count>limit-start)return false;
        if(count){first=std::min(first,start);end=std::max(end,start+count);}
        return true;
    }
    bool used()const{return first<end;}
    std::uint32_t count()const{return used()?end-first:0;}
};
}
