// SPDX-License-Identifier: GPL-2.0-or-later
#include "save_slot.hpp"
#include "diagnostics.h"
#include "save_compression.hpp"
#include "switch_storage.hpp"
#include <algorithm>
#include <filesystem>
#include <set>
#ifdef __APPLE__
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif
extern "C" {
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}

namespace whj2 {
namespace {
namespace fs=std::filesystem;
constexpr char SlotMagic[]="QLS1",HistoryMagic[]="QLH1";
constexpr size_t HistoryChunkRows=512,HashLength=64;
constexpr std::string_view ChunkPrefix="h-",ChunkAlphabet="abcdefghijklmnopqrstuvwxyz234567";
constexpr size_t ChunkNameLength=ChunkPrefix.size()+(HashLength*4+4)/5;
static_assert(ChunkNameLength+sizeof(".tmp")<=0x40);
constexpr std::array<const char*,15> Names{{".story",".text",".name",".images",".transition",".flow",
 ".message",".auto",".choice",".audio",".mixer",".history",".checkpoints",".thumbnail",".sequence"}};
constexpr std::string_view Caption=".caption";
constexpr size_t PartCount=Names.size()+1;
std::mutex storeMutex;
std::string partName(size_t id){return id==Names.size()?std::string(Caption):Names.at(id);}
size_t partId(std::string_view name){
 if(name==Caption)return Names.size();
 const auto it=std::find(Names.begin(),Names.end(),name);
 if(it==Names.end())throw std::runtime_error("Unknown save component");
 return size_t(it-Names.begin());
}

// All writes and collection share this lock, including the choice-backup worker.
class StoreLock {
 std::unique_lock<std::mutex> lock{storeMutex};
#ifdef __APPLE__
 int fd=-1;
#endif
public:
 explicit StoreLock(const fs::path& root){
#ifdef __APPLE__
  fd=::open((root/".save-lock").c_str(),O_CREAT|O_RDWR,0600);
  if(fd<0)throw std::runtime_error("Cannot open save directory lock");
  if(flock(fd,LOCK_EX)<0){close(fd);throw std::runtime_error("Cannot lock save directory");}
#else
  (void)root;
#endif
 }
 ~StoreLock(){
#ifdef __APPLE__
  close(fd);
#endif
 }
};

uint64_t readNumber(std::ifstream& file){
 std::array<uint8_t,8> b{};
 if(!file.read(reinterpret_cast<char*>(b.data()),b.size()))throw std::runtime_error("Truncated save index");
 uint64_t result=0;
 for(unsigned i=0;i<b.size();++i)result|=uint64_t(b[i])<<(8*i);
 return result;
}
std::string digest(const qlie::Bytes& data){
 std::unique_ptr<AVSHA,decltype(&av_free)> ctx(av_sha_alloc(),av_free);
 if(!ctx||av_sha_init(ctx.get(),256))throw std::runtime_error("Cannot initialize save hash");
 av_sha_update(ctx.get(),data.data(),data.size());
 std::array<uint8_t,32> bytes{};av_sha_final(ctx.get(),bytes.data());
 const char* hex="0123456789abcdef";
 std::string id;id.reserve(HashLength);
 for(uint8_t v:bytes){id+=hex[v>>4];id+=hex[v&15];}
 return id;
}
bool isDigest(std::string_view name){
 return name.size()==HashLength&&name.find_first_not_of("0123456789abcdef")==name.npos;
}
// SaveData has a 0x40-byte name field. Encode the full SHA-256 in lowercase
// base32 for filenames, including room for the staging suffix and terminator.
std::string historyChunkName(std::string_view id){
 std::string name(ChunkPrefix);name.reserve(ChunkNameLength);
 uint32_t bits=0;unsigned pending=0;
 for(char digit:id){
  bits=(bits<<4)|unsigned(digit<='9'?digit-'0':digit-'a'+10);
  pending+=4;
  if(pending>=5){
   pending-=5;
   name+=ChunkAlphabet[(bits>>pending)&31];
  }
 }
 if(pending)name+=ChunkAlphabet[(bits<<(5-pending))&31];
 return name;
}
bool isChunkName(std::string_view name){
 return isDigest(name)||(name.size()==ChunkNameLength&&name.substr(0,ChunkPrefix.size())==ChunkPrefix&&
                        name.substr(ChunkPrefix.size()).find_first_not_of(ChunkAlphabet)==name.npos);
}
bool hasMarker(const qlie::Bytes& data,const char* marker){return data.size()>=4&&std::memcmp(data.data(),marker,4)==0;}
fs::path historyDirectory(const fs::path& root){return root/"history-chunks";}

struct HistoryManifest {
 std::vector<std::string> ids;
 qlie::Bytes tail;
 uint32_t binding=0;
 explicit HistoryManifest(const qlie::Bytes& data){
  if(!hasMarker(data,HistoryMagic))throw std::runtime_error("Invalid shared history index");
  StateReader reader{data,4};
  const auto count=reader.n();
  const auto bindingValue=reader.n();
  if(bindingValue>UINT32_MAX||count>(data.size()-reader.p)/HashLength)throw std::runtime_error("Invalid shared history index");
  binding=uint32_t(bindingValue);
  ids.reserve(count);
  for(uint64_t i=0;i<count;++i){
   std::string id(reinterpret_cast<const char*>(data.data()+reader.p),HashLength);
   if(!isDigest(id))throw std::runtime_error("Invalid shared history key");
   reader.p+=HashLength;ids.push_back(std::move(id));
  }
  tail=reader.blob();reader.end();
 }
};

std::string previousPath(const std::string& prefix){return prefix+".sav.previous";}
void removeLegacy(const std::string& prefix){
 for(size_t i=0;i<PartCount;++i)fs::remove(prefix+partName(i));
}
void collectUnused(const fs::path& root){
 const auto folder=historyDirectory(root);
 if(!fs::is_directory(folder))return;
 std::set<std::string> referenced;
 constexpr std::string_view suffix=".sav",backup=".sav.previous";
 for(const auto& item:fs::directory_iterator(root)){
  auto name=item.path().string();
  const auto ends=[&](std::string_view ext){return name.size()>ext.size()&&
      name.compare(name.size()-ext.size(),ext.size(),ext)==0;};
  if(!ends(suffix)&&!ends(backup))continue;
  // A backup may be the only surviving slot after an interrupted replace.
  const auto prefix=name.substr(0,name.size()-(ends(backup)?backup.size():suffix.size()));
  SaveSlotReader slot(prefix,ends(backup));
  if(slot.has(".history")){
   HistoryManifest history(slot.read(".history"));
   for(const auto& id:history.ids){
    referenced.insert(historyChunkName(id));
    referenced.insert(id);
   }
  }
 }
 bool removed=false;
 for(const auto& item:fs::directory_iterator(folder)){
  const auto name=item.path().filename().string();
  if((isChunkName(name)&&!referenced.count(name))||
     (item.path().extension()==".tmp"&&isChunkName(item.path().stem().string())))
   removed|=fs::remove(item.path());
 }
 if(removed)commitSavePath((root/"history-chunks").string());
}
void cleanup(const fs::path& root){
 try{collectUnused(root);}
 catch(const std::exception& e){QLIE_LOGF("SAVE history cleanup deferred: %s\n",e.what());}
}

qlie::Bytes packSlot(const SaveParts& parts){
 StateWriter output;
 output.bytes.assign(SlotMagic,SlotMagic+4);
 output.n(parts.size());
 std::array<bool,PartCount> seen{};
 size_t size=4+8+parts.size()*16;
 for(const auto& part:parts){
  const auto id=partId(part.first);
  if(seen[id])throw std::runtime_error("Duplicate save component");
  seen[id]=true;output.n(id);output.n(part.second.size());size+=part.second.size();
 }
 if(!seen[0])throw std::runtime_error("Missing story in save");
 output.bytes.reserve(size);
 for(const auto& part:parts)output.bytes.insert(output.bytes.end(),part.second.begin(),part.second.end());
 return std::move(output.bytes);
}
}

std::string saveSlotFile(const std::string& prefix){
 if(fs::exists(prefix+".sav"))return prefix+".sav";
 if(fs::exists(previousPath(prefix)))return previousPath(prefix);
 return prefix+".story";
}

SaveSlotReader::SaveSlotReader(std::string prefix,bool backup):path(std::move(prefix)){
 const auto selected=backup?previousPath(path):saveSlotFile(path);
 if(selected==path+".story")return;
 packedPath=selected;
 file.open(packedPath,std::ios::binary|std::ios::ate);
 if(!file)throw std::runtime_error("Cannot open packed save");
 const auto size=file.tellg();
 file.seekg(0);
 char magic[4];
 if(!file.read(magic,sizeof(magic))||std::memcmp(magic,SlotMagic,4))throw std::runtime_error("Packed save version");
 const auto count=readNumber(file);
 if(size<0||count>PartCount)throw std::runtime_error("Invalid packed save index");
 uint64_t offset=4+8+count*16,limit=uint64_t(size);
 if(offset>limit)throw std::runtime_error("Truncated save index");
 for(uint64_t i=0;i<count;++i){
  const auto id=readNumber(file),length=readNumber(file);
  if(id>=PartCount||length>limit-offset||!parts.emplace(partName(id),Part{offset,length}).second)
   throw std::runtime_error("Invalid packed save component");
  offset+=length;
 }
 if(offset!=limit||!parts.count(".story"))throw std::runtime_error("Invalid packed save size");
}
bool SaveSlotReader::has(const std::string& part)const{
 return packed()?parts.count(part)!=0:fs::is_regular_file(path+part);
}
qlie::Bytes SaveSlotReader::read(const std::string& part)const{
 if(!packed())return qlie::file(path+part);
 const auto found=parts.find(part);
 if(found==parts.end())throw std::runtime_error("Missing save component "+part);
 const auto& entry=found->second;
 qlie::Bytes data(entry.size);
 std::lock_guard lock(cursor);
 file.clear();file.seekg(entry.offset);
 if(!file.read(reinterpret_cast<char*>(data.data()),data.size()))throw std::runtime_error("Truncated packed save component");
 return data;
}

SharedHistory prepareSharedHistory(const std::vector<HistoryEntry>& entries,const uint32_t* legacyBinding){
 SharedHistory result;
 StateWriter manifest;
 manifest.bytes.assign(HistoryMagic,HistoryMagic+4);
 const size_t count=entries.size()/HistoryChunkRows;
 manifest.n(count);manifest.n(0);
 result.chunks.reserve(count);
 for(size_t i=0;i<count;++i){
  auto state=saveHistory(entries,i*HistoryChunkRows,HistoryChunkRows);
  auto id=digest(state);
  manifest.bytes.insert(manifest.bytes.end(),id.begin(),id.end());
  result.chunks.push_back({std::move(id),std::move(state)});
 }
 manifest.blob(compressSaveState(saveHistory(entries,count*HistoryChunkRows,entries.size()%HistoryChunkRows)));
 result.binding=legacyBinding?*legacyBinding:qlie::hash(manifest.bytes);
 for(unsigned i=0;i<4;++i)manifest.bytes[12+i]=uint8_t(result.binding>>(8*i));
 result.manifest=std::move(manifest.bytes);
 return result;
}

SavedHistory readSavedHistory(const SaveSlotReader& slot){
 if(!slot.has(".history"))return {};
 auto stored=slot.read(".history");
 if(!slot.packed()){
  const auto binding=qlie::hash(stored);
  return {restoreHistory(decompressSaveState(std::move(stored))),binding};
 }
 const HistoryManifest manifest(stored);
 const auto root=fs::path(slot.prefix()).parent_path();
 StoreLock lock(root);
 SavedHistory result;
 result.binding=manifest.binding;
 const auto chunks=historyDirectory(root);
 for(const auto& id:manifest.ids){
  auto path=chunks/historyChunkName(id);
  if(!fs::is_regular_file(path))path=chunks/id;
  auto state=decompressSaveState(qlie::file(path.string()));
  if(digest(state)!=id)throw std::runtime_error("Shared history checksum mismatch");
  appendHistory(state,result.entries,HistoryChunkRows);
 }
 appendHistory(decompressSaveState(manifest.tail),result.entries);
 return result;
}

void publishSaveSlot(const std::string& prefix,SaveParts parts,SharedHistory history,bool legacyOnly){
 const auto root=fs::path(prefix).parent_path();
 fs::create_directories(root);
 StoreLock lock(root);
 const std::string live=prefix+".sav",previous=previousPath(prefix),temp=prefix+".sav.tmp";
 if(legacyOnly&&saveSlotFile(prefix)!=prefix+".story")return;
 if(fs::exists(previous)&&!fs::exists(live))fs::rename(previous,live);
 bool prune=fs::exists(previous);
 if(fs::exists(live)){
  try{
   const auto old=HistoryManifest(SaveSlotReader(prefix).read(".history"));
   std::set<std::string> next;
   for(const auto& chunk:history.chunks)next.insert(chunk.id);
   prune|=std::any_of(old.ids.begin(),old.ids.end(),[&](const auto& id){return !next.count(id);});
  }catch(const std::exception&){prune=true;}
 }
 parts.emplace_back(".history",std::move(history.manifest));
 const auto packed=packSlot(parts);
 const auto chunks=historyDirectory(root);
 std::vector<fs::path> created;
 bool backedUp=false,published=false;
 try{
  if(!history.chunks.empty())fs::create_directories(chunks);
  for(auto& chunk:history.chunks){
   const auto path=chunks/historyChunkName(chunk.id);
   if(fs::is_regular_file(path))continue;
   const auto staged=path.string()+".tmp";
   qlie::write_uncommitted_file(staged,compressSaveState(std::move(chunk.state)));
   fs::rename(staged,path);
   created.push_back(path);
  }
  qlie::write_uncommitted_file(temp,packed);
  fs::remove(previous);
  if(fs::exists(live)){fs::rename(live,previous);backedUp=true;}
  fs::rename(temp,live);published=true;
  commitSavePath(prefix);
 }catch(...){
  try{
   if(published)fs::remove(live);
   if(backedUp)fs::rename(previous,live);
   fs::remove(temp);
   for(const auto& chunk:created)fs::remove(chunk);
   commitSavePath(prefix);
  }catch(const std::exception& e){QLIE_LOGF("SAVE rollback failed: %s\n",e.what());}
  throw;
 }
 // Reclaim old files only after the replacement can be loaded independently.
 try{fs::remove(previous);removeLegacy(prefix);commitSavePath(prefix);}
 catch(const std::exception& e){QLIE_LOGF("SAVE cleanup deferred: %s\n",e.what());}
 if(prune)cleanup(root);
}
void migrateSaveSlot(const SaveSlotReader& slot,const std::vector<HistoryEntry>& history,uint32_t binding){
 if(slot.packed())return;
 SaveParts parts;
 for(size_t i=0;i<PartCount;++i){
  auto name=partName(i);
  if(name!=".history"&&slot.has(name))parts.emplace_back(name,slot.read(name));
 }
 publishSaveSlot(slot.prefix(),std::move(parts),prepareSharedHistory(history,&binding),true);
}
void removeSaveSlot(const std::string& prefix){
 const auto root=fs::path(prefix).parent_path();
 StoreLock lock(root);
 removeLegacy(prefix);
 fs::remove(previousPath(prefix));
 fs::remove(prefix+".sav");
 commitSavePath(prefix);
 cleanup(root);
}
void collectSaveHistory(const std::string& saveDir){
 if(!fs::is_directory(historyDirectory(saveDir)))return;
 try{StoreLock lock(saveDir);cleanup(saveDir);}
 catch(const std::exception& e){QLIE_LOGF("SAVE history cleanup deferred: %s\n",e.what());}
}
}
