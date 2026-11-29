// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "state_io.hpp"
#include <utility>

namespace whj2 {
struct HistoryEntry {
 std::string speaker,text,voice;
};

inline qlie::Bytes saveHistory(const std::vector<HistoryEntry>&entries,size_t start,size_t count){
 StateWriter writer;
 writer.str("WHJ2-history-2");
 writer.n(count);
 for(size_t i=start;i<start+count;++i){
  const auto& entry=entries[i];
  writer.str(entry.speaker);
  writer.str(entry.text);
  writer.str(entry.voice);
 }
 return writer.bytes;
}
inline qlie::Bytes saveHistory(const std::vector<HistoryEntry>& entries){return saveHistory(entries,0,entries.size());}

inline void appendHistory(const qlie::Bytes&bytes,std::vector<HistoryEntry>& entries,size_t expected=0){
 StateReader reader{bytes};
 const auto version=reader.str();
 const bool hasVoice=version=="WHJ2-history-2";
 if(!hasVoice&&version!="WHJ2-history-1")throw std::runtime_error("History version");
 const auto count=reader.n();
 if((expected&&count!=expected)||count>(bytes.size()-reader.p)/(hasVoice?24:16))
  throw std::runtime_error("Invalid history entry count");
 for(uint64_t i=0;i<count;i++){
  HistoryEntry entry;
  entry.speaker=reader.str();
  entry.text=reader.str();
  if(hasVoice)entry.voice=reader.str();
  entries.push_back(std::move(entry));
 }
 reader.end();
}
inline std::vector<HistoryEntry> restoreHistory(const qlie::Bytes&bytes){
 std::vector<HistoryEntry> entries;
 appendHistory(bytes,entries);
 return entries;
}
}
