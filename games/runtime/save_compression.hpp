// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "state_io.hpp"
#include <iterator>
#include <zlib.h>

namespace whj2 {
inline constexpr uint8_t saveDeflateMagic[]={'Q','L','Z',1};
inline constexpr size_t saveDeflateLimit=64u*1024*1024;

inline qlie::Bytes compressSaveState(qlie::Bytes plain){
 if(plain.size()<256||plain.size()>saveDeflateLimit)return plain;
 StateWriter encoded;
 encoded.bytes.assign(std::begin(saveDeflateMagic),std::end(saveDeflateMagic));
 encoded.n(plain.size());
 const auto offset=encoded.bytes.size();
 auto size=compressBound(plain.size());
 encoded.bytes.resize(offset+size);
 const auto result=compress2(encoded.bytes.data()+offset,&size,plain.data(),plain.size(),Z_DEFAULT_COMPRESSION);
 if(result!=Z_OK||offset+size>=plain.size())return plain;
 encoded.bytes.resize(offset+size);
 return std::move(encoded.bytes);
}

inline qlie::Bytes decompressSaveState(qlie::Bytes stored){
 if(stored.size()<sizeof(saveDeflateMagic)||
    std::memcmp(stored.data(),saveDeflateMagic,sizeof(saveDeflateMagic))!=0)return stored;
 StateReader header{stored,sizeof(saveDeflateMagic)};
 const auto expected=header.n();
 if(!expected||expected>saveDeflateLimit||stored.size()>=expected)throw std::runtime_error("Invalid compressed save size");
 qlie::Bytes plain(expected);
 uLongf size=plain.size();
 uLong input=stored.size()-header.p;
 if(uncompress2(plain.data(),&size,stored.data()+header.p,&input)!=Z_OK||
    size!=expected||input!=stored.size()-header.p)
  throw std::runtime_error("Invalid compressed save payload");
 return plain;
}
}
