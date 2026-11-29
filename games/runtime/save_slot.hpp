// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "history.hpp"
#include <array>
#include <mutex>

namespace whj2 {
using SaveParts=std::vector<std::pair<std::string,qlie::Bytes>>;

class SaveSlotReader {
 struct Part {uint64_t offset,size;};
 std::string path,packedPath;
 std::map<std::string,Part> parts;
 mutable std::ifstream file;
 mutable std::mutex cursor;
public:
 explicit SaveSlotReader(std::string prefix,bool backup=false);
 bool packed()const{return !packedPath.empty();}
 bool has(const std::string& part)const;
 qlie::Bytes read(const std::string& part)const;
 const std::string& prefix()const{return path;}
};

struct SavedHistory {
 std::vector<HistoryEntry> entries;
 uint32_t binding=0;
};
struct SharedHistory {
 struct Chunk {std::string id;qlie::Bytes state;};
 qlie::Bytes manifest;
 std::vector<Chunk> chunks;
 uint32_t binding=0;
};
std::string saveSlotFile(const std::string& prefix);
SharedHistory prepareSharedHistory(const std::vector<HistoryEntry>& entries,const uint32_t* legacyBinding=nullptr);
SavedHistory readSavedHistory(const SaveSlotReader& slot);
void publishSaveSlot(const std::string& prefix,SaveParts parts,SharedHistory history,bool legacyOnly=false);
void migrateSaveSlot(const SaveSlotReader& slot,const std::vector<HistoryEntry>& history,uint32_t binding);
void removeSaveSlot(const std::string& prefix);
void collectSaveHistory(const std::string& saveDir);
}
