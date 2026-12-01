// SPDX-License-Identifier: GPL-2.0-or-later
#include "diagnostics.h"
#include "scene_images.hpp"
#include "cg_catalog.hpp"
#include "profile.hpp"
#ifdef QLIE_PROFILE_WHJ6
#include "profiles/whj6/media.hpp"
#endif
#include "video_surface_image.hpp"
#include "asset_read_ahead.hpp"
#include "story.hpp"
#include "state_io.hpp"
#include "animation.hpp"
#include "render_queue.hpp"
#include "gradient_mask.hpp"
#include "model.hpp"
#include <set>
extern "C" {
#include "video.h"
}
#include <sstream>
#include <algorithm>
#include <chrono>
#include <charconv>
#include <cstdio>
#include <iostream>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>
#include <string_view>
namespace whj2 {
namespace {
constexpr char captureReplacement[]="%%%capture_999";
constexpr char capturePixels[]="@capture-bgra";
bool isCaptureReplacement(std::string_view name){
 return name=="$capture"||name==captureReplacement;
}
constexpr unsigned captureWidth=1280,captureHeight=720;
constexpr size_t captureBytes=size_t(captureWidth)*captureHeight*4;
#ifdef QLIE_PROFILE_WHJ4
constexpr bool indexedImageReplacements=true;
#else
constexpr bool indexedImageReplacements=false;
#endif
float numeric(const std::string&s){return !s.empty()&&s[0]=='$'?float(std::stoul(s.substr(1),nullptr,16)):std::stof(s);
 }
std::string characterImageName(const std::string&name,std::string&prefix){
 auto parts=split(name,':');
 if(parts.size()>1)prefix=parts[1];
 return parts[0].find('/')==std::string::npos?prefix+parts[0]:parts[0];
}
std::vector<std::string> sceneFields(const std::string&arguments){
 std::vector<std::string> fields;
 bool quoted=false;
 unsigned bracketDepth=0;
 size_t start=0;
 for(size_t i=0;i<arguments.size();++i){
  const auto ch=arguments[i];
  if(ch=='"')quoted=!quoted;
  if(quoted)continue;
  if(ch=='[')++bracketDepth;
  else if(ch==']'&&bracketDepth)--bracketDepth;
  else if(ch==','&&!bracketDepth){
   fields.push_back(trim(arguments.substr(start,i-start)));
   start=i+1;
  }
 }
 fields.push_back(trim(arguments.substr(start)));
 return fields;
}
bool characterPart(const std::string&key){
 return key.size()==5&&key.compare(0,4,"file")==0&&key.back()>='0'&&key.back()<='7';
}
bool collectCharacterParts(std::vector<std::string>&args,std::map<std::string,std::string>&parts){
 bool changed=false;
 auto end=std::remove_if(args.begin(),args.end(),[&](const std::string&field){
  if(field=="clear:def"){parts.clear();changed=false;return false;}
  const auto sep=field.find(':');
  if(sep==field.npos||!characterPart(field.substr(0,sep)))return false;
  parts[field.substr(0,sep)]=field.substr(sep+1);
  changed=true;
  return true;
 });
 args.erase(end,args.end());
 return changed;
}
std::string characterPartsName(std::map<std::string,std::string>&params){
 std::string name;
 bool ended=false;
 for(unsigned i=0;i<8;++i){
  auto part=params.find("file"+std::to_string(i));
  if(part==params.end()){ended=true;continue;}
  ended=ended||part->second=="none";
  if(ended)params.erase(part);
  else name+=part->second;
 }
 return name.empty()?"none":name;
}

// Scene asset and UI-slot owners replace the entire image on change.
std::shared_ptr<const Image> sceneBitmap(Image pixels){
 pixels.version.publish();
 return std::make_shared<const Image>(std::move(pixels));
}
std::shared_ptr<const Image> decodeSceneBitmap(const qlie::Bytes&data,[[maybe_unused]] bool titleArtwork=false){
 auto pixels=image(data);
#ifdef QLIE_PROFILE_WHJ6
 // PNG and DPNG can carry alpha. Scan only static large bitmaps to keep
 // movie frames and the many small animation members off this path.
 if(titleArtwork||(size_t(pixels.width)*pixels.height>=512*300&&
    (data[0]==0x89||!std::memcmp(data.data(),"DPNG",4)))){
  pixels.version.publish();
  pixels.alphaBounds=findImageAlphaBounds(pixels);
  // Large RGBA and DPNG sprites can have empty interior tiles as well as
  // transparent margins. Keep coverage on the decoded bitmap for binning.
  if(size_t(pixels.width)*pixels.height>=512*300&&
     (data[0]!=0x89||(data.size()>25&&(data[25]==6||data[25]==4))))
   pixels.alphaTiles=findSparseAlphaTiles(pixels);
  return std::make_shared<const Image>(std::move(pixels));
 }
#endif
 return sceneBitmap(std::move(pixels));
}
bool sceneCompositePath(const std::string&path){
 const auto key=qlie::canonical(path);
 const auto dot=key.find_last_of('.');
 return dot!=key.npos&&(key.compare(dot,key.npos,".b")==0||key.compare(dot,key.npos,".ogv")==0);
}
std::string sceneResource(qlie::Assets&assets,const std::string&path,bool packedOnly){
 // Imo_Image_File calls Imo_FileSerch with these extensions in order.
 for(const auto extension:{"",".png",".bmp",".jpg",".b",".ogv"}){
  auto candidate=path+extension;
  if(packedOnly?assets.inPack(candidate):assets.exists(candidate))return candidate;
 }
 return {};
}
float imageAnchor(std::string_view name,std::string_view farEdge){
 if(name=="center")return .5f;
 if(name==farEdge)return 1.f;
 if(name.empty())return 0.f;
 int percent=0;
 std::from_chars(name.data(),name.data()+name.size(),percent);
 return percent/100.f;
}
unsigned imageBlend(const std::string&mode){
 constexpr std::array<const char*,9> names{{"pass","normal","screen","multiple","difference","lighten","darken","add","sub"}};
 if(mode=="lineardodge")return 7;
 if(mode=="overlay")return 11;
 if(mode=="hardlight")return 13;
 if(mode=="linearlight")return 15;
 if(mode=="pinlight")return 16;
 auto found=std::find(names.begin(),names.end(),mode);
 if(found==names.end()){QLIE_LOG_LINE(<<"PENDING-IMAGE-BLEND "<<mode<<'\n');return 0;}
 return unsigned(found-names.begin());
}
constexpr unsigned elasticTween=15,loopingTweenFlag=256;
struct JpegAnimation {
 qlie::Bytes data;
 std::vector<std::pair<size_t,size_t>> frames;
 bool loop;
 unsigned duration=0;
 size_t frameIndex=0;
 std::shared_ptr<const Image> decoded;
 std::string prefetchKey;
 std::optional<size_t> pendingFrame;
 AssetReadAhead* pendingPrefetchWorker=nullptr;
 JpegAnimation(qlie::Bytes bytes,bool repeat):data(std::move(bytes)),loop(repeat){
  auto number=[&](size_t p){return uint32_t(data[p])|(uint32_t(data[p+1])<<8)|(uint32_t(data[p+2])<<16)|(uint32_t(data[p+3])<<24);};
  if(data.size()<64||std::memcmp(data.data()+12,"SOUND",5)||std::memcmp(data.data()+32,"MOVIE",5)||number(24)||number(28))
   throw std::runtime_error("Unsupported IMOAVI header");
  duration=number(44);
  const auto count=number(48);
  if(!duration||!count||count>(data.size()-64)/32)throw std::runtime_error("Invalid IMOAVI frame count or duration");
  frames.reserve(count);
  size_t offset=64;
  for(unsigned i=0;i<count;++i){
   constexpr size_t header=28;
   if(data.size()-offset<header)throw std::runtime_error("Truncated IMOAVI frame header");
   const size_t jpeg=number(offset+20),step=number(offset);
   if(jpeg>data.size()-offset-header||(step!=header+jpeg&&!(step==0&&i+1==count)))
    throw std::runtime_error("Invalid IMOAVI frame length");
   offset+=header;
   if(jpeg==0&&!frames.empty()){
    // IMOAVI can hold the previous picture for another frame interval.
    frames.push_back(frames.back());
    continue;
   }
   if(jpeg<4)throw std::runtime_error("Invalid IMOAVI frame length");
   if(data[offset]!=0xff||data[offset+1]!=0xd8||data[offset+jpeg-2]!=0xff||data[offset+jpeg-1]!=0xd9)
    throw std::runtime_error("Invalid IMOAVI JPEG markers");
   frames.emplace_back(offset,jpeg);
   offset+=jpeg;
  }
 }
 void cancelPrefetch(){
  if(pendingPrefetchWorker)pendingPrefetchWorker->discard(prefetchKey);
  pendingPrefetchWorker=nullptr;
  pendingFrame.reset();
 }
 const std::shared_ptr<const Image>&at(double ms,AssetReadAhead* worker=nullptr){
  double elapsed=std::max(0.,ms);
  if(elapsed>=duration)elapsed=loop?std::fmod(elapsed,duration):duration;
  const auto index=std::min(frames.size()-1,size_t(elapsed*frames.size()/duration));
  if(!decoded||frames[index]!=frames[frameIndex]){
   std::shared_ptr<const Image> picture;
   if(pendingFrame&&frames[*pendingFrame]==frames[index])
    if(auto ready=pendingPrefetchWorker->takeReady(prefetchKey))picture=std::move(ready->bitmap);
   cancelPrefetch();
   // Preserve the exact frame when the clock jumps or a worker misses its deadline.
   if(!picture){
    const auto [start,length]=frames[index];
    picture=sceneBitmap(image(qlie::Bytes(data.begin()+start,data.begin()+start+length)));
   }
   decoded=std::move(picture);
   frameIndex=index;
  }
  // The non-looping IMOAVI is the ordinary WHJ1 title. Only one frame is queued.
  if(worker&&!loop&&!pendingFrame){
   auto next=index+1;
   while(next<frames.size()&&frames[next]==frames[index])++next;
   if(next<frames.size()){
    if(prefetchKey.empty())prefetchKey="@title/jpeg-frame/"+std::to_string(reinterpret_cast<uintptr_t>(this));
    const auto [start,length]=frames[next];
    worker->request(prefetchKey,[jpeg=qlie::Bytes(data.begin()+start,data.begin()+start+length)]{
     WarmAsset ready;
     ready.bitmap=sceneBitmap(image(jpeg));
     ready.bytes=ready.bitmap->pixels.size();
     return ready;
    });
    pendingFrame=next;
    pendingPrefetchWorker=worker;
   }
  }
  return decoded;
 }
};
struct Matrix3D {
 float m[3][4]={{1,0,0,0},{0,1,0,0},{0,0,1,0}};
 Vec3 point(Vec3 v)const{return {m[0][0]*v.x+m[0][1]*v.y+m[0][2]*v.z+m[0][3],m[1][0]*v.x+m[1][1]*v.y+m[1][2]*v.z+m[1][3],m[2][0]*v.x+m[2][1]*v.y+m[2][2]*v.z+m[2][3]};}
};
Matrix3D combine(const Matrix3D&a,const Matrix3D&b){Matrix3D r;for(unsigned i=0;i<3;i++)for(unsigned j=0;j<4;j++){r.m[i][j]=j==3?a.m[i][3]:0;for(unsigned k=0;k<3;k++)r.m[i][j]+=a.m[i][k]*b.m[k][j];}return r;}
Matrix3D from2D(const Affine2D&a){Matrix3D r;r.m[0][0]=a.a;r.m[0][1]=a.b;r.m[0][3]=a.x;r.m[1][0]=a.c;r.m[1][1]=a.d;r.m[1][3]=a.y;return r;}
Matrix3D placement3D(const AnimationSample&k,unsigned width,unsigned height){
 constexpr float radians=3.14159265358979323846f/180;
 float cx=std::cos(k.rotationX*radians),sx=std::sin(k.rotationX*radians),cy=std::cos(k.rotationY*radians),sy=std::sin(k.rotationY*radians),cz=std::cos(k.rotationZ*radians),sz=std::sin(k.rotationZ*radians);
 Matrix3D x,y,z,scale,anchor,position;
 x.m[1][1]=cx;x.m[1][2]=-sx;x.m[2][1]=sx;x.m[2][2]=cx;
 y.m[0][0]=cy;y.m[0][2]=sy;y.m[2][0]=-sy;y.m[2][2]=cy;
 z.m[0][0]=cz;z.m[0][1]=-sz;z.m[1][0]=sz;z.m[1][1]=cz;
 scale.m[0][0]=k.scaleX/100;scale.m[1][1]=k.scaleY/100;scale.m[2][2]=k.scaleZ/100;
 anchor.m[0][3]=-float(width)*k.anchorX/100;anchor.m[1][3]=-float(height)*k.anchorY/100;
 position.m[0][3]=k.x;position.m[1][3]=k.y;position.m[2][3]=-k.z;
 // PE ea798/a14ec uses row vectors: anchor, scale, axis rotations, position.
 static constexpr unsigned orders[6][3]={{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}};
 if(k.rotationOrder>=6)throw std::runtime_error("Invalid rotation order");
 Matrix3D axes[3]={x,y,z},rotation;
 for(unsigned axis:orders[k.rotationOrder])rotation=combine(axes[axis],rotation);
 return combine(position,combine(rotation,combine(scale,anchor)));
}
void quad(RenderQueue&queue,const Image&texture,const Matrix3D&matrix,const AnimationSample&k,float priority){
 std::array<TextureVertex,4> v;for(unsigned i=0;i<4;i++){float x=i==1||i==2?texture.width:0,y=i>=2?texture.height:0;auto p=matrix.point({x,y,0});v[i]={p.x,p.y,1000-p.z,x,y};}
 queue.triangle(texture,{v[0],v[1],v[2]},priority,k.alpha,k.addColor,k.mulColor,k.flags&0x7f,k.textureFilter);
 queue.triangle(texture,{v[0],v[2],v[3]},priority,k.alpha,k.addColor,k.mulColor,k.flags&0x7f,k.textureFilter);
}
const Motion* findMotion(const Animation&definition,const std::string&name){
 if(!name.empty()&&std::all_of(name.begin(),name.end(),[](unsigned char c){return c>='0'&&c<='9';})){
  auto index=std::stoul(name);return index<definition.motions.size()?&definition.motions[index]:nullptr;
 }
 for(auto&motion:definition.motions)if(motion.name==name)return &motion;
 if((name.empty()||name=="def")&&!definition.motions.empty())return &definition.motions.front();
 return nullptr;
}
std::pair<unsigned,unsigned> videoSize(const qlie::Bytes& bytes,const Image&frame){
#ifdef QLIE_PROFILE_WHJ6
 const auto size=whj6::media::authoredSize(bytes);
 if(size.first&&size.second)return size;
#else
 (void)bytes;
#endif
 return {frame.width,frame.height};
}
Affine2D textureScale(unsigned logicalWidth,unsigned logicalHeight,const Image&frame){
 return {float(logicalWidth)/frame.width,0,0,float(logicalHeight)/frame.height,0,0};
}
}
struct EmbeddedDecoder {
 std::shared_ptr<const qlie::Bytes> bytes;
 std::string source;
 KVideo*video=nullptr;
 std::shared_ptr<Image> frame,spare;
 std::shared_ptr<const Image> heldFrame;
 uint64_t heldTick=0;
 uint64_t ticks=0;
 bool ended=false,audible=false,softwareOnly=false,frameReady=false;
 explicit EmbeddedDecoder(std::shared_ptr<const qlie::Bytes> b,std::string name={})
  :bytes(std::move(b)),source(std::move(name)){}
 ~EmbeddedDecoder(){if(video)kvideo_close(video);}
 void reset(){
  if(video)kvideo_close(video);
#ifdef QLIE_PROFILE_WHJ6
  video=kvideo_open_with_height_limit(bytes->data(),bytes->size(),softwareOnly,game_profile::sceneVideoMaxHeight);
#else
  video=softwareOnly?kvideo_open_mode(bytes->data(),bytes->size(),KVIDEO_SOFTWARE):kvideo_open(bytes->data(),bytes->size());
#endif
  if(!video)throw std::runtime_error("Embedded video open failed: "+source);
  const unsigned width=kvideo_source_width(video),height=kvideo_source_height(video);
  frame=std::make_shared<Image>(Image{width,height,qlie::Bytes(size_t(width)*height*4)});
  spare.reset();
  ticks=0;ended=false;audible=false;frameReady=false;
 }
 std::shared_ptr<const Image> at(double ms,bool nativeVideo,bool loop,bool seekOnJump=true){
  if(!video)reset();
  const double duration=loop?kvideo_duration_ms(video):0;
  const double time=std::max(0.,ms);
  const uint64_t target=uint64_t((duration>0?std::fmod(time,duration):time)*60/1000);
  if(heldFrame&&target<heldTick)heldFrame.reset();
  bool rewound=false;
  if(target+1<ticks){
   if(kvideo_rewind(video)<0)reset();
   else{ticks=0;ended=false;audible=false;rewound=true;}
  }
  if(ended||ticks>target)return heldFrame?heldFrame:frameReady?frame:nullptr;
  if(nativeVideo&&!softwareOnly)kvideo_enable_surface(video);
  // Keep the previous frame visible while the worker catches up to the
  // requested clock. Publishing intermediate frames speeds up playback.
  const int seek=seekOnJump&&target-ticks>=60?kvideo_seek(video,target):1;
  if(seek<0){reset();return at(ms,nativeVideo,loop,false);}
  const bool borrowed=frame.use_count()>1;
  auto output=frame;
  if(borrowed){
   output=spare&&spare.use_count()==1?std::move(spare):
    std::make_shared<Image>(Image{frame->width,frame->height,qlie::Bytes(frame->pixels.size())});
  }
  KImage dst{0,0,output->width,output->height,size_t(output->width)*4,output->pixels.data()};
  uint8_t*pcm=nullptr;size_t count=0;
  auto before=kvideo_written_frames(video);
#if defined(__SWITCH__) && defined(QLIE_PROFILE_WHJ6) && QLIE_DIAGNOSTICS
  const bool sample=target<=540&&(!before||target/12!=ticks/12)&&source.rfind("script/title/back01.b#",0)==0;
  const auto started=sample?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
#endif
  int code=kvideo_advance(video,target,&dst,&pcm,&count);
#if defined(__SWITCH__) && defined(QLIE_PROFILE_WHJ6) && QLIE_DIAGNOSTICS
  if(sample){
   using std::chrono::duration;
   const auto ms=duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
   KVideoStats stats{};
   kvideo_stats(video,&stats);
   QLIE_LOGF("WHJ6 SNOW decode tick=%llu requested=%llu decode_ms=%.3f hardware_frames=%llu software_frames=%llu output=%d\n",
             (unsigned long long)target,(unsigned long long)target,ms,(unsigned long long)stats.hardware_frames,
             (unsigned long long)stats.software_frames,int(kvideo_written_frames(video)!=before));
  }
#endif
  if(pcm&&count&&std::any_of(pcm,pcm+count,[](uint8_t sample){return sample!=0;}))audible=true;
  free(pcm);
  if(seek==0&&(code<0||kvideo_written_frames(video)==before)){
   reset();
   return at(ms,nativeVideo,loop,false);
  }
  if(code<0){
   KVideoStats stats{};
   kvideo_stats(video,&stats);
   if(!softwareOnly&&(stats.hardware_pending||stats.hardware_frames)){
    QLIE_LOGF("VIDEO recovery source=%s tick=%llu switching=software reason=%s\n",
                 source.c_str(),static_cast<unsigned long long>(target),kvideo_error(video));
    if(before&&ticks){heldFrame=frame;heldTick=ticks-1;}
    softwareOnly=true;
    reset();
    return at(ms,nativeVideo,loop);
   }
   if(rewound){reset();return at(ms,nativeVideo,loop);}
   throw std::runtime_error("Embedded video "+source+": "+kvideo_error(video));
  }
  if(kvideo_written_frames(video)!=before){
   frameReady=true;
   output->version.publish();
   KVideoSurface surface{};
   if(kvideo_get_surface(video,&surface)){
    auto retained=std::make_shared<VideoSurfaceImage>();
    retained->frame={kvideo_clone_frame(surface.frame),kvideo_free_frame};
    if(!retained->frame)throw std::runtime_error("Embedded video frame reference failed: "+source);
    surface.frame=retained->frame.get();
    surface.version=output->version.get();
    retained->surface=surface;
    retained->source=source;
    retained->readFrame=kvideo_read_frame;
    retained->encoded=bytes;
    retained->tick=target;
    output->videoSurface=std::move(retained);
   }else output->videoSurface.reset();
   if(borrowed)spare=std::move(frame);
   frame=std::move(output);
  }else if(borrowed)spare=std::move(output);
  // A reusable CPU buffer must not keep an extra NVDEC surface pinned.
  if(spare&&spare.use_count()==1)spare->videoSurface.reset();
  ticks=target+1;ended=code==1;
  if(heldFrame&&frameReady&&(target>=heldTick||ended))heldFrame.reset();
  if(ended&&!heldFrame&&!frameReady)throw std::runtime_error("Embedded video has no picture: "+source);
  return heldFrame?heldFrame:frameReady?frame:nullptr;
 }
};
struct EmbeddedVideo {
 std::shared_ptr<EmbeddedDecoder> decoder;
 std::shared_ptr<const Image> shown;
 std::optional<uint64_t> shownTick;
 std::optional<uint64_t> pendingTick;
 AssetReadAhead* pendingWorker=nullptr;
 std::string key;
 bool audible=false;
 explicit EmbeddedVideo(std::shared_ptr<const qlie::Bytes> bytes,std::string source)
  :decoder(std::make_shared<EmbeddedDecoder>(std::move(bytes),std::move(source))){}
 void install(std::shared_ptr<const Image> frame,uint64_t tick){
  if(frame)shown=std::move(frame);
  shownTick=tick;audible=decoder->audible;
 }
 void cancel(){
  if(pendingWorker)pendingWorker->discard(key);
  pendingWorker=nullptr;
  pendingTick.reset();
 }
 std::shared_ptr<const Image> at(double ms,bool live,bool nativeVideo,bool loop,AssetReadAhead*worker=nullptr,bool async=true,bool exact=false){
  const auto tick=uint64_t(std::max(0.,ms)*60/1000);
  if(pendingTick){
   auto ready=live&&async?pendingWorker->takeReady(key):pendingWorker->take(key);
   if(!ready)return exact&&shownTick!=tick?nullptr:shown;
   install(std::move(ready->bitmap),*pendingTick);
   pendingTick.reset();
   pendingWorker=nullptr;
  }
  if(shownTick==tick)return shown;
  if(!live||!worker||!async){
   install(decoder->at(ms,nativeVideo,loop),tick);
   return shown;
  }
  if(key.empty())key="@embedded-frame/"+std::to_string(reinterpret_cast<uintptr_t>(this));
  worker->request(key,[decoder=decoder,ms,nativeVideo,loop]{
   WarmAsset ready;
   ready.bitmap=decoder->at(ms,nativeVideo,loop);
   return ready;
  },true);
  pendingTick=tick;
  pendingWorker=worker;
  return exact?nullptr:shown;
 }
};
struct PreparedEmbeddedOpening {
 struct Source {size_t layer;std::shared_ptr<const qlie::Bytes> bytes;std::string name;};
 std::map<size_t,std::unique_ptr<EmbeddedVideo>> clips;
 PreparedEmbeddedOpening(const std::vector<Source>&sources,bool nativeVideo){
  for(const auto&source:sources){
   auto clip=std::make_unique<EmbeddedVideo>(source.bytes,source.name);
   clip->at(0,false,nativeVideo,false);
   clips.emplace(source.layer,std::move(clip));
  }
 }
 size_t bytesHeld()const{
  size_t size=0;
  for(const auto&clip:clips)if(clip.second->shown)size+=clip.second->shown->pixels.size();
  return size;
 }
};
namespace {
constexpr auto eyecatchPath="image/cut/eyecatch01.b";
constexpr auto eyecatchFilmPath="image/cut/eyecatch01.b#film#film";
bool hasEyecatchFallback(std::string_view path){
#ifdef QLIE_PROFILE_WHJ6
 if(path==game_profile::chapterCard)return true;
#endif
 return path==eyecatchPath;
}
}
struct EyecatchFilm {
 std::mutex mutex;
 qlie::Bytes source;
 std::shared_ptr<const Image> bitmap;

 std::shared_ptr<const Image> decode(qlie::Bytes data){
  std::lock_guard<std::mutex> lock(mutex);
  if(!bitmap||source!=data){
   bitmap=sceneBitmap(image(data));
   source=std::move(data);
  }
  return bitmap;
 }
};
struct Composite {
 struct MaterialDraw {size_t slot;unsigned alpha;uint32_t tint;};
 struct Element {std::shared_ptr<const Image>image;std::shared_ptr<Model>mesh;std::string name;
 std::shared_ptr<Composite>nested;
 std::shared_ptr<const qlie::Bytes> video;
 std::shared_ptr<JpegAnimation> jpegAnimation;
 std::vector<MaterialDraw> materialDraw;
 };
 Animation definition;
 std::array<float,16> externalDefaults{};
 uint16_t externalDefaultMask=0;
 bool hasVideo=false,standaloneVideo=false;
 uint32_t identity=0;std::vector<uint32_t>motionIdentities;
 std::vector<Element>members;
 std::vector<std::pair<unsigned,unsigned>> linkedSlots;
 std::optional<size_t> messagePlaceholder;
 qlie::Bytes eyecatchFallback;
 std::vector<qlie::Bytes>sounds;
 std::string path;
 mutable std::set<std::string>warnings;
 mutable std::map<size_t,std::unique_ptr<EmbeddedVideo>>clips;
 mutable std::map<size_t,Image>maskedImages;
 explicit Composite(qlie::Bytes bytes,const std::string&name,uint32_t&randomState,
                    bool deferred=false,EyecatchFilm* film=nullptr):path(name){
  auto nextId=[&]{return deferred?randomState++:particleRandomNext(randomState);};
  identity=nextId();
  if(kvideo_is_container(bytes.data(),bytes.size())){
   standaloneVideo=hasVideo=true;
   definition.bounds={};
   members.emplace_back();
   members.front().video=std::make_shared<const qlie::Bytes>(std::move(bytes));
   return;
  }
  bool metadata=false;
  for(auto&m:abmp(bytes)){
   if(m.type.rfind("abdata",0)==0){definition=animation(m.type,m.data);
 for(size_t i=0;i<definition.motions.size();i++)motionIdentities.push_back(nextId());
 metadata=true;
 }
   else if(m.type.rfind("abimg",0)==0){Element e;e.name=m.name;
 if(e.name.rfind("*Link,",0)==0){
  unsigned source=0;
  const auto end=e.name.data()+e.name.size();
  auto parsed=std::from_chars(e.name.data()+6,end,source);
  if(parsed.ec==std::errc{}&&parsed.ptr==end)linkedSlots.emplace_back(unsigned(members.size()),source);
 }
 if(e.name=="*MesSurface")messagePlaceholder=members.size();
 if(!m.data.empty()){
    if(m.data.size()>=5&&std::equal(m.data.begin(),m.data.begin()+5,"abmp1"))e.nested=std::make_shared<Composite>(std::move(m.data),name+"#"+m.name,randomState,deferred,film);
    else if(kvideo_is_container(m.data.data(),m.data.size())){e.video=std::make_shared<const qlie::Bytes>(std::move(m.data));
 }
    else if(m.data.size()>=12&&std::equal(m.data.begin(),m.data.begin()+12,"ARGBModel1.0"))e.mesh=std::make_shared<Model>(model(m.data));
    else if(m.data.size()>=8&&std::memcmp(m.data.data(),"IMOAVI\0\0",8)==0){
     // The title's still layer takes over after the opening clip ends.
     const bool hold=game_profile::title.holdIntroLastFrame&&members.empty()&&path==game_profile::title.back[0];
     e.jpegAnimation=std::make_shared<JpegAnimation>(std::move(m.data),!hold);
    }
    // The story cards supply a portrait for slot zero. Keep the embedded
    // bitmap compressed until a caller draws the card without a replacement.
    else if(hasEyecatchFallback(path)&&members.empty())eyecatchFallback=std::move(m.data);
    else if(film&&path==eyecatchFilmPath&&m.name=="film")e.image=film->decode(std::move(m.data));
    else e.image=decodeSceneBitmap(m.data,name=="script/title/frame.b"||name=="script/title/back01.b#Logo2");
   }
   hasVideo=hasVideo||bool(e.video)||(e.nested&&e.nested->hasVideo);
   members.push_back(std::move(e));
 }
   else if(m.type.rfind("absnd",0)==0)sounds.push_back(std::move(m.data));
  }
  if(!metadata)throw std::runtime_error("Composite lacks animation metadata "+name);
  for(auto&member:members)if(member.mesh){
   for(const auto&material:member.mesh->materials){
    auto picture=std::find_if(members.begin(),members.end(),[&](const auto&slot){
     return slot.image&&(slot.name==material.name||(!material.texture.empty()&&slot.name==material.texture));
    });
    size_t slot=picture==members.end()?SIZE_MAX:size_t(picture-members.begin());
    if(slot==SIZE_MAX&&!material.texture.empty()){
     const auto path=qlie::canonical(material.texture);
     const auto leaf=path.substr(path.find_last_of('/')+1);
     for(const auto&alias:game_profile::title.modelTextures){
      if(!alias.container||alias.container!=name||alias.source!=leaf)continue;
      auto it=std::find_if(members.begin(),members.end(),[&](const auto&entry){return entry.image&&entry.name==alias.member;});
      if(it!=members.end())slot=size_t(it-members.begin());
     }
    }
    // Legacy embedded models can name an external texture in MQO and
    // supply its only image through a linked ABMP member.
    if(slot==SIZE_MAX&&!material.texture.empty()&&member.mesh->materials.size()==1&&linkedSlots.size()==1)
     slot=linkedSlots.front().first;
    auto channel=[&](unsigned index){
     float value;const auto bits=material.properties[index];
     std::memcpy(&value,&bits,sizeof(value));
     return unsigned(std::lround(std::clamp(value,0.f,1.f)*255));
    };
    member.materialDraw.push_back({slot,channel(2),(channel(3)<<16)|(channel(4)<<8)|channel(5)});
   }
  }
  bool wideKeys=false;
  for(const auto&motion:definition.motions)
   for(const auto&layer:motion.layers)wideKeys=wideKeys||layer.version>=21;
  if(wideKeys){
   std::istringstream comment(definition.comment);
   std::string line;
   while(std::getline(comment,line)){
    line=trim(std::move(line));
    if(line.rfind("*value[",0)!=0)continue;
    const auto end=line.find("]=",7);
    if(end==line.npos||end+2==line.size())continue;
    const auto index=std::stoul(line.substr(7,end-7));
    if(index<externalDefaults.size()){
     externalDefaults[index]=numeric(line.substr(end+2));
     externalDefaultMask|=uint16_t(1u<<index);
    }
   }
  }
  for(auto&motion:definition.motions)for(auto&layer:motion.layers){if(layer.mode>2)warn("layer-mode="+std::to_string(layer.mode));
 for(auto&k:layer.keys)if(k[4]!=0&&k[4]!=1&&k[4]!=2&&k[4]!=3&&k[4]!=4&&k[4]!=5&&k[4]!=6&&k[4]!=9&&k[4]!=10&&k[4]!=15&&k[4]!=16&&k[4]!=17&&k[4]!=18&&k[4]!=20)warn("primitive="+std::to_string(k[4]));
 }
 }
 size_t closeVideoClips(AssetReadAhead*worker){
  if(!hasVideo)return 0;
  size_t count=clips.size();
  // Each clip owns its compressed input, independent of the cached composite.
  // The renderer holds its own reference to any frame still submitted to the GPU.
  if(worker)for(auto&entry:clips){
   entry.second->cancel();
   worker->retire(std::move(entry.second));
  }
  clips.clear();
  for(auto&member:members)if(member.nested)count+=member.nested->closeVideoClips(worker);
  return count;
 }
 void resolveIdentities(const std::vector<uint32_t>&values){
  identity=values.at(identity);
  for(auto&id:motionIdentities)id=values.at(id);
  for(auto&e:members)if(e.nested)e.nested->resolveIdentities(values);
 }
 void loadEyecatchFallback(){
  if(eyecatchFallback.empty())return;
  members.front().image=sceneBitmap(image(eyecatchFallback));
  qlie::Bytes{}.swap(eyecatchFallback);
 }
 size_t bytesHeld()const{
  size_t size=eyecatchFallback.size();
  for(const auto&e:members){if(e.image)size+=e.image->pixels.size();if(e.nested)size+=e.nested->bytesHeld();if(e.video)size+=e.video->size();if(e.jpegAnimation)size+=e.jpegAnimation->data.size();}
  for(const auto&sound:sounds)size+=sound.size();
  for(const auto&clip:clips)if(clip.second->shown)size+=clip.second->shown->pixels.size();
  return size;
 }
 std::vector<PreparedEmbeddedOpening::Source> openingVideoSources()const{
  std::vector<PreparedEmbeddedOpening::Source> sources;
  if(standaloneVideo)return {{0,members.front().video,path}};
  if(definition.motions.empty())return sources;
  const auto&motion=definition.motions.front();
  AnimationContext context;
  context.external=externalDefaults;context.externalMask=externalDefaultMask;
  double openingTime=0;
#ifdef QLIE_PROFILE_WHJ6
  // The card starts blank. Warm the decoder for the first visible snow layer.
  if(path==game_profile::chapterCard)openingTime=game_profile::chapterCardVideoStart;
#endif
  const auto keys=sampleMotion(motion,openingTime,1280,720,false,context);
  for(size_t layer=0;layer<keys.size();++layer){
   const auto&key=keys[layer];
   if(!motion.layers[layer].flags||(key.kind!=3&&key.kind!=4)||key.alpha<=0||key.resource>=members.size())continue;
   const auto&element=members[key.resource];
   if(element.video)sources.push_back({layer,element.video,path+"#"+element.name});
  }
  return sources;
 }
 void prepareOpeningVideo(bool nativeVideo){
  clips.merge(PreparedEmbeddedOpening(openingVideoSources(),nativeVideo).clips);
 }
 void saveIdentity(StateWriter&w)const{w.n(identity);w.n(motionIdentities.size());for(auto v:motionIdentities)w.n(v);for(auto&e:members)if(e.nested)e.nested->saveIdentity(w);}
 void restoreIdentity(StateReader&r){identity=uint32_t(r.n());auto count=r.n();if(count!=motionIdentities.size())throw std::runtime_error("Composite identity motion count");for(auto&v:motionIdentities)v=uint32_t(r.n());for(auto&e:members)if(e.nested)e.nested->restoreIdentity(r);}
 void warn(const std::string&s)const{if(qlie::diagnostics&&warnings.insert(s).second)QLIE_LOG_LINE(<<"PENDING-ANIMATION "<<path<<" "<<s<<"\n");
 }
 EmbeddedVideo&videoClip(size_t index,const Element&element,AssetReadAhead*worker)const{
  auto&clip=clips[index];
  if(clip&&clip->decoder->bytes!=element.video){
   clip->cancel();
   if(worker)worker->retire(std::move(clip));
   else clip.reset();
  }
  if(!clip)clip=std::make_unique<EmbeddedVideo>(element.video,standaloneVideo?path:path+"#"+element.name);
  return *clip;
 }
 std::shared_ptr<const Image> standaloneFrame(double ms,bool live,bool nativeVideo,AssetReadAhead*worker,bool async,bool exact=false)const{
  auto&clip=videoClip(0,members.front(),worker);
  auto frame=clip.at(ms,live,nativeVideo,true,worker,async,exact);
  if(frame&&clip.audible)warn("video nonzero audio requires mixer binding");
  return frame;
 }
 std::pair<unsigned,unsigned> dimensions(AssetReadAhead*worker=nullptr,double ms=0,bool live=false,bool nativeVideo=false,bool async=true)const{
  if(standaloneVideo){
#ifdef QLIE_PROFILE_WHJ6
   const auto size=whj6::media::authoredSize(*members.front().video);
   if(size.first&&size.second)return size;
#endif
   const auto frame=standaloneFrame(ms,live,nativeVideo,worker,async);
   return frame?std::make_pair(frame->width,frame->height):std::make_pair(0u,0u);
  }
  return {unsigned(definition.bounds[0]),unsigned(definition.bounds[1])};
 }
 void enqueue(RenderQueue&queue,double ms,const std::string&motionName,const Affine2D&parent,float depth,float opacity,uint32_t parentAdd,uint32_t parentMul,unsigned parentBlend=0,const Image*replacement=nullptr,std::optional<const Image*>messageSurface=std::nullopt,unsigned windowAlpha=255,const std::map<unsigned,const Image*>*uiSlots=nullptr,const AnimationContext*external=nullptr,const Matrix3D*parent3D=nullptr,unsigned filterOverride=0,bool liveVideo=false,AssetReadAhead*worker=nullptr,bool asyncVideo=true,const Composite*replacementMedia=nullptr,bool exactVideo=false)const{
  if(standaloneVideo){
   if(opacity<=0)return;
   auto image=standaloneFrame(ms,liveVideo,queue.supportsVideoSurfaces(),worker,asyncVideo,exactVideo);
   queue.sampleVideo(bool(image));
   if(!image)return;
   const auto&frame=queue.retainImage(std::move(image));
   const auto [width,height]=videoSize(*members.front().video,frame);
   const auto stretch=textureScale(width,height,frame);
   if(parent3D){
    AnimationSample sample;sample.alpha=opacity;sample.addColor=parentAdd;sample.mulColor=parentMul;sample.flags=parentBlend;sample.textureFilter=filterOverride;
    quad(queue,frame,combine(*parent3D,from2D(stretch)),sample,depth);
   }else queue.image(frame,affine(parent,stretch),depth,opacity,parentAdd,parentMul,parentBlend,filterOverride);
   return;
  }
  if(definition.bounds[0]<0||definition.bounds[1]<0||definition.bounds[0]>4096||definition.bounds[1]>4096)throw std::runtime_error("Composite bounds "+path);
  const Motion*motion=findMotion(definition,motionName);
 if(!motion)throw std::runtime_error("Missing motion "+motionName+" in "+path);
  auto randomSeed=0x35246u^identity^motionIdentities[size_t(motion-&definition.motions[0])];
  randomSeed=((randomSeed&0xffff)*(randomSeed>>16))&1023;
  const auto [sceneWidth,sceneHeight]=queue.sceneSize();
  AnimationContext context{unsigned(definition.bounds[0]),unsigned(definition.bounds[1]),sceneWidth,sceneHeight,randomSeed};
#ifdef QLIE_PROFILE_WHJ6
  // The flashback mask's visible push key is centered at (960, 540).
  // Its transform is inherited by following layers without moving itself twice.
  context.applyPushToOwnLayer=false;
#endif
  context.external=externalDefaults;context.externalMask=externalDefaultMask;
  if(external){
   for(unsigned i=0;i<context.external.size();++i)
    if(external->externalMask&(1u<<i))context.external[i]=external->external[i];
   context.externalMask|=external->externalMask;context.randomCursor=external->randomCursor;
  }
  auto samples=sampleMotion(*motion,ms,sceneWidth,sceneHeight,false,context);
  auto bitmapOverride=[&](unsigned slot)->const Image*{
   if(uiSlots){
    const auto override=uiSlots->find(slot);
    if(override!=uiSlots->end())return override->second;
   }
   return nullptr;
  };
  auto memberBitmap=[&](size_t slot)->const Image*{
   return slot<members.size()?members[slot].image.get():nullptr;
  };
  auto bitmap=[&](unsigned slot)->const Image*{
   if(slot>=members.size())return nullptr;
   if(const auto*image=bitmapOverride(slot))return image;
   if(slot==0&&replacement)return replacement;
   return memberBitmap(slot);
  };
  auto childBitmaps=[&](const Composite&nested){
   std::map<unsigned,const Image*> result;
   for(auto [local,parentSlot]:nested.linkedSlots)if(const auto*image=bitmap(parentSlot))result.emplace(local,image);
   return result;
  };
  const size_t messageSlot=messagePlaceholder.value_or(1);
  auto replacementFrame=[&](double time){
   auto&clip=replacementMedia->videoClip(0,replacementMedia->members.front(),worker);
   auto frame=clip.at(time,liveVideo,queue.supportsVideoSurfaces(),false,worker,asyncVideo,exactVideo);
   if(clip.audible)warn("replacement video nonzero audio requires mixer binding");
   queue.sampleVideo(bool(frame));
   return frame?&queue.retainImage(std::move(frame)):nullptr;
  };
  for(size_t index=0;index<samples.size();index++){
 auto&k=samples[index];if(filterOverride)k.textureFilter=filterOverride;
 if(parentBlend)k.flags=parentBlend;
 for(auto&w:k.unsupported)if(w!="primitive=20"&&!(w=="3d-rotation"&&(k.kind==18||k.kind==2||k.kind==3||k.kind==4)))warn(w);
 if(!motion->layers[index].flags||!k.kind)continue;
 if(k.kind==5){queue.requestFieldPresentation();continue;}
 k.alpha=int(k.alpha)*int(opacity)/255;if(messageSurface.value_or(nullptr)&&messageSlot!=0&&k.kind==4&&k.resource==0)k.alpha=int(k.alpha)*int(windowAlpha)/255;k.addColor=colorAdd(k.addColor,parentAdd);k.mulColor=colorMultiply(k.mulColor,parentMul);
 if(k.kind==15||k.kind==16||k.kind==17){queue.control(k,depth+k.priority);continue;}
 if(k.kind==1){
  if(!supportsPixelBlend(k.flags&0x7f)){warn("rectangle-blend="+std::to_string(k.flags));continue;}
  if(std::abs(k.scaleX)>=32700||std::abs(k.scaleY)>=32700){warn("rectangle-symbolic-size");continue;}
  // PE eaff0/ea798: rectangle dimensions are pixels, not image scale percentages.
  static const Image white=[]{Image pixel{1,1,{255,255,255,255}};pixel.version.publish();return pixel;}();
  auto shape=imagePlacement(k.x,k.y,k.scaleX,k.scaleY,k.rotationZ,k.anchorX/100,k.anchorY/100,1,1);
  queue.image(white,affine(parent,shape),depth+k.priority,k.alpha,k.addColor,k.mulColor,k.flags&0x7f,k.textureFilter);
  continue;
 }
 if(k.kind==9||k.kind==10){
  const auto*sourceOverride=bitmapOverride(k.resource);
  const auto*maskOverride=bitmapOverride(k.childMotion);
  if((k.resource>=members.size()&&!sourceOverride)||(k.childMotion>=members.size()&&!maskOverride))
   throw std::runtime_error("Mask image index "+path);
  const bool textSource=messageSurface&&messagePlaceholder&&k.resource==messageSlot;
  const Image*source=sourceOverride?sourceOverride:textSource?*messageSurface:memberBitmap(k.resource);
  const Image*mask=maskOverride?maskOverride:memberBitmap(k.childMotion);
  if(replacementMedia&&k.resource==0){if(k.alpha<=0)continue;source=replacementFrame(k.mediaTime);if(!source)continue;}
  if(textSource&&!source)continue;
  if(!source||!mask){warn("mask-nonbitmap-resource");continue;}
   if(!source->width||!source->height||!mask->width||!mask->height)continue;
  bool rotated=false;for(auto&w:k.unsupported)if(w=="3d-rotation")rotated=true;
  if(rotated){warn("mask-3d-rotation");continue;}

  float width=k.mask.width?k.mask.width:source->width,height=k.mask.height?k.mask.height:source->height;
  float maskWidth=k.mask.maskWidth?k.mask.maskWidth:mask->width,maskHeight=k.mask.maskHeight?k.mask.maskHeight:mask->height;
   auto placement=imagePlacement(k.x,k.y,k.scaleX/100*width/source->width,k.scaleY/100*height/source->height,k.rotationZ,k.anchorX/100,k.anchorY/100,source->width,source->height);
   if(queue.supportsMasks()){queue.maskedImage(*source,*mask,k.mask,affine(parent,placement),depth+k.priority,k.alpha,k.addColor,k.mulColor,k.flags&0x7f,k.textureFilter);continue;}
   auto&output=maskedImages[index];output.width=source->width;output.height=source->height;output.pixels.resize(source->pixels.size());
  auto pixel=[](float value,unsigned size){return unsigned(std::clamp(int(std::floor(value)),0,int(size)-1));};
  for(unsigned y=0;y<output.height;y++)for(unsigned x=0;x<output.width;x++){
   float u=(x+.5f)/output.width,v=(y+.5f)/output.height;
   unsigned sx=pixel(k.mask.sourceX-width*k.mask.alignX+u*width,source->width),sy=pixel(k.mask.sourceY-height*k.mask.alignY+v*height,source->height);
   unsigned mx=pixel(k.mask.x-maskWidth*k.mask.alignX+u*maskWidth,mask->width),my=pixel(k.mask.y-maskHeight*k.mask.alignY+v*maskHeight,mask->height);
   auto src=source->pixels.data()+(size_t(sy)*source->width+sx)*4;auto dst=output.pixels.data()+(size_t(y)*output.width+x)*4;
   auto second=mask->pixels.data()+(size_t(my)*mask->width+mx)*4;
   if(k.mask.crossfade){
    // WHJ5 0x562164 picks the exact endpoints. 0x5385a4 mixes BGRA in 1/128 steps.
    const unsigned weight=k.mask.amount==255?128:k.mask.amount>>1;
    for(unsigned channel=0;channel<4;++channel)dst[channel]=uint8_t((src[channel]*(128-weight)+second[channel]*weight)>>7);
   }else{
    std::copy(src,src+4,dst);
    dst[3]=gradientMaskAlpha(src[3],second[0],k.mask.amount,k.mask.mode);
   }
  }

  queue.snapshot(output,affine(parent,placement),depth+k.priority,k.alpha,k.addColor,k.mulColor,k.flags&0x7f,k.textureFilter);
  continue;
 }
 if(k.kind==20){
  if(k.resource>=members.size())throw std::runtime_error("Particle image index "+path);
  auto&e=members[k.resource];const Image*particleImage=e.image.get();bool overridden=false;
  if(uiSlots){auto slot=uiSlots->find(k.resource);if(slot!=uiSlots->end()){particleImage=slot->second;overridden=true;}}
  if(e.nested&&!overridden){
   auto frame=k;frame.scaleX=frame.scaleY=frame.scaleZ=100;
   auto base=combine(parent3D?*parent3D:from2D(parent),placement3D(frame,unsigned(k.particles.extent[0]),unsigned(k.particles.extent[1])));
   Matrix3D center;center.m[2][3]=-k.particles.extent[2]*.5f;base=combine(base,center);
   const auto resolved=childBitmaps(*e.nested);
   for(auto&point:particlePoints(k.particles,randomSeed,unsigned(e.nested->definition.motions.size()))){
    Matrix3D child;child.m[0][0]=child.m[1][1]=child.m[2][2]=point.scale;
    child.m[0][3]=point.x-e.nested->definition.bounds[0]*.5f;child.m[1][3]=point.y-e.nested->definition.bounds[1]*.5f;child.m[2][3]=point.z;
    child=combine(base,child);
    e.nested->enqueue(queue,nestedAnimationTime(e.nested->definition,point.milliseconds),e.nested->definition.motions.at(point.motion).name,{},depth+k.priority,k.alpha*point.alpha/255,k.addColor,k.mulColor,k.flags&0x7f,nullptr,std::nullopt,255,resolved.empty()?nullptr:&resolved,nullptr,&child,filterOverride,liveVideo,worker,false);
   }
   continue;
  }
  if(!particleImage){warn("particle-video pending");continue;}
   if(!particleImage->width||!particleImage->height)continue;
  bool rotation3d=false;for(auto&w:k.unsupported)if(w=="3d-rotation")rotation3d=true;
  if(rotation3d){warn("particle-3d-rotation pending");continue;}
  auto seed=0x35246u^identity^motionIdentities[size_t(motion-&definition.motions[0])];
  seed=((seed&0xffff)*(seed>>16))&1023;
  for(auto&point:particlePoints(k.particles,seed)){
   auto pos=projectParticle(point,k.particles,k.x,k.y,k.anchorX/100,k.anchorY/100,k.rotationZ,sceneWidth,sceneHeight,particleImage->width,particleImage->height);
   if(!pos.visible)continue;
   auto placement=imagePlacement(pos.x,pos.y,pos.scale,pos.scale,k.rotationZ,.5f,.5f,particleImage->width,particleImage->height);
   queue.image(*particleImage,affine(parent,placement),depth+k.priority,k.alpha*point.alpha/255,k.addColor,k.mulColor,k.flags&0x7f,k.textureFilter);
  }
  continue;
 }
 if(k.kind==18){
  if(k.resource>=members.size()||!members[k.resource].mesh)throw std::runtime_error("Missing model resource "+path);
  const auto&element=members[k.resource];
  const auto&mesh=*element.mesh;
  auto matrix=combine(parent3D?*parent3D:from2D(parent),placement3D(k,0,0));
  std::vector<Vec3> transformed;
  for(const auto&object:mesh.objects)if(object.visible){
   transformed.clear();
   transformed.reserve(object.vertices.size());
   for(auto vertex:object.vertices)transformed.push_back(matrix.point(vertex));
   for(const auto&face:object.faces){
    if(face.material<0)continue;
    const auto index=unsigned(face.material);
    const auto&material=mesh.materials.at(index);
    const auto&draw=element.materialDraw.at(index);
    const auto*texture=bitmap(draw.slot);
    // PE df684 maps properties[0] to material+0xc; e0198 bypasses lighting for1.
    if(material.properties[0]!=1)warn("model-material-lighting="+std::to_string(material.properties[0]));
    if(!texture){warn("model-material-texture="+material.name);continue;}
    std::array<TextureVertex,4> vertices;for(unsigned i=0;i<face.corners;i++){const auto&point=transformed.at(face.vertices[i]);vertices[i]={point.x,point.y,1000-point.z,face.uv[i]*texture->width,face.uv[i+4]*texture->height};}
    queue.triangle(*texture,{vertices[0],vertices[1],vertices[2]},depth+k.priority,k.alpha*draw.alpha/255,k.addColor,colorMultiply(k.mulColor,draw.tint),k.flags&0x7f,k.textureFilter);
    if(face.corners==4)queue.triangle(*texture,{vertices[0],vertices[2],vertices[3]},depth+k.priority,k.alpha*draw.alpha/255,k.addColor,colorMultiply(k.mulColor,draw.tint),k.flags&0x7f,k.textureFilter);
   }
  }
  continue;
 }
 if(k.kind!=2&&k.kind!=3&&k.kind!=4)continue;
 const auto*override=bitmapOverride(k.resource);
#ifdef QLIE_PROFILE_WHJ6
 if(!override&&game_profile::emptyAnimationSlot(path,k.resource,members.size()))continue;
#endif
 if(k.resource>=members.size()&&!override)throw std::runtime_error("Composite image index "+path);
 const static Element empty;
 const auto&e=k.resource<members.size()?members[k.resource]:empty;
 const bool textSlot=messageSurface&&k.resource==messageSlot;
 const Image*slot=override?override:textSlot?*messageSurface:k.resource==0?replacement:nullptr;
 if(replacementMedia&&k.resource==0){if(k.alpha<=0)continue;slot=replacementFrame(k.mediaTime);if(!slot)continue;}
 if(slot&&(!slot->width||!slot->height))continue;
 // A message window's authored text placeholder is never displayed while
 // its live text surface is pending. Keep actual animation images available.
 if(textSlot&&messagePlaceholder&&!slot)continue;
 const Image*source=slot?slot:e.image.get();
   if(slot&&k.kind==4){
#ifdef QLIE_PROFILE_WHJ6
    if(replacementMedia&&k.resource==0){
     const auto [width,height]=videoSize(*replacementMedia->members.front().video,*source);
     k.scaleX*=float(width)/source->width;k.scaleY*=float(height)/source->height;
    }
#endif
    if(parent3D||k.rotationX||k.rotationY||k.z){auto matrix=combine(parent3D?*parent3D:from2D(parent),placement3D(k,source->width,source->height));quad(queue,*source,matrix,k,depth+k.priority);continue;}
    queue.image(*source,affine(parent,imagePlacement(k.x,k.y,k.scaleX/100,k.scaleY/100,k.rotationZ,k.anchorX/100,k.anchorY/100,source->width,source->height)),depth+k.priority,k.alpha,k.addColor,k.mulColor,k.flags&0x7f,k.textureFilter);continue;
   }
   if(!slot&&e.nested){
 if(!k.childTimeResolved){warn("nested-time context unresolved");continue;}
 if(k.childMotion>=e.nested->definition.motions.size())throw std::runtime_error("Nested motion index "+path);
 AnimationContext nestedContext;nestedContext.randomCursor=context.randomCursor;
 const auto resolved=childBitmaps(*e.nested);
 const auto*slots=resolved.empty()?nullptr:&resolved;
 if(parent3D||k.rotationX||k.rotationY||k.z){
  auto matrix=combine(parent3D?*parent3D:from2D(parent),placement3D(k,unsigned(e.nested->definition.bounds[0]),unsigned(e.nested->definition.bounds[1])));
  e.nested->enqueue(queue,nestedAnimationTime(e.nested->definition,k.childTime),e.nested->definition.motions[k.childMotion].name,{},depth+k.priority,k.alpha,k.addColor,k.mulColor,k.flags&0x7f,nullptr,std::nullopt,255,slots,&nestedContext,&matrix,filterOverride,liveVideo,worker,asyncVideo,nullptr,exactVideo);continue;
 }
 auto local=imagePlacement(k.x,k.y,k.scaleX/100,k.scaleY/100,k.rotationZ,k.anchorX/100,k.anchorY/100,unsigned(e.nested->definition.bounds[0]),unsigned(e.nested->definition.bounds[1]));
 e.nested->enqueue(queue,nestedAnimationTime(e.nested->definition,k.childTime),e.nested->definition.motions[k.childMotion].name,affine(parent,local),depth+k.priority,k.alpha,k.addColor,k.mulColor,k.flags&0x7f,nullptr,std::nullopt,255,slots,&nestedContext,nullptr,filterOverride,liveVideo,worker,asyncVideo,nullptr,exactVideo);
 continue;
 }
   else if(!slot&&e.video){
    if(k.alpha<=0)continue;
    auto&clip=videoClip(index,e,worker);
    auto image=clip.at(k.mediaTime,liveVideo,queue.supportsVideoSurfaces(),false,worker,asyncVideo,exactVideo);
    queue.sampleVideo(bool(image));
    if(!image)continue;
    source=&queue.retainImage(std::move(image));
    if(k.kind!=3){
     const auto [width,height]=videoSize(*e.video,*source);
     k.scaleX*=float(width)/source->width;k.scaleY*=float(height)/source->height;
    }
    if(clip.audible)warn("video nonzero audio requires mixer binding");
   }else if(!slot&&e.jpegAnimation){
    if(k.alpha<=0)continue;
    source=&queue.retainImage(e.jpegAnimation->at(k.mediaTime,worker));
   }
   // Primitive 3 specifies the rectangle in pixels, as in the original
   // 1280x720 noise layer driven by a 400x300 IMOAVI member.
   if(source&&k.kind==3){
    if(!source->width||!source->height)continue;
    k.scaleX=k.scaleX*100/source->width;k.scaleY=k.scaleY*100/source->height;
   }
   if(source&&(parent3D||k.rotationX||k.rotationY||k.z)){auto matrix=combine(parent3D?*parent3D:from2D(parent),placement3D(k,source->width,source->height));quad(queue,*source,matrix,k,depth+k.priority);continue;}
   if(source){auto place=affine(parent,imagePlacement(k.x,k.y,k.scaleX/100,k.scaleY/100,k.rotationZ,k.anchorX/100,k.anchorY/100,source->width,source->height));
 queue.image(*source,place,depth+k.priority,k.alpha,k.addColor,k.mulColor,k.flags&0x7f,k.textureFilter);
 }
  }
 }
};
std::shared_ptr<const Image> SceneImages::loadBitmap(const std::string&path){
 if(readAhead)if(auto ready=readAhead->take(qlie::canonical(path)))return std::move(ready->bitmap);
 return decodeSceneBitmap(assets.read(path));
}
std::shared_ptr<Composite> SceneImages::sceneComposite(const std::string&path){
 if(const auto cached=composites.find(path);cached!=composites.end()){
  auto&object=cached->second;
  if(readAhead&&object.use_count()==1&&object->hasVideo&&object->clips.empty())
   if(auto ready=readAhead->takeReady(qlie::canonical(path));ready&&ready->embeddedOpening)
    object->clips.merge(ready->embeddedOpening->clips);
  return object;
 }
 std::shared_ptr<Composite> object;
 if(readAhead)if(auto ready=readAhead->take(qlie::canonical(path));ready&&ready->composite){
  // Replay the constructor's original allocation order only when the VM loads
  // this container. Speculative branches never consume the scene's PRNG.
  std::vector<uint32_t> ids(ready->identities);
  for(auto&id:ids)id=particleRandomNext(particleState);
  object=std::move(ready->composite);
  object->resolveIdentities(ids);
 }
 if(!object)object=std::make_shared<Composite>(assets.read(path),path,particleState,false,
                                               path==eyecatchPath?eyecatchFilm.get():nullptr);
 composites.emplace(path,object);
 return object;
}
bool SceneImages::needsWarmFile(const std::string&path,bool upcoming)const{
 if(cache.count(path))return false;
 const auto cached=composites.find(path);
 if(cached==composites.end())return true;
 const auto&object=cached->second;
 return object.use_count()==1&&object->hasVideo&&(upcoming||object->clips.empty());
}
bool SceneImages::warmFile(const std::string&path,bool required,bool prepareVideo){
 if(!readAhead||!needsWarmFile(path,!required))return false;
 if(const auto cached=composites.find(path);cached!=composites.end()){
  if(!prepareVideo)return false;
  // Only immutable encoded data is shared with the worker. The cached
  // composite and any decoder still in use belong to the scene thread.
  auto sources=cached->second->openingVideoSources();
  readAhead->request(qlie::canonical(path),[sources=std::move(sources),nativeVideo=prefetchNativeVideo]{
   WarmAsset ready;
   ready.embeddedOpening=std::make_shared<PreparedEmbeddedOpening>(sources,nativeVideo);
   ready.bytes=ready.embeddedOpening->bytesHeld();
   return ready;
  },required);
  return true;
 }
 auto film=path==eyecatchPath?eyecatchFilm:nullptr;
 readAhead->request(qlie::canonical(path),[&a=assets,path,prepareVideo,nativeVideo=prefetchNativeVideo,film=std::move(film)]{
  WarmAsset ready;auto bytes=a.read(path);
  if(sceneCompositePath(path)){
   ready.composite=std::make_shared<Composite>(std::move(bytes),path,ready.identities,true,film.get());
   if(prepareVideo&&ready.composite->hasVideo)ready.composite->prepareOpeningVideo(nativeVideo);
   ready.bytes=ready.composite->bytesHeld();
   if(prepareVideo&&!ready.composite->members.empty())
    if(const auto& jpeg=ready.composite->members.front().jpegAnimation;jpeg&&!jpeg->loop)
     ready.bytes+=jpeg->at(0)->pixels.size();
  }else{ready.bitmap=decodeSceneBitmap(bytes);ready.bytes=ready.bitmap->pixels.size();}
  return ready;
 },required);
 return true;
}
std::string SceneImages::BackgroundBlur::key()const{
 return "@background-blur/"+std::to_string(source->version.get())+"/"+name;
}
std::string SceneImages::filterName(const std::map<std::string,std::string>& params,unsigned slot){
 static constexpr const char*keys[]={"imgfilter0","imgfilter1","imgfilter2","imgfilter3"};
 const auto find=[&](const char*key){auto i=params.find(key);return i==params.end()?std::string{}:i->second;};
 auto base=find("imgfilterbase");
 auto filter=params.count(keys[slot])?find(keys[slot]):find("imgfilter");
 if(base=="none")base.clear();
 if(filter=="none")filter.clear();
 if(base.empty())return filter;
 return filter.empty()?base:base+"\\"+filter;
}
static void setImageFilter(std::map<std::string,std::string>&params,const std::string&key,const std::string&value){
 // Imo_Image_00FilterCompati applies imgfilter to slot zero, including resets.
 if(key=="imgfilter")params.erase("imgfilter0");
 params.insert_or_assign(key,value);
}
std::optional<SceneImages::BackgroundBlur> SceneImages::backgroundBlur(const std::string&line)const{
 if(!readAhead||line.rfind("^bg",0)!=0||line.find(",imgfilter")==line.npos||line.find("blur")==line.npos)return {};
 auto comma=line.find(',');
 auto layer=line.substr(1,comma-1);
 auto found=layers.find(layer);
 if(found==layers.end())return {};
 const auto&current=found->second;
 if(!current.pixels||current.composite)return {};
 auto params=current.params;
 // Only precompute filters that operate on the currently loaded bitmap.
 // Commands replacing the image or expanding a template use the normal path.
 for(const auto&field:sceneFields(line.substr(comma+1))){
  auto colon=field.find(':');
  if(colon==field.npos)return {};
  auto name=field.substr(0,colon);
  if(name=="file"||name=="clear")return {};
  if(name.rfind("imgfilter",0)==0)setImageFilter(params,name,field.substr(colon+1));
 }
 auto filter=filterName(params,0);
 if(filter.find("blur")==filter.npos)return {};
 const auto&cached=current.filtered[0];
 if(cached.source==current.pixels&&cached.name==filter)return {};
 return BackgroundBlur{std::move(layer),std::move(filter),current.pixels};
}
void SceneImages::warmBackgroundBlur(const BackgroundBlur&blur,bool required){
 readAhead->request(blur.key(),[source=blur.source,name=blur.name]{
  WarmAsset ready;
  ready.bitmap=sceneBitmap(filterImage(*source,name));
  ready.bytes=ready.bitmap->pixels.size();
  return ready;
 },required);
}
void SceneImages::installBackgroundBlur(const BackgroundBlur&blur){
 if(auto ready=readAhead->takeReady(blur.key()))
  layers.at(blur.layer).filtered[0]={blur.source,std::move(ready->bitmap),blur.name};
}
bool SceneImages::changesCapturedScene(const std::string&line)const{
 const auto comma=line.find(',');
 if(comma==line.npos)return false;
 const auto object=line.substr(1,comma-1);
 return object.rfind("chara",0)==0||object.rfind("bg",0)==0||
        object=="effect"||object=="env"||(object=="camera"&&hasCamera)||imageObjects.count(object);
}
static bool portraitFilterProperty(const std::string&name){
 return name=="imgfilter"||name=="imgfilterbase"||name=="imgfilter0";
}
static bool portraitGradientFilter(const std::string&name){
 return name.find("\"goverlay,")!=name.npos;
}
std::string SceneImages::BitmapFilter::key()const{
 return "@bitmap-filter/"+qlie::canonical(path)+"/"+name;
}
void SceneImages::warmBitmapFilter(const BitmapFilter&gradient,bool required){
 readAhead->request(gradient.key(),[&sourceAssets=assets,path=gradient.path,name=gradient.name,source=gradient.source]{
  WarmAsset ready;
  ready.bitmap=source?source:decodeSceneBitmap(sourceAssets.read(path));
  ready.filteredBitmap=sceneBitmap(filterImage(*ready.bitmap,name));
  ready.bytes=ready.filteredBitmap->pixels.size()+(source?0:ready.bitmap->pixels.size());
  return ready;
 },required);
}
void SceneImages::takeBitmapFilter(BitmapFilter&gradient){
 if(gradient.result)return;
 if(auto ready=readAhead->takeReady(gradient.key())){
  const auto&source=cache.try_emplace(gradient.path,ready->bitmap).first->second;
  // A predicted portrait can also be loaded by an earlier command.
  if(source!=ready->bitmap&&(source->width!=ready->bitmap->width||
     source->height!=ready->bitmap->height||source->pixels!=ready->bitmap->pixels))return;
  gradient.source=source;
  gradient.result=std::move(ready->filteredBitmap);
 }
}
void SceneImages::installBitmapFilter(const BitmapFilter&gradient){
 if(!gradient.result)return;
 auto it=layers.find(gradient.layer);
 if(it==layers.end())return;
 auto&layer=it->second;
 const auto path=layer.params.find("@portrait");
 const bool portrait=path!=layer.params.end()&&path->second==gradient.path;
  const bool bitmap=!layer.composite&&layer.path==gradient.path;
  if((portrait||bitmap)&&layer.pixels==gradient.source&&!layer.scriptReplacement&&
     !layer.uiSlots.count(0)&&filterName(layer.params,0)==gradient.name){
   layer.filtered[0]={gradient.source,gradient.result,gradient.name};
   QLIE_LOG_LINE(<<"FILTER ready "<<gradient.path<<' '<<gradient.name<<'\n');
  }
}
void SceneImages::prepareRestoredPortraitGradients(){
 for(auto&[name,layer]:layers){
  if(!splitCharacters.count(name)||!layer.pixels||!layer.params.count("@portrait")||
     layer.params.at("show")=="false"||layer.scriptReplacement||layer.uiSlots.count(0))continue;
  const auto hide=layer.params.find("hide");
  if(hide!=layer.params.end()&&hide->second=="true")continue;
  auto filter=filterName(layer.params,0);
  if(portraitGradientFilter(filter))
   layer.filtered[0]={layer.pixels,sceneBitmap(filterImage(*layer.pixels,filter)),std::move(filter)};
 }
}
static std::string imageReplacementRequest(const std::string& name){
 if(game_profile::story.legacyAvg&&
    (name.rfind("image/",0)==0||name.rfind("charaimage/",0)==0))return name;
 return "image/"+name;
}
static std::string imageReplacementPath(qlie::Assets&assets,const std::string&name){
 if(name.empty()||name=="none")return {};
 auto path=sceneResource(assets,imageReplacementRequest(name),false);
 if(path.empty())throw std::runtime_error("Missing replacement image "+name);
 return path;
}
std::vector<std::string> SceneImages::warmPaths(const std::string&line,CharacterPrefixes* future,
                                              std::optional<BitmapFilter>* gradient,
                                              std::vector<std::string>* predictedFaces)const{
 if(gradient)gradient->reset();
 std::vector<std::string> result;auto comma=line.find(',');if(comma==line.npos)return result;
 auto cmd=line.substr(1,comma-1);
 bool chara=cmd.rfind("chara",0)==0,face=cmd=="face",message=cmd=="message";
 const bool legacyLayer=game_profile::story.legacyAvg&&cmd.rfind("ui_avg1_",0)==0;
 if(!chara&&!face&&!message&&!legacyLayer&&cmd.rfind("bg",0)!=0&&cmd.rfind("effect",0)!=0&&!imageObjects.count(cmd))return result;
 auto layer=layers.find(cmd);
 const bool multipart=splitCharacters.count(cmd)!=0;
 std::string stem=chara&&layer!=layers.end()?layer->second.prefix:"";
 if(chara&&future){auto saved=future->simple.find(cmd);if(saved!=future->simple.end())stem=saved->second;}
 std::map<std::string,std::string> parts;
 if(multipart){
  if(future&&future->parts.count(cmd))parts=future->parts.at(cmd);
  else if(layer!=layers.end()){
   for(const auto&param:layer->second.params)if(characterPart(param.first))parts.insert(param);
  }
 }
 std::string base,extension;
 // An authored template can supply the window, effect or actor's motion file.
 auto args=sceneFields(expand(line.substr(comma+1),multipart?"chara8e":chara?"chara":face?"face":message?"message":"image"));
 if(face)resolveFaceBitmapBase(args,true);
 if(multipart){
  if(collectCharacterParts(args,parts))args.push_back("file:"+characterPartsName(parts));
  if(future)future->parts.insert_or_assign(cmd,std::move(parts));
 }
 const bool predictPortrait=multipart&&gradient&&readAhead;
 CharacterPrefixes::Portrait portrait;
 std::string portraitRequest;
 if(predictPortrait){
  if(future&&future->portraits.count(cmd))portrait=future->portraits.at(cmd);
  else if(layer!=layers.end()){
   const auto&current=layer->second;
   const auto param=[&](const char*key){auto i=current.params.find(key);return i==current.params.end()?std::string{}:i->second;};
   portrait.path=param("@portrait");
   portrait.visible=param("show")!="false";
   portrait.hidden=param("hide")=="true";
   portrait.replaced=bool(current.scriptReplacement)||current.uiSlots.count(0);
   for(const char*key:{"imgfilter","imgfilter0","imgfilterbase"})
    if(auto i=current.params.find(key);i!=current.params.end())portrait.filters.insert(*i);
  }
  // An incoming file clears existing script replacements before fields run.
  if(std::any_of(args.begin(),args.end(),[](const auto&field){return field.rfind("file:",0)==0;}))
   portrait.replaced=layer!=layers.end()&&layer->second.uiSlots.count(0);
 }
 for(auto&field:args){
  if(field=="clear:def"){base.clear();extension.clear();if(chara)stem.clear();}
  auto sep=field.find(':');if(sep==field.npos)continue;
  auto key=field.substr(0,sep),name=field.substr(sep+1);
  if(predictPortrait){
   if(field=="clear:def"){portrait={};portraitRequest.clear();}
   else if(key=="clear"){portrait.path.clear();portraitRequest.clear();portrait.visible=false;portrait.replaced=false;}
   else if(key=="show")portrait.visible=name!="false";
   else if(key=="hide")portrait.hidden=name=="true";
   else if(key=="file"){portrait.path.clear();portraitRequest.clear();}
   else if(key.size()==4&&key.rfind("rep",0)==0&&key.back()>='0'&&key.back()<='3')portrait.replaced=true;
   else if(portraitFilterProperty(key))setImageFilter(portrait.filters,key,name);
  }
  if(key=="file"&&!chara)name=split(name,':').front();
  if((chara||face)&&key=="base"){base=std::move(name);continue;}
  if(multipart&&key=="extfile"){extension=std::move(name);continue;}
  if(name.empty()||name=="none"||name=="none:none"||name.find('$')!=name.npos)continue;
  bool replacement=key.size()==4&&key.rfind("rep",0)==0;
  if(key!="file"&&!replacement)continue;
  std::string prefix="image/";
  if(!replacement){
   if(chara){prefix="chara/";name=characterImageName(name,stem);}
   else if(face)prefix=game_profile::story.legacyAvg?game_profile::story.legacyAvg->faceDirectory:"face/";else if(message)prefix=alternateMessageWindow?"avg2/window/":"avg/window/";
   else if(legacyLayer)prefix.clear();
  }
  const bool portraitFile=predictPortrait&&key=="file";
  if(portraitFile&&!future)portraitRequest=prefix+name;
  auto path=sceneResource(assets,replacement?imageReplacementRequest(name):prefix+name,!legacyLayer);
  if(path.empty())continue;
  if(portraitFile)portrait.path=path;
  if(needsWarmFile(path,future!=nullptr))result.push_back(path);
  if(predictedFaces){
   auto portrait=chara&&!replacement?faceResource(mappedFace(path),true):
     legacyLayer&&cmd.rfind("ui_avg1_chara",0)==0?legacyFaceResource(path,true):std::string{};
   if(!portrait.empty()&&!cache.count(portrait)&&!composites.count(portrait))predictedFaces->push_back(std::move(portrait));
  }
 }
 if(face&&game_profile::story.legacyAvg&&std::find(args.begin(),args.end(),"show:true")!=args.end()){
  const std::string path=game_profile::story.legacyAvg->faceAnimation;
  if(needsWarmFile(path,future!=nullptr))result.push_back(path);
 }
 if(!base.empty()&&base!="none"&&base.find('$')==base.npos){
  auto path=(face?(game_profile::story.legacyAvg?"":"face/"):"chara/")+base;
  if(!assets.inPack(path))path+=".b";
  if(assets.inPack(path)&&needsWarmFile(path,future!=nullptr))result.push_back(std::move(path));
 }
 if(multipart&&std::any_of(args.begin(),args.end(),[](const auto&arg){return arg.rfind("extmotion:",0)==0&&arg!="extmotion:def";})){
  std::string extension=layer!=layers.end()&&layer->second.params.count("extfile")?layer->second.params.at("extfile"):"";
  for(const auto&field:args)if(field.rfind("extfile:",0)==0)extension=field.substr(8);
  if(!extension.empty()&&extension!="none"){
   auto path=sceneResource(assets,"chara/"+extension,true);
   if(!path.empty()&&needsWarmFile(path,future!=nullptr))result.push_back(std::move(path));
  }
 }
 if(predictPortrait){
  if(portrait.visible&&!portrait.hidden&&!portrait.replaced&&!portrait.filters.empty()){
   auto filter=filterName(portrait.filters,0);
   const bool gradientFilter=portraitGradientFilter(filter);
   if(gradientFilter&&!portraitRequest.empty())
    portrait.path=sceneResource(assets,portraitRequest,false);
   if(gradientFilter&&!portrait.path.empty()&&!sceneCompositePath(portrait.path)){
    BitmapFilter plan{cmd,portrait.path,std::move(filter),{},{}};
    if(auto cached=cache.find(plan.path);cached!=cache.end())plan.source=cached->second;
    if(layer!=layers.end()){
     const auto&existing=layer->second.filtered[0];
     if(existing.source==plan.source&&existing.name==plan.name)plan.result=existing.result;
    }
    result.erase(std::remove(result.begin(),result.end(),plan.path),result.end());
    *gradient=std::move(plan);
   }
  }
  if(future)future->portraits.insert_or_assign(cmd,std::move(portrait));
 }
#if defined(QLIE_PROFILE_WHJ25)
 // The first room shot combines the authored gradient and spherical warp.
 // Prepare the incoming bitmap and its filter together on the scene worker.
 if(gradient&&readAhead&&cmd=="bg01"&&line.find("[gmap3,")!=line.npos&&line.find("/sphere,")!=line.npos){
  std::map<std::string,std::string> filters;
  std::string requested;
  for(const auto&field:args){
   const auto sep=field.find(':');
   if(sep==field.npos)continue;
   const auto key=field.substr(0,sep),name=field.substr(sep+1);
   if(key=="file")requested="image/"+split(name,':').front();
   else if(portraitFilterProperty(key))setImageFilter(filters,key,name);
  }
  if(!requested.empty()){
   auto path=sceneResource(assets,requested,future!=nullptr);
   if(!path.empty()&&!sceneCompositePath(path)){
    BitmapFilter plan{cmd,path,filterName(filters,0),{},{}};
    if(auto cached=cache.find(path);cached!=cache.end())plan.source=cached->second;
    if(layer!=layers.end()){
     const auto&existing=layer->second.filtered[0];
     if(existing.source==plan.source&&existing.name==plan.name)plan.result=existing.result;
    }
    result.erase(std::remove(result.begin(),result.end(),path),result.end());
    *gradient=std::move(plan);
   }
  }
 }
#endif
 if(chara&&future)future->simple.insert_or_assign(cmd,std::move(stem));
 return result;
}
SceneImages::SceneImages(qlie::Assets&a,std::array<unsigned,2> sceneSize)
 :assets(a),canvas(sceneSize),eyecatchFilm(std::make_shared<EyecatchFilm>()){
 // The original AVG uses per-object files instead of ImoScripter tables.
 if(game_profile::story.legacyAvg)return;
 if(a.inPack("avg/projectobjects.txt")){
  std::istringstream objects(a.text("avg/projectobjects.txt"));
  std::string line;
  while(std::getline(objects,line)){
   const auto fields=split(line,',');
   if(fields.size()<2)continue;
   if(fields.front()=="chara8e")splitCharacters.insert(fields[1]);
   if(fields.front()=="image")imageObjects.insert(fields[1]);
   if(fields.front()=="camera"&&fields[1]=="camera")hasCamera=true;
   if(fields.front()=="nametext"&&fields[1]=="name")hasNameText=true;
  }
 }
 std::vector<const char*> templateTypes{"image","chara","face","message"};
 if(!splitCharacters.empty())templateTypes.push_back("chara8e");
 if(hasCamera)templateTypes.push_back("camera");
 if(hasNameText)templateTypes.push_back("nametext");
 for(auto type:templateTypes){std::istringstream in(a.text(std::string("avg/imoscripter_template_")+type+".txt"));
 std::string s;
 while(std::getline(in,s)){auto p=s.find(61);
 if(p!=s.npos)templates[type][trim(s.substr(0,p))]=trim(s.substr(p+1));
 }}
 auto table=[&](const std::string&path){std::map<std::string,std::string> out;std::istringstream in(a.text(path));std::string line;while(std::getline(in,line)){auto pos=line.find('=');if(pos!=line.npos)out[trim(line.substr(0,pos))]=trim(line.substr(pos+1));}return out;};
 faceRepId=table("avg/imoscripter_face_repid.txt");faceRepFile=table("avg/imoscripter_face_repfile.txt");if(a.exists("avg/imoscripter_generatorfilterlist.txt"))waveRecipes=table("avg/imoscripter_generatorfilterlist.txt");auto project=table("avg/projectsetting.txt");
 if(!splitCharacters.empty()&&a.exists("avg/imoscripter_extentionlist.txt"))
  extensionPositions=table("avg/imoscripter_extentionlist.txt");
 if(project.count("FaceType"))faceType=unsigned(std::stoul(project.at("FaceType")));
 if(project.count("FaceDefaultFile"))faceDefaultFile=project.at("FaceDefaultFile");
}
std::string SceneImages::expand(std::string s,const std::string&type)const{
 if(s.find('$')==s.npos)return s;
 auto table=templates.find(type);if(table==templates.end())return s;
 std::vector<std::pair<std::string,std::string>>values(table->second.begin(),table->second.end());
 std::sort(values.begin(),values.end(),[](auto&a,auto&b){return a.first.size()>b.first.size();});
 for(unsigned pass=0;pass<12;pass++){bool changed=false;
 for(auto&v:values){size_t p=0;
 while((p=s.find(v.first,p))!=s.npos){s.replace(p,v.first.size(),v.second);
 p+=v.second.size();
 changed=true;
 }}if(!changed)return s;
 }throw std::runtime_error("Image template recursion");
 }
void SceneImages::loadCharacterExtension(Layer&layer,const std::string&file){
 if(file.empty()||file=="none"){layer.extension.reset();return;}
 const auto path=sceneResource(assets,"chara/"+file,false);
 if(path.empty())throw std::runtime_error("Missing character extension "+file);
 auto extension=sceneComposite(path);
 if constexpr(game_profile::explicitCharacterExtensions){
  if(!findMotion(extension->definition,layer.params.at("extmotion"))){layer.extension.reset();return;}
 }
 layer.extension=std::move(extension);
}
void SceneImages::loadReplacement(Layer&layer,const std::string&path){
 layer.params["@replacement"]=path;
 layer.replacementVideo.reset();
 layer.scriptReplacement.reset();
 if(path.empty()){layer.scriptReplacement=std::make_shared<Image>();return;}
 if(const auto key=qlie::canonical(path);key.size()>=4&&key.compare(key.size()-4,4,".ogv")==0){
  layer.replacementVideo=sceneComposite(path);
  return;
 }
 auto at=cache.find(path);if(at==cache.end())at=cache.emplace(path,loadBitmap(path)).first;
 layer.scriptReplacement=at->second;
}
void SceneImages::prepareUiBitmap(const std::string&path){if(!cache.count(path))cache.emplace(path,loadBitmap(path));}
qlie::Bytes SceneImages::captureBitmap(const std::string& path){
 prepareUiBitmap(path);
 const auto& bitmap=*cache.at(path);
 if(bitmap.width!=1280||bitmap.height!=720)throw std::runtime_error("Transition bitmap dimensions "+path);
 return bitmap.pixels;
}
bool SceneImages::warmUiBitmaps(const std::string&key,std::vector<std::string> paths,bool required){
 if(!readAhead)return false;
 paths.erase(std::remove_if(paths.begin(),paths.end(),[&](const auto&path){return cache.count(path)>0;}),paths.end());
 if(paths.empty())return false;
 readAhead->request(key,[&assetSource=assets,paths=std::move(paths)]{
  WarmAsset result;
  for(const auto&path:paths){
   auto bitmap=sceneBitmap(image(assetSource.read(path)));
   result.bytes+=bitmap->pixels.size();
   result.uiBitmaps.emplace(path,std::move(bitmap));
  }
  return result;
 },required);
 return true;
}
void SceneImages::takeUiBitmaps(const std::string&key){
 if(readAhead)if(auto batch=readAhead->take(key))cache.merge(batch->uiBitmaps);
}
void SceneImages::uiSlot(const std::string&name,unsigned slot,const std::string&path){if(name.rfind("ui_",0)!=0)throw std::runtime_error("UI slot owner");prepareUiBitmap(path);layers.at(name).uiSlots[slot]=cache.at(path);}
void SceneImages::uiSlot(const std::string&name,unsigned slot,const Image&value){if(name.rfind("ui_",0)!=0)throw std::runtime_error("UI slot owner");layers.at(name).uiSlots[slot]=sceneBitmap(value);}
void SceneImages::setUiBitmap(const std::string&name,Image value){
 if(name.rfind("ui_",0)!=0)throw std::runtime_error("UI bitmap owner");
 auto&layer=layers.at(name);
 layer.pixels=sceneBitmap(std::move(value));
}
void SceneImages::setUiMotion(const std::string&name,const char*motion){
 if(name.rfind("ui_",0)!=0)throw std::runtime_error("UI motion owner");
 auto&layer=layers.at(name);
 auto&current=layer.params["motion"];
 if(current==motion)return;
 current=motion;layer.milliseconds=0;layer.audioMilliseconds=-1;
}
const Animation& SceneImages::uiAnimation(const std::string&name)const{
 const auto& object=layers.at(name).composite;
 if(!object||object->standaloneVideo)throw std::runtime_error("Missing UI animation metadata "+name);
 return object->definition;
}
#ifdef QLIE_PROFILE_WHJ6
const Image* SceneImages::uiMemberBitmap(const std::string&layer,std::string_view name)const{
 const auto found=layers.find(layer);
 if(found==layers.end()||!found->second.composite)return nullptr;
 const auto& members=found->second.composite->members;
 const auto member=std::find_if(members.begin(),members.end(),[name](const auto&item){return item.name==name;});
 return member==members.end()?nullptr:member->image.get();
}
#endif
void SceneImages::removeUiLayer(const std::string&name,bool releaseAsset){
 if(name.rfind("ui_",0)!=0)throw std::runtime_error("UI layer owner");
 auto layer=layers.find(name);
 if(layer==layers.end())return;
 auto path=std::move(layer->second.path);
 layers.erase(layer);
 if(!releaseAsset)return;
 if(auto bitmap=cache.find(path);bitmap!=cache.end()&&bitmap->second.use_count()==1)cache.erase(bitmap);
 if(auto composite=composites.find(path);composite!=composites.end()&&composite->second.use_count()==1){
  if(readAhead&&composite->second->hasVideo)readAhead->discard(qlie::canonical(path));
  composite->second->closeVideoClips(readAhead);
  composites.erase(composite);
 }
}
bool SceneImages::uiHit(const std::string&name,float x,float y)const{
 if(name.rfind("ui_",0)!=0)throw std::runtime_error("UI hit owner");
 auto found=layers.find(name);if(found==layers.end())return false;const auto&l=found->second;
 if(l.params.at("show")=="false")return false;
 if(!l.composite){
  if(!l.pixels)return false;
  const auto&align=l.params.at("align");
  const float ax=align.rfind("center",0)==0?.5f:align.rfind("right",0)==0?1.f:0.f;
  const float ay=align.find(":bottom")!=align.npos?1.f:align.find(":center")!=align.npos?.5f:0.f;
  const auto matrix=imagePlacement(value(l,"x",0),value(l,"y",0),value(l,"scalex",100)/100,
   value(l,"scaley",100)/100,value(l,"rotz",0),ax,ay,l.pixels->width,l.pixels->height);
  const float det=matrix.a*matrix.d-matrix.b*matrix.c;
  if(std::abs(det)<1e-9f)return false;
  const float dx=x*canvas[0]/captureWidth-matrix.x,dy=y*canvas[1]/captureHeight-matrix.y;
  const float u=(matrix.d*dx-matrix.b*dy)/det,v=(matrix.a*dy-matrix.c*dx)/det;
  return u>=0&&v>=0&&u<l.pixels->width&&v<l.pixels->height;
 }
 const auto&definition=l.composite->definition;auto selected=l.params.find("motion");auto motion=findMotion(definition,selected==l.params.end()?"":selected->second);if(!motion)return false;
 auto align=l.params.at("align");float ax=align.rfind("center",0)==0?.5f:align.rfind("right",0)==0?1.f:0.f,ay=align.find(":bottom")!=align.npos?1.f:align.find(":center")!=align.npos?.5f:0.f;
 auto parent=imagePlacement(value(l,"x",0),value(l,"y",0),value(l,"scalex",100)/100,value(l,"scaley",100)/100,value(l,"rotz",0),ax,ay,unsigned(definition.bounds[0]),unsigned(definition.bounds[1]));
 x*=float(canvas[0])/captureWidth;y*=float(canvas[1])/captureHeight;
 auto samples=sampleMotion(*motion,l.milliseconds,canvas[0],canvas[1],true,
  AnimationContext{unsigned(definition.bounds[0]),unsigned(definition.bounds[1]),canvas[0],canvas[1]});
 for(size_t i=0;i<samples.size();i++){auto&k=samples[i];if(!motion->layers[i].flags||k.kind!=6)continue;
  // Primitive6 is the authored collision rectangle; eae50 is its debug overlay.
  auto local=imagePlacement(k.x,k.y,k.scaleX,k.scaleY,k.rotationZ,k.anchorX/100,k.anchorY/100,1,1);
  auto matrix=affine(k.screen,affine(parent,local));float det=matrix.a*matrix.d-matrix.b*matrix.c;if(std::abs(det)<1e-9f)continue;
  float dx=x-matrix.x,dy=y-matrix.y,u=(matrix.d*dx-matrix.b*dy)/det,v=(-matrix.c*dx+matrix.a*dy)/det;
  if(u>=0&&u<=1&&v>=0&&v<=1)return true;
 }
 return false;
}
void SceneImages::uiExternal(const std::string&name,unsigned index,float v){
 if(name.rfind("ui_",0)!=0||index>=16||!std::isfinite(v))throw std::runtime_error("UI external variable");
 auto&layer=layers.at(name);
 auto&parameter=layer.params["@exv"+std::to_string(index)];
 parameter=std::to_string(v);
 layer.external[index]=numeric(parameter);
 layer.externalMask|=uint16_t(1u<<index);
}
void SceneImages::clearComposites(){
 if(readAhead)for(auto&entry:composites){
  auto& object=*entry.second;
  if(!object.members.empty())
   if(const auto& jpeg=object.members.front().jpegAnimation;jpeg&&!jpeg->loop)
    jpeg->cancelPrefetch();
  if(object.hasVideo){
   readAhead->discard(qlie::canonical(entry.first));
   object.closeVideoClips(readAhead);
  }
 }
 composites.clear();
}
void SceneImages::clear(bool keepBitmaps){
 const auto start=qlie::diagnostics?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
 const auto layerCount=layers.size(),bitmaps=cache.size(),animations=composites.size();
 layers.clear();
 if(!keepBitmaps)cache.clear();
 clearComposites();
 if constexpr (qlie::diagnostics){
  const auto ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
  if(ms>=1000.0/60)
   QLIE_LOGF("LOAD scene_clear_ms=%.3f layers=%zu bitmaps=%zu animations=%zu\n",ms,layerCount,bitmaps,animations);
 }
 }
void SceneImages::seekUiLayer(const std::string&name,double milliseconds){
 if(name.rfind("ui_",0)!=0)throw std::runtime_error("UI animation owner");
 auto&layer=layers.at(name);
 layer.milliseconds=milliseconds;layer.audioMilliseconds=milliseconds;
}
void SceneImages::resetUiAnimations(){
 for(auto&entry:layers){entry.second.milliseconds=0;entry.second.audioMilliseconds=-1;}
 }
std::vector<SceneSoundEvent> SceneImages::takeSoundEvents(){
 std::vector<SceneSoundEvent> result;
 for(auto&entry:layers){auto&layer=entry.second;
  int base=layer.params.count("dchannel")?std::stoi(layer.params.at("dchannel")):0;
  if(base<0||base>=16)throw std::runtime_error("Direct sound channel out of range");
  unsigned category=entry.first.rfind("chara",0)==0?1:2;
  auto type=layer.params.find("voltype");if(type!=layer.params.end()){if(type->second=="bgm")category=0;else if(type->second=="voice")category=1;else if(type->second=="se")category=2;}
  int volume=layer.params.count("vol")?int(std::stof(layer.params.at("vol"))*256/100):256;
  if(layer.audioStopPending){SceneSoundEvent sound;sound.stop=true;sound.channel=8+unsigned(base);result.push_back(sound);layer.audioStopPending=false;}
  if(!layer.composite)continue;
  auto&object=*layer.composite;auto i=layer.params.find("motion");
  const Motion*motion=findMotion(object.definition,i==layer.params.end()?"":i->second);
  if(!motion)continue;
  for(auto event:animationSoundEvents(*motion,layer.audioMilliseconds,layer.milliseconds)){
   if(unsigned(base)+event.channel>=16)throw std::runtime_error("Embedded sound channel out of range");
   SceneSoundEvent sound; sound.category=category;sound.stop=event.stop;sound.loop=event.loop;sound.channel=8+unsigned(base)+event.channel;sound.gain=std::clamp(int(event.gain*256)*volume/256,0,256)/256.f;
   if(!event.stop&&sound.gain==0)continue;
   if(!event.stop){if(event.resource>=object.sounds.size()||object.sounds[event.resource].empty())throw std::runtime_error("Embedded sound resource missing "+layer.path);
    sound.source="@abmp:"+std::to_string(event.resource)+":"+layer.path;sound.bytes=object.sounds[event.resource];
   }result.push_back(std::move(sound));
  }layer.audioMilliseconds=layer.milliseconds;
 }return result;
}
float SceneImages::value(const Layer&layer,const std::string&key,float fallback){
 auto tween=layer.tweens.find(key);
 if(tween==layer.tweens.end()){auto param=layer.params.find(key);if(param==layer.params.end())return fallback;
 if(key=="texfilter"){if(param->second=="pass")return 0;if(param->second=="point")return 1;if(param->second=="linear")return 2;}
 return numeric(param->second);}
 const auto&t=tween->second;double q=t.duration>0?std::clamp(t.elapsed/t.duration,0.,1.):1;
 if(q<1){
  const double power=double(t.power)/100;
  // A decaying oscillation approaches the target after the initial overshoot.
  const auto ease=t.mode==elasticTween
   ? std::optional<double>(1-std::pow(2.,-10*q)*std::cos(20.94395102393195*q)*power
                            -(1-q)*(1-power))
   : animationProgress(t.mode,power,q);
  if(!ease)throw std::runtime_error("Unsupported image tween mode");
  q=*ease;
 }
 if(key=="mulcolor"||key=="addcolor"){q=std::clamp(q,0.,1.);uint32_t result=0;for(unsigned shift=0;shift<24;shift+=8){int from=(uint32_t(t.from)>>shift)&255,to=(uint32_t(t.to)>>shift)&255;result|=uint32_t(from+(to-from)*q)<<shift;}return float(result);}
 return float(t.from+(t.to-t.from)*q);
}
void SceneImages::transition(Layer&layer,const Layer&before,bool position,bool color,const std::string&durationOverride){
 const auto durationParam=layer.params.find("time");
 const double duration=!durationOverride.empty()?numeric(durationOverride):
                       durationParam!=layer.params.end()?numeric(durationParam->second):0;
 unsigned mode=1;auto m=layer.params.find("move");if(m!=layer.params.end()){
  if(m->second=="step")mode=0;else if(m->second=="linear")mode=1;else if(m->second=="outquart"||m->second=="square")mode=3;else if(m->second=="inquart"||m->second=="invsqare")mode=4;
  else if(m->second=="outinquart")mode=7;
  else if(m->second=="inoutquart")mode=8;
  else if(m->second=="outback")mode=17;
  else if(m->second=="outelastic")mode=elasticTween;
  else {QLIE_LOG_LINE(<<"PENDING-IMAGE-TWEEN mode="<<m->second<<"\n");mode=0;}
 }
 float power=layer.params.count("movepow")?numeric(layer.params.at("movepow")):100;
 const auto moveLoop=layer.params.find("moveloop");
 const bool loop=moveLoop!=layer.params.end()&&moveLoop->second=="true";
 auto add=[&](const std::string&key,float fallback,bool repeat=false){float from=value(before,key,fallback);auto found=layer.params.find(key);float to=found==layer.params.end()?fallback:numeric(found->second);
  if(key=="x"||key=="y"||key=="z"){auto axial=layer.params.find(key=="x"?"ax":key=="y"?"ay":"az");if(axial!=layer.params.end())to+=numeric(axial->second);}
  if(duration>0&&from!=to)layer.tweens[key]={from,to,power,0,duration,mode,repeat};else {layer.tweens.erase(key);if(key=="x"||key=="y"||key=="z")layer.tweens[key]={to,to,power,0,0,mode};}
 };
 if(position){add("x",640,loop);add("y",360,loop);add("z",0,loop);add("scalex",100,loop);add("scaley",100,loop);add("scalez",100,loop);add("rotx",0,loop);add("roty",0,loop);add("rotz",0,loop);add("pri",0,loop);}
 if(color){add("alpha",255);add("addcolor",0);add("mulcolor",0xffffff);}
}
void SceneImages::update(double ms,uint64_t now){for(auto&entry:layers){auto&layer=entry.second;
 double speed=layer.params.count("speed")?numeric(layer.params.at("speed")):100;
 // The portrait exits at 3750 ms in the card's motion. Match its exit to
 // the 5000 ms script hold without changing this layer's authored speed.
 if(layer.path==eyecatchPath)speed*=0.75;
 // Embedded motions can advance to the first visible video key before waiting.
 const bool waitingForVideo=layer.videoStart==VideoStart::AwaitingPresentation||
  (layer.videoStart==VideoStart::AwaitingSample&&layer.composite&&layer.composite->standaloneVideo);
 double elapsed=waitingForVideo?0.:ms;
 if(layer.videoFirstPresentedAt){
  // The next frame interval may include time before the first submission.
  if(now)elapsed=std::min(elapsed,double(now-std::min(now,*layer.videoFirstPresentedAt)));
  layer.videoFirstPresentedAt.reset();
 }
 layer.milliseconds+=elapsed*std::max(0.,speed)/100;
 if(layer.waveMilliseconds>=0)layer.waveMilliseconds+=ms;
 if(layer.extension)layer.extensionMilliseconds+=ms*std::max(0.,speed)/100;
 for(auto&entry:layer.tweens){auto&t=entry.second;
  t.elapsed=t.loop&&t.duration>0?std::fmod(t.elapsed+ms,t.duration):std::min(t.duration,t.elapsed+ms);
 }
 if(layer.params.count("@hiding")&&layer.params.at("@hiding")=="true"&&layer.composite){auto*motion=findMotion(layer.composite->definition,"*Disable");if(motion){auto samples=sampleMotion(*motion,layer.milliseconds);if(std::none_of(samples.begin(),samples.end(),[](auto&sample){return sample.kind!=0;})){layer.params["show"]="false";layer.params.erase("@hiding");}}}
 }
 // Keep loaded animation data available, but inactive composites no longer
 // need an open video decoder or its decoded frame.
 const auto start=qlie::diagnostics?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
 size_t closed=0;
 for(auto entry=composites.begin();entry!=composites.end();){
  auto&object=entry->second;
  if(object.use_count()==1){
   closed+=object->closeVideoClips(readAhead);
   if(object->standaloneVideo){
    if(readAhead)readAhead->retire(std::move(object));
    entry=composites.erase(entry);
    continue;
   }
  }
  ++entry;
 }
 if(qlie::diagnostics&&closed){
  const auto ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
  if(ms>=1000.0/60)QLIE_LOGF("LOAD video_cleanup_ms=%.3f clips=%zu\n",ms,closed);
 }
}
void SceneImages::clearWave(Layer&layer){
 for(auto entry=layer.params.lower_bound("wave_");entry!=layer.params.end()&&entry->first.rfind("wave_",0)==0;)
  entry=layer.params.erase(entry);
 layer.waveMilliseconds=-1;
}
void SceneImages::setWave(Layer&layer,std::string recipe){
 if(recipe.size()>=2&&((recipe.front()=='['&&recipe.back()==']')||
                      (recipe.front()=='"'&&recipe.back()=='"')))recipe=recipe.substr(1,recipe.size()-2);
 const auto named=waveRecipes.find(recipe);
 if(named!=waveRecipes.end())recipe=named->second;
 clearWave(layer);
 if(recipe.empty()||recipe=="none")return;
 for(const auto&item:split(recipe,',')){
  const auto separator=item.find(':');
  if(separator!=item.npos)layer.params["wave_"+item.substr(0,separator)]=item.substr(separator+1);
 }
 if(layer.params.count("wave_mode"))layer.waveMilliseconds=0;
}
std::array<float,3> SceneImages::sampleWave(const Layer&layer){
 const auto mode=layer.params.find("wave_mode");
 if(mode==layer.params.end()||mode->second=="none")return {};
 const double waveTime=(layer.waveMilliseconds>=0?layer.waveMilliseconds:layer.milliseconds)-value(layer,"wave_delay",0);
 const bool unlimited=layer.params.count("wave_time")&&layer.params.at("wave_time")=="infinity";
 const double waveDuration=unlimited?0:value(layer,"wave_time",0);
 const bool repeat=unlimited||(layer.params.count("wave_infinity")&&layer.params.at("wave_infinity")=="true");
 if(waveTime<0||(!repeat&&waveTime>=waveDuration))return {};
 const auto phase=waveTime/std::max(1.f,value(layer,"wave_cycle",100));
 const auto fade=layer.params.find("wave_fade");
 const auto elapsed=unlimited?0:std::clamp(waveTime/std::max(1.,waveDuration),0.,1.);
 const double envelope=fade==layer.params.end()?1:fade->second=="in"||fade->second=="inlinear"?elapsed:
                       fade->second=="out"||fade->second=="outlinear"?1-elapsed:1;
 const auto amplitude=[&](unsigned axis){
  if(mode->second=="sin"||mode->second=="abssin"){
   constexpr double tau=6.283185307179586;
   const auto sine=std::sin(phase*tau);
   return mode->second=="abssin"?std::abs(sine):sine;
  }
  static const auto random=particleRandomTable();
  const auto step=unsigned(std::fmod(std::floor(phase),1024.));
  const auto sample=[&](unsigned offset){return double(random[(step+axis*239+offset)&1023]&0xffff)/32767.5-1;};
  if(mode->second=="randombezier"){
   const auto u=phase-std::floor(phase),t=u*u*(3-2*u);
   return sample(0)+(sample(1)-sample(0))*t;
  }
  return sample(0);
 };
 return {float(amplitude(0)*envelope*value(layer,"wave_x",0)),
         float(amplitude(1)*envelope*value(layer,"wave_y",0)),
         float(amplitude(2)*envelope*value(layer,"wave_z",0))};
}
bool SceneImages::cameraCommand(const std::string&arguments){
 const auto resetCamera=[](Layer&layer){
  layer=Layer{};
  layer.params={{"show","false"},{"x","0"},{"y","0"},{"z","0"},{"scalex","100"},{"scaley","100"},
   {"rotz","0"},{"pri1","-100"},{"pri2","999"},{"move","linear"},{"time","0"},{"texfilter","pass"}};
 };
 auto&camera=layers["camera"];
 if(camera.params.empty())resetCamera(camera);
 auto before=camera;
 const char*sourceKeys[]={"ax","ay","az","zoomx","zoomy","rotz"};
 const char*transformKeys[]={"x","y","z","scalex","scaley","rotz"};
 auto duration=camera.params["time"];
 bool moved=false;
 for(const auto&field:sceneFields(expand(arguments,"camera"))){
  const auto colon=field.find(':');
  if(colon==field.npos)throw std::runtime_error("Unknown camera template "+field);
  const auto key=field.substr(0,colon),value=field.substr(colon+1);
  if(key=="clear"&&value=="def"){
   resetCamera(camera);
   before=camera;
   duration="0";
   moved=false;
   continue;
  }
  if(key=="genfilter"){setWave(camera,value);continue;}
  if(game_profile::extendedCameraFields&&key=="gmode1"){clearWave(camera);camera.milliseconds=0;camera.params["wave_mode"]=value;continue;}
  if(game_profile::extendedCameraFields&&key.size()>2&&key.front()=='g'&&key.back()=='1'){
   camera.params["wave_"+key.substr(1,key.size()-2)]=value;
   continue;
  }
  if(key=="time")camera.params[key]=duration=value;
  if(key=="movetime")duration=value;
  if(key=="pri1"||key=="pri2"||key=="move"||key=="movepow"||key=="texfilter")camera.params[key]=value;
  for(unsigned i=0;i<6;++i){
   if(key==sourceKeys[i]){camera.params[transformKeys[i]]=value;moved=true;}
   if(key=="b"+std::string(sourceKeys[i])){before.params[transformKeys[i]]=value;before.tweens.erase(transformKeys[i]);moved=true;}
  }
 }
 if(moved){
  const auto baseTime=camera.params["time"];
  camera.params["time"]=duration.empty()?"0":duration;
  transition(camera,before,true,false);
  camera.params["time"]=baseTime.empty()?"0":baseTime;
 }
 return true;
}
SpeakerStyle SceneImages::speakerStyle()const{
 const auto found=layers.find("name");
 if(found==layers.end()){
  if(const auto*legacy=game_profile::story.legacyAvg)
   return {int(legacy->speakerX),int(legacy->speakerY),legacy->speakerSize,legacy->speakerColor};
  return {};
 }
 const auto&layer=found->second;
 return {int(value(layer,"x",200)*captureWidth/canvas[0]),int(value(layer,"y",570)*captureHeight/canvas[1]),
         unsigned(value(layer,"fontsizeh",26)*captureHeight/canvas[1]),unsigned(value(layer,"fontcolor",0xffffff))};
}
bool SceneImages::command(const std::string&line,bool startVideoOnPresentation){auto p=line.find(44);
 auto cmd=line.substr(1,p-1);
 if(p!=line.npos&&hasCamera&&cmd=="camera")return cameraCommand(line.substr(p+1));
 if(p!=line.npos&&hasNameText&&cmd=="name"){
  auto&name=layers[cmd];
  name.params["show"]="false";
  for(const auto&field:split(expand(line.substr(p+1),"nametext"),',')){
   const auto colon=field.find(':');
   if(colon==field.npos)throw std::runtime_error("Unknown name template "+field);
   name.params[field.substr(0,colon)]=field.substr(colon+1);
  }
  return true;
 }
 bool chara=cmd.rfind("chara",0)==0,face=cmd=="face",message=cmd=="message",ui=cmd.rfind("ui_",0)==0;
 if(!ui&&!chara&&!face&&!message&&cmd.rfind("bg",0)!=0&&cmd!="effect"&&cmd!="env"&&!imageObjects.count(cmd))return false;
 const bool multipart=splitCharacters.count(cmd)!=0;
 auto args=sceneFields(expand(p==line.npos?"":line.substr(p+1),multipart?"chara8e":chara?"chara":face?"face":message?"message":"image"));
 if(face)resolveFaceBitmapBase(args,false);
 std::shared_ptr<const Image> snapshot;
 if constexpr(game_profile::captureReplacements){
  const auto capture=[](const std::string& field){
   return field.rfind("rep0:",0)==0&&isCaptureReplacement(std::string_view(field).substr(5));
  };
  if(std::any_of(args.begin(),args.end(),capture)){
   // GameThreadImageZ,999 samples the scene below the message window
   // before loading the effect that owns this snapshot.
   Image image{captureWidth,captureHeight,qlie::Bytes(captureBytes)};
   for(size_t i=0;i<captureBytes;i+=4){
    image.pixels[i]=35;image.pixels[i+1]=25;image.pixels[i+2]=20;image.pixels[i+3]=255;
   }
   drawThumbnail(image.pixels,999);
   snapshot=sceneBitmap(std::move(image));
  }
 }
 auto&l=layers[cmd];
 auto resetVideoStart=[&]{
  const bool video=(l.composite&&l.composite->hasVideo)||l.replacementVideo;
  l.videoStart=startVideoOnPresentation&&video?VideoStart::AwaitingSample:VideoStart::None;
  l.videoSampledForPresentation=false;
  l.videoFirstPresentedAt.reset();
 };
 const std::map<std::string,std::string> faceDefaults{{"mode","auto"},{"disp","once"},{"show","false"},{"x","0"},{"y","0"},{"scalex","100"},{"scaley","100"},{"alpha","255"},{"pri","0"},{"align","left:top"},{"@face-active","false"}};
 // Imo_Image_DefaultParam is merged by clear:def, including animation state.
 static const std::map<std::string,std::string> imageDefaults{
  {"show","false"},{"x","0"},{"y","0"},{"z","0"},{"ax","0"},{"ay","0"},{"az","0"},
  {"scalex","100"},{"scaley","100"},{"scalez","100"},{"rotx","0"},{"roty","0"},{"rotz","0"},
  {"pri","0"},{"align","left:top"},{"motion","0"},{"time","0"},{"move","linear"},{"movepow","100"},
  {"file","none"},{"texfilter","pass"},{"alpha","$FF"},{"addcolor","$000000"},{"mulcolor","$FFFFFF"},
  {"speed","100"},{"imgfilter","none"},{"vol","100"},{"voltype","se"},{"dchannel","0"}};
 // Imo_Message_DefaultParam used by the scripted clear:def command.
 static const std::map<std::string,std::string> messageDefaults{
  {"mode","cls"},{"show","false"},{"x","0"},{"y","0"},{"z","0"},
  {"scalex","100"},{"scaley","100"},{"alpha","255"},{"pri","1100"},
  {"align","left:top"},{"motion","0"},{"file","none"},
  {"textarea","800:600"},{"fontsize","24:24"},{"fontcolor","$FFFFFF"},{"fontno","0"}};
 // Imo_Chara_DefaultParam uses a visible, bottom-centred empty layer.
 static const auto charaDefaults=[] {
  auto defaults=imageDefaults;
  defaults["show"]="true";
  defaults["align"]="center:bottom";
  defaults["base"]="none";
  defaults["id"]="none";
  defaults.erase("voltype");
  return defaults;
 }();
 if(face&&l.params.empty())l.params=faceDefaults;
 if(message&&l.params.empty())l.params={{"mode","cls"},{"show","false"},{"x","0"},{"y",std::to_string(canvas[1])},{"scalex","100"},{"scaley","100"},{"alpha","255"},{"pri","1100"},{"align","left:top"},{"textarea","920:300"},{"fontsize","26:26"},{"fontcolor","$FFFFFF"}};
 if(l.params.empty())l.params={{"x",std::to_string(ui?0:canvas[0]/2)},{"y",std::to_string(ui?0:chara?canvas[1]:canvas[1]/2)},{"scalex","100"},{"scaley","100"},{"alpha","255"},{"pri",chara?"500":"0"},{"show","true"},{"align",chara?"center:bottom":(ui||cmd=="effect")?"left:top":"center:center"}};
#ifdef QLIE_PROFILE_WHJ6
 if(multipart){
  const auto supplied=[&](const char* key){
   const auto prefix=std::string(key)+":";
   return std::any_of(args.begin(),args.end(),[&](const auto& field){
    return field.rfind(prefix,0)==0&&field.size()>prefix.size();
   });
  };
  // Imo_Chara8e_Refresh_Main resets retained motions before merging fields.
  // Explicit motions in this command must survive regardless of field order.
  const bool show=supplied("show");
  if(show||supplied("base")){
   l.params["motion"]="def";l.params["motionkeep"]="false";l.params["speed"]="100";
   l.milliseconds=0;l.audioMilliseconds=-1;
  }
  if(show){
   l.params["extmotion"]="def";l.params["extmotionkeep"]="false";
   l.extension.reset();l.extensionMilliseconds=0;
  }
 }
#endif
 auto resetsMotion=[&](const char*key,const char*keep){
  const auto motion=l.params.find(key);
  return motion!=l.params.end()&&motion->second!="def"&&motion->second!="0"&&
   motion->second.find('+')==std::string::npos&&motion->second.find("＋")==std::string::npos&&
   (!l.params.count(keep)||l.params.at(keep)!="true");
 };
 if(chara&&resetsMotion("motion","motionkeep")){
  l.params["motion"]="def";l.milliseconds=0;l.audioMilliseconds=-1;
 }
 if(!game_profile::explicitCharacterExtensions&&multipart&&resetsMotion("extmotion","extmotionkeep"))l.params["extmotion"]="def";
 if(multipart){
  std::map<std::string,std::string> parts;
  for(const auto&param:l.params)if(characterPart(param.first))parts.insert(param);
  if(collectCharacterParts(args,parts)){
   const auto name=characterPartsName(parts);
   for(unsigned i=0;i<8;++i)l.params.erase("file"+std::to_string(i));
   args.push_back("file:"+name);
   for(const auto&part:parts)args.push_back(part.first+":"+part.second);
  }
 }
 Layer before=l;bool file=false,baseChanged=false,position=false,color=false,messageShow=false,messageMotion=false;
 const unsigned replacementSlots=game_profile::story.legacyAvg?8:4;
 std::array<bool,8> replacementChanged{};
 auto clearIndexedReplacements=[&]{
  if constexpr(indexedImageReplacements)for(unsigned i=1;i<replacementSlots;++i){
   if(l.params.erase("rep"+std::to_string(i)))l.uiSlots.erase(i);
   replacementChanged[i]=false;
  }
 };
 bool startExtension=false;
 std::string colorTime,moveTime,onceTime;
 std::map<std::string,std::string> beginPosition;
 if(std::any_of(args.begin(),args.end(),[](const std::string&arg){return arg.rfind("file:",0)==0;})){
  // Imo_Image_Refresh_Main restores the default motion before merging file fields.
  if(!chara&&!face&&!message&&!ui)l.params["motion"]="0";
  l.replacementVideo.reset();l.scriptReplacement.reset();l.params.erase("@replacement");
  if(game_profile::story.legacyAvg&&cmd.rfind("ui_avg1_",0)==0)l.uiSlots.clear();
  clearIndexedReplacements();
  for(unsigned i=0;i<replacementSlots;i++)l.params.erase("rep"+std::to_string(i));
 }
 for(auto&s:args){if(s.empty())continue;
 auto c=s.find(58);
 if(c==s.npos)throw std::runtime_error("Unknown image template "+s);
 auto key=s.substr(0,c),v=s.substr(c+1);
 // Imo_Image_Excute keeps only the first value after the property name.
 if(key=="file"&&!chara)v=split(v,':').front();
 if(game_profile::malformedLayerPriority&&key=="addpri"){
  try{(void)numeric(v);}
  catch(const std::invalid_argument&){v="0";}
  catch(const std::out_of_range&){v="0";}
 }
 if(multipart&&characterPart(key)){
  if(v=="none")l.params.erase(key);
  else l.params[key]=v;
  continue;
 }
 if(key.size()==4&&key.rfind("rep",0)==0&&key[3]>='0'&&unsigned(key[3]-'0')<replacementSlots){
  if(indexedImageReplacements&&(v.empty()||v=="pass"))continue;
  replacementChanged[key[3]-'0']=true;
 }
 if(key=="clear"&&v=="def"&&!face&&!ui){
  l=Layer{};
  l.params=message?messageDefaults:chara?charaDefaults:imageDefaults;
  file=baseChanged=position=color=messageShow=messageMotion=false;
  colorTime.clear();moveTime.clear();onceTime.clear();beginPosition.clear();startExtension=false;
  replacementChanged.fill(false);continue;
 }
 if(face&&key=="clear"&&v=="def"){l=Layer{};l.params=faceDefaults;continue;}
 if(key=="imgfilter"){
  setImageFilter(l.params,key,v);
  continue;
 }
 if(message&&(key=="textarea"||key=="fontsize"||key=="oncefontsize")){
  const auto parts=split(v,':');
  const auto prefix=key=="oncefontsize"?"@oncefontsize":key;
  l.params[prefix+"w"]=parts[0];
  l.params[prefix+"h"]=parts.size()>1?parts[1]:parts[0];
  continue;
 }
 if(message&&(key=="textareaw"||key=="textareah"||key=="fontsizew"||key=="fontsizeh")){
  l.params[key]=v;
  continue;
 }
 if(message&&(key=="oncefontsizew"||key=="oncefontsizeh"||key=="oncefontcolor"||key=="oncefontno")){
  l.params["@"+key]=v;
  continue;
 }
 if(key=="colortime"||key=="movetime"||key=="oncetime"){
  if(key=="oncetime"&&game_profile::separateLayerTiming){onceTime=v;continue;}
  if(key=="colortime"||(key=="oncetime"&&colorTime.empty()))colorTime=v;
  if(key=="movetime"||(key=="oncetime"&&moveTime.empty()))moveTime=v;
  continue;
 }
 if(key=="moveloop"){l.params[key]=v;continue;}
 if(key.size()==6&&key.rfind("value",0)==0&&key.back()>='0'&&key.back()<='9'){
  const unsigned index=key.back()-'0';
  l.params["@exv"+std::to_string(index)]=v;
  l.external[index]=numeric(v);l.externalMask|=uint16_t(1u<<index);
  continue;
 }
 if(!key.empty()&&key.front()=='b'){
  static const std::set<std::string> startKeys{"bx","by","bz","bax","bay","baz",
   "bscalex","bscaley","bscalez","brotx","broty","brotz","bpri"};
  if(startKeys.count(key)){beginPosition[key.substr(1)]=v;position=true;continue;}
 }
 if(chara&&key=="motionkeep"){l.params[key]=v;continue;}
 if(multipart&&(key=="hide"||key=="extfile"||key=="extmotion"||key=="extmotionkeep"||
                  key=="extax"||key=="extay"||key=="extaz"||key=="extsx"||key=="extsy")){
  l.params[key]=v;
  if(key=="extfile"){
   l.extension.reset();
   if constexpr (!game_profile::explicitCharacterExtensions){
    l.params["extmotion"]="def";l.params["extmotionkeep"]="false";
   }
  }
  if(game_profile::explicitCharacterExtensions&&key=="hide")l.extension.reset();
  if(key=="extmotion"){startExtension=true;l.extensionMilliseconds=0;l.params["extmotionkeep"]="false";}
  continue;
 }
 if(key=="balpha"||key=="baddcolor"||key=="bmulcolor"){
  before.params[key.substr(1)]=v;
  before.tweens.erase(key.substr(1));
  color=true;
  continue;
 }
 if(key=="genfilter"){setWave(l,v);continue;}
 if(key=="imgfilterbase"){
  l.params[key]=v;
  continue;
 }
 if(key=="imgfilter0"||key=="imgfilter1"||key=="imgfilter2"||key=="imgfilter3"||key=="blend"){
  l.params[key]=v;
  continue;
 }
 if(key=="clear"){l.filtered={};l.params.erase("@portrait");l.params.erase("@replacement");l.replacementVideo.reset();l.scriptReplacement.reset();l.path.clear();
 clearIndexedReplacements();
 l.pixels.reset();
 l.composite.reset();
 l.params["show"]="false";
 resetVideoStart();
 continue;
 }
 if(message&&(key=="textareaw"||key=="textareah"||key=="fontsizew"||key=="fontsizeh")){
  const auto pairKey=key.substr(0,key.size()-1);
  auto pair=split(l.params.at(pairKey),':');
  if(pair.size()==1)pair.push_back(pair.front());
  pair[key.back()=='h']=v;
  l.params[pairKey]=pair[0]+":"+pair[1];
  continue;
 }
 if(game_profile::explicitCharacterExtensions&&multipart&&key=="show")l.extension.reset();
 l.params[key]=v;
 if(message&&key=="show")messageShow=true;
 if(key=="file"){l.filtered={};file=true;if(face)l.params["@face-active"]="true";}
 if((chara||face)&&key=="base")baseChanged=true;
 if(multipart&&key=="motionkeep")continue;
 if(key=="x"||key=="y"||key=="z"||key=="ax"||key=="ay"||key=="az"||key=="scalex"||key=="scaley"||key=="scalez"||key=="rotx"||key=="roty"||key=="rotz"||key=="pri")position=true;
 if(key=="alpha"||key=="mulcolor"||key=="addcolor")color=true;
 if(key=="vol"&&std::stof(v)==0)l.audioStopPending=true;
 if(key=="motion"){l.milliseconds=0;l.audioMilliseconds=-1;if(chara)l.params["motionkeep"]="false";messageMotion=message;}
 if(key!="rep0"&&key!="rep1"&&key!="rep2"&&key!="rep3"&&key!="textarea"&&key!="fontsize"&&key!="fontcolor"&&key!="fontno"&&key!="trans"&&key!="id"&&key!="mode"&&key!="disp"&&key!="base"&&key!="time"&&key!="speed"&&key!="move"&&key!="movepow"&&key!="ax"&&key!="ay"&&key!="az"&&key!="z"&&key!="scalez"&&key!="rotx"&&key!="roty"&&key!="vol"&&key!="voltype"&&key!="dchannel"&&key!="motion"&&key!="file"&&key!="x"&&key!="y"&&key!="scalex"&&key!="scaley"&&key!="alpha"&&key!="show"&&key!="pri"&&key!="align"&&key!="alignx"&&key!="aligny"&&key!="texfilter"&&key!="rotz"&&key!="mulcolor"&&key!="addcolor")QLIE_LOG_LINE(<<"PENDING-IMAGE-PROPERTY "<<cmd<<" "<<key<<"="<<v<<"\n");
 }
 auto applyMessageVisibility=[&]{
  if(!messageShow||!l.composite)return;
  const std::string mode=l.params["show"]=="true"?"*Enable":"*Disable";
  if(findMotion(l.composite->definition,mode)){l.params["motion"]=mode;l.milliseconds=0;l.audioMilliseconds=-1;
   if(mode=="*Disable"){l.params["show"]="true";l.params["@hiding"]="true";}else l.params.erase("@hiding");
  }
 };
 if(!file)applyMessageVisibility();
 // WHJ4's Imo_Image_00File loads each numbered replacement into its own slot.
 for(unsigned i=0;i<replacementSlots;i++)if(replacementChanged[i]){
  const auto&replacement=l.params.at("rep"+std::to_string(i));
  if(snapshot&&i==0&&isCaptureReplacement(replacement)){
   l.params["@replacement"]=captureReplacement;
   l.replacementVideo.reset();
   l.scriptReplacement=std::move(snapshot);
   continue;
  }
  const auto path=imageReplacementPath(assets,replacement);
  if((indexedImageReplacements||game_profile::story.legacyAvg)&&i!=0){
   if(path.empty()){
    if constexpr(indexedImageReplacements)l.uiSlots[i]=std::make_shared<Image>();
    else l.uiSlots.erase(i);
   }
   else {
    prepareUiBitmap(path);
    l.uiSlots[i]=cache.at(path);
    if(!indexedImageReplacements)l.params["rep"+std::to_string(i)]=path;
   }
  }else loadReplacement(l,path);
 }
 if(!beginPosition.empty()){
  for(const auto&[key,val]:beginPosition){
   before.params[key]=val;before.tweens.erase(key);
  }
  constexpr const char*base[]={"x","y","z"};
  constexpr const char*offset[]={"ax","ay","az"};
  const float defaults[]={canvas[0]/2.f,canvas[1]/2.f,0};
  for(unsigned axis=0;axis<3;++axis){
   const auto current=beginPosition.find(base[axis]),delta=beginPosition.find(offset[axis]);
   if(current==beginPosition.end()&&delta==beginPosition.end())continue;
   const auto existing=l.params.find(base[axis]);
   const auto existingOffset=l.params.find(offset[axis]);
   const float from=current!=beginPosition.end()?numeric(current->second):existing!=l.params.end()?numeric(existing->second):defaults[axis];
   const float step=delta!=beginPosition.end()?numeric(delta->second):existingOffset!=l.params.end()?numeric(existingOffset->second):0;
   before.params[base[axis]]=std::to_string(from+step);
   before.tweens.erase(base[axis]);
  }
 }
 if(multipart&&l.params.count("extfile")&&l.params.count("extmotion")&&
    l.params.at("extmotion")!="def"&&
    (game_profile::explicitCharacterExtensions?(startExtension&&(!l.params.count("hide")||l.params.at("hide")!="true")):!l.extension))
  loadCharacterExtension(l,l.params.at("extfile"));
 if(position||color){
  const auto& positionDuration=moveTime.empty()?onceTime:moveTime;
  const auto& colorDuration=colorTime.empty()?onceTime:colorTime;
  if(position&&color&&positionDuration!=colorDuration){
   transition(l,before,true,false,positionDuration);
   transition(l,before,false,true,colorDuration);
  }else{
   transition(l,before,position,color,position?positionDuration:colorDuration);
  }
 }
 auto loadBase=[&](){auto base=l.params.find("base");if((!chara&&!face)||base==l.params.end()||base->second=="none"||base->second.empty())return false;
  std::string path=(face?(game_profile::story.legacyAvg?"":"face/"):"chara/")+base->second;if(!assets.exists(path)&&assets.exists(path+".b"))path+=".b";
  if(!assets.exists(path)){
#ifdef QLIE_PROFILE_WHJ3
   // Chapter 11 names a portrait as its motion base. The separately selected
   // bitmap and the layer's movement provide the authored entrance.
   if(multipart&&l.pixels&&base->second=="アリス_小_メイド2_01通常01"){
    l.params.erase(base);
    return false;
   }
#endif
   throw std::runtime_error("Missing character base "+path);
  }
  auto loaded=sceneComposite(path);
  // Multipart file changes replace slot zero without restarting the base motion.
  const bool keepMotion=l.params.count("motionkeep")&&l.params.at("motionkeep")=="true";
  const bool preserve=loaded==l.composite&&(keepMotion||(multipart&&!baseChanged));
  l.composite=std::move(loaded);l.path=path;
  if(!preserve){l.milliseconds=0;l.audioMilliseconds=-1;resetVideoStart();}
  return true;
 };
 if(baseChanged&&!file){if(!loadBase()){l.composite.reset();auto portrait=l.params.find("@portrait");l.path=portrait==l.params.end()?"":portrait->second;resetVideoStart();}return true;}
 if(!file&&before.replacementVideo!=l.replacementVideo)resetVideoStart();
 if(file){std::string f=l.params["file"];
 if(f=="none"||f=="none:none"){l.params.erase("@portrait");l.params.erase("@replacement");l.replacementVideo.reset();l.scriptReplacement.reset();l.path.clear();
 if(message&&l.params.erase("@hiding")&&!messageShow)l.params["show"]="false";
 l.pixels.reset();
 l.composite.reset();
 resetVideoStart();
 return true;
 }if(chara)f=characterImageName(f,l.prefix);
 const std::string requested=(ui?"":chara?"chara/":face?(game_profile::story.legacyAvg?game_profile::story.legacyAvg->faceDirectory:"face/"):message?(alternateMessageWindow?"avg2/window/":"avg/window/"):"image/")+f;
 auto path=sceneResource(assets,requested,false);
 if(path.empty())throw std::runtime_error("Missing image "+requested);
 if(message&&path!=l.path){
  // A window's pending hide and animation belong to its own resource.
  if(l.params.erase("@hiding")&&!messageShow)l.params["show"]="false";
  if(!messageMotion)l.params["motion"]="0";
 }
 l.path=path;
 if(chara||face)l.params["@portrait"]=path;
 if(sceneCompositePath(path)){l.pixels.reset();
 l.composite=sceneComposite(path);
 l.milliseconds=0;
 l.audioMilliseconds=-1;
 resetVideoStart();
 applyMessageVisibility();
 return true;
 }auto it=cache.find(path);
 const bool cacheMiss=it==cache.end();
 if(cacheMiss)it=cache.emplace(path,loadBitmap(path)).first;
 l.pixels=it->second;
 if(loadBase())return true;
 l.composite.reset();
 l.milliseconds=0;
 l.audioMilliseconds=-1;
 resetVideoStart();
 if(qlie::diagnostics&&cacheMiss){
  std::ostringstream line;
  line<<"IMAGE loaded "<<path<<' '<<l.pixels->width<<'x'<<l.pixels->height<<'\n';
  const auto message=line.str();
  std::fwrite(message.data(),1,message.size(),stderr);
 }
 }return true;
 }
void SceneImages::beginPage(){
 faceWarning=false;
 auto face=layers.find("face");
 if(face!=layers.end())face->second.params["@face-active"]="false";
 auto message=layers.find("message");
 if(message!=layers.end())for(auto key:{"@oncefontsizew","@oncefontsizeh","@oncefontcolor","@oncefontno"})
  message->second.params.erase(key);
}
std::string SceneImages::mappedFace(std::string file)const{
 if(file.rfind("chara/",0)==0)file.erase(0,6);
 for(auto&entry:faceRepFile){size_t pos=0;while((pos=file.find(entry.first,pos))!=file.npos){file.replace(pos,entry.first.size(),entry.second);pos+=entry.second.size();}}
 return file;
}
std::string SceneImages::faceResource(const std::string&name,bool packedOnly)const{
 for(auto ext:{"",".png",".b",".argb"}){
  auto path="face/"+name+ext;
  if(packedOnly?assets.inPack(path):assets.exists(path))return path;
 }
 return {};
}
void SceneImages::resolveFaceBitmapBase(std::vector<std::string>& args,bool packedOnly)const{
 if(game_profile::story.legacyAvg)return;
 const auto base=std::find_if(args.rbegin(),args.rend(),[](const auto& field){
  return field.rfind("base:",0)==0;
 });
 if(base==args.rend())return;
 const auto name=base->substr(5);
 if(name.empty()||name=="none")return;
 const auto requested="face/"+name;
 const auto exists=[&](const std::string& path){
  return packedOnly?assets.inPack(path):assets.exists(path);
 };
 // Keep an authored animation when the same portrait also has a bitmap.
 if((sceneCompositePath(requested)&&exists(requested))||exists(requested+".b"))return;
 auto bitmap=sceneResource(assets,requested,packedOnly);
 if(bitmap.empty())bitmap=faceResource(name,packedOnly);
 if(bitmap.empty()||sceneCompositePath(bitmap))return;
 *base="base:none";
 if(std::none_of(args.begin(),args.end(),[](const auto& field){
  return field.rfind("file:",0)==0;
 }))args.push_back("file:"+bitmap.substr(5));
}
std::string SceneImages::legacyFaceResource(const std::string&body,bool packedOnly)const{
 if(body.rfind("charaimage/",0)!=0)return {};
 auto filename=body.substr(body.rfind('/')+1);
 const auto actorEnd=filename.find('_');
 if(actorEnd==std::string::npos)return {};
 const auto distanceEnd=filename.find('_',actorEnd+1);
 if(distanceEnd==std::string::npos)return {};
 const auto actor=filename.substr(0,actorEnd);
 const std::string root=std::string(game_profile::story.legacyAvg->faceDirectory)+actor+"/";
 auto path=sceneResource(assets,root+actor+"_中"+filename.substr(distanceEnd),packedOnly);
 if(path.empty())path=sceneResource(assets,root+"default.png",packedOnly);
 return path;
}
std::optional<std::string> SceneImages::selectFace(const std::string&speaker,const std::string&voice,bool deferCold){
 auto face=layers.find("face");if(face==layers.end())return {};auto&params=face->second.params;
 if(params.at("mode")!="auto"||params.at("show")!="true"||params.at("@face-active")=="true")return {};
 faceWarning=true;std::string id=faceType?voice:speaker;
 if(id.rfind("【",0)==0){id.erase(0,std::string("【").size());auto end=id.find("】");if(end!=id.npos)id.resize(end);}
 if(id.rfind("％",0)==0)id.erase(0,std::string("％").size());
 for(auto&entry:faceRepId)if(id.find(entry.first)!=id.npos){id=entry.second;break;}
 auto suffix=id.find("＠");if(suffix!=id.npos)id.resize(suffix);
 if(const auto*legacy=game_profile::story.legacyAvg){
  std::string resolved;
  if(!id.empty())for(const auto&[layerName,layer]:layers){
   if(layerName.rfind("ui_avg1_chara",0)!=0)continue;
   auto actor=layer.params.find("id");
   if(actor==layer.params.end()||actor->second!=id)continue;
   auto sprite=layer.params.find("@replacement");
   resolved=legacyFaceResource(sprite==layer.params.end()?layer.path:sprite->second,false);
   break;
  }
  if(resolved.empty()){
   if(face->second.pixels)command("^face,file:none,id:none");
   return {};
  }
  if(deferCold&&readAhead&&!cache.count(resolved)&&!readAhead->ready(qlie::canonical(resolved)))return resolved;
  const auto previous=params.find("@portrait");
  const bool sameFile=previous!=params.end()&&previous->second==resolved;
  const auto previousId=params.find("id");
  const bool sameActor=previousId!=params.end()&&previousId->second==id;
  std::string text="^face,id:"+id+",motion:"+(sameActor?(sameFile?"FaceContinue":"FaceChange"):"CharaChange");
  if(!face->second.composite)text+=",base:"+std::string(legacy->faceAnimation);
  if(!sameFile||!face->second.composite)
   text+=",file:"+resolved.substr(std::string_view(legacy->faceDirectory).size());
  command(std::move(text));
  return {};
 }
 if(id.empty())return {};
 std::string file;
 for(auto&entry:layers)if(entry.first.rfind("chara",0)==0&&entry.second.params.count("id")&&entry.second.params.at("id")==id&&entry.second.params.count("@portrait")){file=entry.second.params.at("@portrait");break;}
 if(file.empty())for(auto&entry:layers)if(entry.first.rfind("chara",0)==0&&entry.second.params.count("@portrait")&&entry.second.params.at("@portrait").find(id)!=id.npos){file=entry.second.params.at("@portrait");break;}
 if(file.empty())return {};
 file=mappedFace(std::move(file));
 auto resolved=faceResource(file,false);
 if(resolved.empty()&&!faceDefaultFile.empty()){auto fallback=faceDefaultFile;size_t pos=0;while((pos=fallback.find("[id]"))!=fallback.npos){fallback.replace(pos,4,id);pos+=id.size();}resolved=faceResource(fallback,false);}
 if(resolved.empty()){QLIE_LOG_LINE(<<"PENDING-FACE unresolved candidate="<<file<<"\n");return {};}
 if(deferCold&&readAhead&&!cache.count(resolved)&&!composites.count(resolved)&&!readAhead->ready(qlie::canonical(resolved)))return resolved;
 command("^face,file:"+resolved.substr(5));
 return {};
}
std::pair<unsigned,unsigned> SceneImages::dimensions(const std::string&name)const{const auto&layer=layers.at(name);if(layer.composite){
 if(layer.composite->standaloneVideo){
  const auto&clip=layer.composite->videoClip(0,layer.composite->members.front(),readAhead);
  if(clip.shown)return videoSize(*layer.composite->members.front().video,*clip.shown);
  return layer.composite->dimensions(readAhead,layer.milliseconds,false,prefetchNativeVideo);
 }
 return layer.composite->dimensions();
}if(layer.pixels)return {layer.pixels->width,layer.pixels->height};throw std::runtime_error("Image dimensions unavailable: "+name);}
bool SceneImages::draw(qlie::Bytes&out,bool liveVideo,const Affine2D*view)const{return render(out,0,nullptr,999,liveVideo,view);}
void SceneImages::drawThumbnail(qlie::Bytes&out,float maxPriority)const{render(out,4,nullptr,maxPriority);}
bool SceneImages::drawScene(qlie::Bytes&out,bool liveVideo)const{return render(out,1,nullptr,999,liveVideo);}
void SceneImages::drawFaces(qlie::Bytes&out)const{render(out,2);}
void SceneImages::drawMessages(qlie::Bytes&out)const{render(out,3);}
void SceneImages::setViewPan(std::string layer,float vertical){
 panLayer=std::move(layer);
 panExtentY=std::abs(vertical);
 resetViewPan();
}
void SceneImages::moveViewPan(float dy){
 panY=std::clamp(panY+dy,-1.f,1.f);
}
MessageStyle SceneImages::messageStyle()const{MessageStyle style;auto it=layers.find("message");if(it==layers.end()){
 if(const auto*legacy=game_profile::story.legacyAvg)
  return {legacy->messageWidth,legacy->messageHeight,legacy->messageFontSize,legacy->messageFontSize};
 return style;
 }auto&params=it->second.params;
 auto pair=[&](const std::string&key,unsigned&a,unsigned&b){auto found=params.find(key);if(found==params.end())return;auto values=split(found->second,':');a=unsigned(numeric(values[0]));b=values.size()>1?unsigned(numeric(values[1])):a;};
 pair("textarea",style.width,style.height);pair("fontsize",style.fontWidth,style.fontHeight);
 auto property=[&](const char*key,auto&value){auto found=params.find(key);if(found!=params.end())value=numeric(found->second);};
 property("textareaw",style.width);property("textareah",style.height);
 property("fontsizew",style.fontWidth);property("fontsizeh",style.fontHeight);
 property("fontcolor",style.color);property("@oncefontsizew",style.fontWidth);
 property("@oncefontsizeh",style.fontHeight);property("@oncefontcolor",style.color);
#ifdef QLIE_PROFILE_WHJ6
 property("fontno",style.fontSlot);property("@oncefontno",style.fontSlot);
 const auto path=qlie::canonical(it->second.path);
 const std::string_view file=std::string_view(path).substr(path.find_last_of('/')+1);
 if((file=="windowframe_window.b"||file=="windowframe_window02.b")&&
    style.fontSlot!=game_profile::captionFontSlot&&!params.count("@oncefontsizew")&&!params.count("@oncefontsizeh")){
  style.fontWidth=style.fontHeight=game_profile::dialogueFontSize;
 }
#endif
 return style;
}
bool SceneImages::messageVisible()const{auto it=layers.find("message");return it!=layers.end()&&it->second.params.at("show")=="true";}
void SceneImages::setMessageImage(Image image,bool show){setMessageImage(sceneBitmap(std::move(image)),show);}
void SceneImages::setMessageImage(std::shared_ptr<const Image>image,bool show){
 if(!layers.count("message")){
  const auto*legacy=game_profile::story.legacyAvg;
  command(legacy?legacyAvgMessageWindow(*legacy):"^message,$window01");
 }
 auto&layer=layers.at("message");
 layer.pixels=std::move(image);
 layer.filtered[1]={};
 if(show&&(layer.params["show"]!="true"||layer.params.count("@hiding"))){if(layer.composite&&findMotion(layer.composite->definition,"*Enable")){layer.params["motion"]="*Enable";layer.milliseconds=0;layer.audioMilliseconds=-1;}layer.params["show"]="true";layer.params.erase("@hiding");}
}

void SceneImages::draw(RenderTarget&target,bool liveVideo,const Affine2D*view)const{qlie::Bytes unused;render(unused,0,&target,999,liveVideo,view);}
void SceneImages::drawScene(RenderTarget&target,bool liveVideo)const{qlie::Bytes unused;render(unused,1,&target,999,liveVideo);}
void SceneImages::drawFaces(RenderTarget&target)const{qlie::Bytes unused;render(unused,2,&target);}
void SceneImages::drawMessages(RenderTarget&target)const{qlie::Bytes unused;render(unused,3,&target);}
RenderQueue SceneImages::captureQueue(bool shaderMasks,bool nativeVideo,bool liveVideo)const{
 auto queue=makeQueue(shaderMasks,nativeVideo);
 enqueue(queue,1,999,liveVideo);
 return queue;
}
RenderQueue SceneImages::captureStoryQueue(bool shaderMasks,bool nativeVideo){
 for(auto& entry:layers)entry.second.videoSampledForPresentation=false;
 auto queue=makeQueue(shaderMasks,nativeVideo);
 enqueue(queue,1,999,true,true);
 return queue;
}
void SceneImages::storyFramePresented(uint64_t now){
 for(auto& entry:layers)if(entry.second.videoSampledForPresentation){
  auto& layer=entry.second;
  layer.videoStart=VideoStart::None;
  layer.videoSampledForPresentation=false;
  layer.videoFirstPresentedAt=now;
 }
}
void SceneImages::prepareRestoredVideo(){
 const auto hasVideo=[](const auto& asset){return asset&&asset->hasVideo;};
 const bool visibleVideo=std::any_of(layers.begin(),layers.end(),[&](const auto& entry){
  const auto& layer=entry.second;
  const auto hidden=layer.params.find("hide");
  return entry.first!="message"&&entry.first!="face"&&layer.params.at("show")!="false"&&
         (hidden==layer.params.end()||hidden->second!="true")&&
         (hasVideo(layer.composite)||hasVideo(layer.replacementVideo)||hasVideo(layer.extension));
 });
 if(!visibleVideo)return;
 // Warm the restored decoder at the saved clock without advancing the scene
 // or registering art as viewed before presentation.
 const auto cursor=waveformCursor;
 auto shown=std::move(shownFiles);
 captureQueue(false,prefetchNativeVideo,false);
 shownFiles=std::move(shown);
 waveformCursor=cursor;
}
RenderQueue SceneImages::makeQueue(bool shaderMasks,bool nativeVideo,const Affine2D*view)const{
 if(canvas[0]==captureWidth&&canvas[1]==captureHeight)return RenderQueue(shaderMasks,nativeVideo,view,canvas);
 Affine2D scale{float(captureWidth)/canvas[0],0,0,float(captureHeight)/canvas[1],0,0};
 if(view)scale=affine(*view,scale);
 return RenderQueue(shaderMasks,nativeVideo,&scale,canvas);
}
bool SceneImages::render(qlie::Bytes&out,unsigned pass,RenderTarget*target,float maxPriority,bool liveVideo,const Affine2D*view)const{
 if(!target&&out.size()!=1280*720*4)throw std::runtime_error("Scene canvas size");
 auto queue=makeQueue(target&&target->supportsMasks(),target&&target->supportsVideoSurfaces(),view);
 enqueue(queue,pass,maxPriority,liveVideo);
 if(target)queue.draw(*target,1280,720);else queue.draw(out,1280,720);
 return queue.usesFieldPresentation();
}
void SceneImages::enqueue(RenderQueue&queue,unsigned pass,float maxPriority,bool liveVideo,bool trackVideoStarts)const{
 const float centerX=canvas[0]/2.f,centerY=canvas[1]/2.f;
 const auto priority=[](const Layer&layer){return value(layer,"pri",0)+value(layer,"addpri",0);};
 const auto camera=layers.find("camera");
 Affine2D view;
 float nearPriority=1,farPriority=0,viewZ=0;
 unsigned cameraFilter=0;
 if(camera!=layers.end()){
  const auto&layer=camera->second;
  float x=value(layer,"x",0),y=value(layer,"y",0);
  viewZ=value(layer,"z",0);
  float zoomX=value(layer,"scalex",100),zoomY=value(layer,"scaley",100);
  const auto wave=sampleWave(layer);
  if(layer.params.count("wave_target")&&layer.params.at("wave_target")=="zoom"){
   zoomX+=wave[0];zoomY+=wave[1];
  }else{
   x+=wave[0];y+=wave[1];viewZ+=wave[2];
  }
  if constexpr(game_profile::relativeCameraDepth)viewZ=-viewZ;
  view=imagePlacement(centerX+x,centerY+y,zoomX/100,zoomY/100,value(layer,"rotz",0),.5f,.5f,canvas[0],canvas[1]);
  nearPriority=value(layer,"pri1",-100);farPriority=value(layer,"pri2",999);
  cameraFilter=unsigned(value(layer,"texfilter",0));
 }
 std::vector<const Layer*>sorted;
 for(auto&x:layers){auto&layer=x.second;bool face=x.first=="face",message=x.first=="message";
 if((pass==1&&(face||message))||(pass==2&&!face)||(pass==3&&!message)||(pass==4&&priority(layer)>maxPriority))continue;
 if(face&&game_profile::story.legacyAvg&&(!layer.pixels||!messageVisible()))continue;
 if(face&&layer.params.at("disp")!="keep"&&layer.params.at("@face-active")!="true"){
 if(layer.params.at("show")=="true"&&layer.params.at("mode")=="auto"&&!faceWarning){QLIE_LOG_LINE(<<"PENDING-FACE automatic portrait selection\n");faceWarning=true;}continue;
 }
 auto base=layer.params.find("base");
 if(base!=layer.params.end()&&!base->second.empty()&&base->second!="none"&&!layer.params.count("@portrait"))continue;
 if((layer.pixels||layer.composite)&&layer.params.at("show")!="false"&&
    (!layer.params.count("hide")||layer.params.at("hide")!="true"))sorted.push_back(&layer);
 }
 auto get=[&](const Layer*l,const std::string&k,float def){return k=="pri"?priority(*l):value(*l,k,def);};
 std::stable_sort(sorted.begin(),sorted.end(),[&](auto*a,auto*b){return get(a,"pri",0)<get(b,"pri",0);});
 const auto panned=layers.find(panLayer);
 const auto message=layers.find("message");
 for(auto*l:sorted){
 auto beforeImages=queue.imageCount();
 const bool startingVideo=trackVideoStarts&&l->videoStart!=VideoStart::None;
 const auto noteVideoStart=[&]{
  if(startingVideo){
   l->videoStart=VideoStart::AwaitingPresentation;
   l->videoSampledForPresentation=true;
  }
 };
 const std::string_view align=l->params.at("align");
 const auto colon=align.find(':');
 const auto xAlign=l->params.find("alignx"),yAlign=l->params.find("aligny");
 auto x=xAlign==l->params.end()?align.substr(0,colon):std::string_view(xAlign->second);
 auto y=yAlign==l->params.end()?(colon==align.npos?"top":align.substr(colon+1)):std::string_view(yAlign->second);
#if defined(QLIE_PROFILE_WHJ25)
 // Imo_Image_DefaultParam anchors the motion canvas at left:top.
 // Apply this to existing scene saves that stored the old centered anchor.
 const auto motionLayer=layers.find("motion");
 if(motionLayer!=layers.end()&&l==&motionLayer->second){x="left";y="top";}
#endif
 const float ax=imageAnchor(x,"right"),ay=imageAnchor(y,"bottom");
 // Shared composite instances can be sampled at different times in one frame.
 // Keep those ordered on the caller, and queue ordinary single-owner playback.
 const auto sharedInView=[&](const auto& asset){
  return asset&&asset.use_count()>2&&std::any_of(sorted.begin(),sorted.end(),[&](const auto*other){
   return other!=l&&(other->composite==asset||other->replacementVideo==asset||other->extension==asset);
  });
 };
 const bool asyncVideo=l->composite&&!sharedInView(l->composite)&&!sharedInView(l->replacementVideo);
 // The active clip and the incoming first frame use independent worker queues.
 auto* videoWorker=videoReadAhead&&l->videoStart==VideoStart::None?videoReadAhead:readAhead;
 const bool filmLayer=l->composite&&l->composite->standaloneVideo;
 const auto alpha=get(l,"alpha",255);
 if(filmLayer&&alpha<=0)continue;
 auto film=filmLayer?l->composite->standaloneFrame(l->milliseconds,liveVideo,queue.supportsVideoSurfaces(),videoWorker,asyncVideo,startingVideo):nullptr;
 if(filmLayer){
  queue.sampleVideo(bool(film));
  noteVideoStart();
  if(!film)continue;
 }
 const auto*bitmap=film?film.get():l->pixels.get();
 const auto [w,h]=filmLayer?videoSize(*l->composite->members.front().video,*bitmap):
  l->composite?l->composite->dimensions():std::make_pair(bitmap->width,bitmap->height);
 const auto blend=l->params.find("blend");
 const unsigned blendMode=blend==l->params.end()?0:imageBlend(blend->second);
 const bool messageLayer=message!=layers.end()&&l==&message->second;
 const auto* legacyWindow=messageLayer?game_profile::story.legacyAvg:nullptr;
 const float textX=get(l,"x",centerX),textY=get(l,"y",centerY);
 float layerX=legacyWindow?legacyWindow->frameX:textX,layerY=legacyWindow?legacyWindow->frameY:textY;
 float layerZ=get(l,"z",0),scaleX=get(l,"scalex",100),scaleY=get(l,"scaley",100),scaleZ=get(l,"scalez",100);
 if(panned!=layers.end()&&l==&panned->second){
  layerX=centerX;
  layerY=centerY;
  if(panExtentY>0){
   // Start at the artwork's top edge and limit travel to the scaled image.
   const float height=float(h)*std::abs(scaleY)/100;
   const float travel=std::min(2*panExtentY,std::max(0.f,height-float(canvas[1])));
   const float top=-travel*(panY+1)*.5f;
   layerY=top+height*(scaleY<0?1-ay:ay);
  }
 }
 const auto wave=sampleWave(*l);
 if(l->params.count("wave_target")&&l->params.at("wave_target")=="zoom"){
  scaleX+=wave[0];scaleY+=wave[1];scaleZ+=wave[2];
 }else{
  layerX+=wave[0];layerY+=wave[1];layerZ+=wave[2];
 }
 auto placement=imagePlacement(layerX,layerY,scaleX/100,scaleY/100,get(l,"rotz",0),ax,ay,w,h);
 AnimationSample transform;transform.x=layerX;transform.y=layerY;transform.z=layerZ;transform.scaleX=scaleX;transform.scaleY=scaleY;transform.scaleZ=scaleZ;transform.rotationX=get(l,"rotx",0);transform.rotationY=get(l,"roty",0);transform.rotationZ=get(l,"rotz",0);transform.anchorX=ax*100;transform.anchorY=ay*100;
 const auto depth=priority(*l);
 const bool cameraAffects=depth>=nearPriority&&depth<=farPriority;
 const unsigned textureFilter=cameraAffects&&cameraFilter?cameraFilter:unsigned(get(l,"texfilter",0));
 if(cameraAffects){
  placement=affine(view,placement);
  transform.z+=viewZ;
 }
 bool spatial=transform.z!=0||transform.rotationX!=0||transform.rotationY!=0||transform.scaleZ!=100;
 Matrix3D matrix;if(spatial)matrix=placement3D(transform,w,h);
 if(spatial&&cameraAffects)matrix=combine(from2D(view),matrix);
 if(filmLayer&&(w!=bitmap->width||h!=bitmap->height)){
  const auto stretch=textureScale(w,h,*bitmap);
  placement=affine(placement,stretch);
  if(spatial)matrix=combine(matrix,from2D(stretch));
 }
 std::map<unsigned,const Image*> uiSlots;for(auto&slot:l->uiSlots)uiSlots[slot.first]=slot.second.get();if(l->scriptReplacement)uiSlots[0]=l->scriptReplacement.get();
 if(l->composite&&hasEyecatchFallback(l->path)&&!uiSlots.count(0))
  l->composite->loadEyecatchFallback();
 auto filtered=[&](unsigned slot,const std::shared_ptr<const Image>&source,const std::string&filter)->const Image*{
  auto&cached=l->filtered[slot];if(filter.empty()){cached={};return source.get();}
  if(cached.source!=source||cached.name!=filter){auto result=sceneBitmap(filterImage(*source,filter));cached.source=source;cached.name=filter;cached.result=std::move(result);}
  return cached.result.get();
 };
 const Image*plain=l->pixels.get();
 if(filmLayer){
  const auto name=filterName(l->params,0);
  auto&cached=l->filtered[0];
  if(name=="sepia"){
   if(cached.source!=film||cached.name!=name){
    std::shared_ptr<const Image> result;
    if(auto&native=film->videoSurface){
     Image tinted{film->width,film->height,{}};
     auto surface=std::make_shared<VideoSurfaceImage>();
     surface->surface=native->surface;
     surface->frame=native->frame;
     surface->readFrame=native->readFrame;
     surface->source=native->source;
     surface->sepia=true;
     tinted.version.publish();
     surface->surface.version=tinted.version.get();
     tinted.videoSurface=std::move(surface);
     result=std::make_shared<const Image>(std::move(tinted));
    }else result=sceneBitmap(filterImage(*film,name));
    cached={std::move(film),std::move(result),name};
   }
   film=cached.result;
  }else{cached={};if(!name.empty())l->composite->warn("image-filter-nonbitmap-slot=0");}
  plain=&queue.retainImage(std::move(film));
 }else if(l->composite){for(unsigned i=0;i<4;i++){
  const auto filter=filterName(l->params,i);
  if(filter.empty()){l->filtered[i]={};continue;}
  std::shared_ptr<const Image> source=i<l->composite->members.size()?l->composite->members[i].image:nullptr;
  if(i==0&&l->params.count("@portrait"))source=l->pixels;
  if(messageLayer&&i==l->composite->messagePlaceholder.value_or(1))source=l->pixels;
  auto slot=l->uiSlots.find(i);if(slot!=l->uiSlots.end())source=slot->second;
  if(i==0&&l->scriptReplacement)source=l->scriptReplacement;
  if(source)uiSlots[i]=filtered(i,source,filter);
  else if(i<l->composite->members.size()){auto&e=l->composite->members[i];if(e.nested||e.mesh||e.video)l->composite->warn("image-filter-nonbitmap-slot="+std::to_string(i));}
 }}else if(l->pixels)plain=filtered(0,l->pixels,filterName(l->params,0));
 AnimationContext external;external.randomCursor=&waveformCursor;external.external=l->external;external.externalMask=l->externalMask;
 if(l->composite&&!filmLayer){auto m=l->params.find("motion");
  std::optional<const Image*> messageSurface;
  if(messageLayer&&!legacyWindow)messageSurface=l->pixels.get();
  const float opacity=legacyWindow?alpha*windowAlpha/255.f:alpha;
  const auto videoSamples=queue.videoSampleCount();
  l->composite->enqueue(queue,l->milliseconds,m==l->params.end()?"":m->second,placement,get(l,"pri",0),opacity,uint32_t(get(l,"addcolor",0)),uint32_t(get(l,"mulcolor",0xffffff)),blendMode,l->params.count("@portrait")?l->pixels.get():nullptr,messageSurface,windowAlpha,uiSlots.empty()?nullptr:&uiSlots,&external,spatial?&matrix:nullptr,textureFilter,liveVideo,videoWorker,asyncVideo,l->replacementVideo.get(),startingVideo);
  if(queue.videoSampleCount()!=videoSamples)noteVideoStart();
  // Legacy AVG renders MessageText independently of WindowFrame.
  if(legacyWindow&&l->pixels)
   queue.image(*l->pixels,Affine2D{1,0,0,1,textX,textY},depth+10,alpha,0,0xffffff);
 }
 else if(spatial){transform.alpha=get(l,"alpha",255);transform.addColor=uint32_t(get(l,"addcolor",0));transform.mulColor=uint32_t(get(l,"mulcolor",0xffffff));transform.flags=blendMode;transform.textureFilter=textureFilter;quad(queue,*plain,matrix,transform,get(l,"pri",0));}
 else queue.image(*plain,placement,get(l,"pri",0),get(l,"alpha",255),uint32_t(get(l,"addcolor",0)),uint32_t(get(l,"mulcolor",0xffffff)),blendMode,textureFilter);
 if(l->extension){
  const auto&motion=l->params.at("extmotion");
  if(motion!="def"){
   auto dimensions=l->extension->dimensions(readAhead,l->extensionMilliseconds,liveVideo,queue.supportsVideoSurfaces(),false);
   const auto file=l->params.find("@portrait");
   auto portrait=file==l->params.end()?std::string{}:file->second.substr(file->second.find_last_of('/')+1);
   if(const auto dot=portrait.find_last_of('.');dot!=portrait.npos)portrait.resize(dot);
   auto position=extensionPositions.find(l->params.at("extfile")+"_"+motion+"_"+portrait);
   if(position==extensionPositions.end())position=extensionPositions.find("default");
   float x=0,y=0,z=0,sx=100,sy=100;
   if(position!=extensionPositions.end()){
    const auto fields=split(position->second,',');
    if(fields.size()>0&&!fields[0].empty())x=numeric(fields[0]);
    if(fields.size()>1&&!fields[1].empty())y=numeric(fields[1]);
    if(fields.size()>2&&!fields[2].empty())z=numeric(fields[2]);
    if(fields.size()>3&&!fields[3].empty()&&numeric(fields[3])!=0)sx=numeric(fields[3]);
    if(fields.size()>4&&!fields[4].empty()&&numeric(fields[4])!=0)sy=numeric(fields[4]);
   }
   x=layerX+(x+get(l,"extax",0))*scaleX/100;
   y=layerY+(y+get(l,"extay",0))*scaleY/100;
   z=layerZ+(z+get(l,"extaz",0))*scaleZ/100+(cameraAffects?viewZ:0);
   const float ex=sx*get(l,"extsx",100)*scaleX/10000,ey=sy*get(l,"extsy",100)*scaleY/10000;
   auto fx=imagePlacement(x,y,ex/100,ey/100,0,.5f,.5f,dimensions.first,dimensions.second);
   Matrix3D extended;
   if(z!=0){
    AnimationSample sample;sample.x=x;sample.y=y;sample.z=z;sample.scaleX=ex;sample.scaleY=ey;sample.scaleZ=scaleZ;
    extended=placement3D(sample,dimensions.first,dimensions.second);
    if(cameraAffects)extended=combine(from2D(view),extended);
   }
   if(cameraAffects)fx=affine(view,fx);
   l->extension->enqueue(queue,l->extensionMilliseconds,motion,fx,depth+10,255,0,0xffffff,0,
       nullptr,std::nullopt,255,nullptr,nullptr,z!=0?&extended:nullptr,cameraAffects?cameraFilter:0,liveVideo,readAhead,false);
  }
 }
 if(queue.imageCount()>beforeImages){
  const auto record=[&](const std::string&name){
   auto path=qlie::canonical(name);
   const bool inGallery=cgCatalog?cgCatalog->contains(path):
      path.rfind(game_profile::story.legacyAvg?"image/":"image/ev/",0)==0;
   if(inGallery)shownFiles.insert(std::move(path));
  };
  record(l->path);
  if(auto replacement=l->params.find("@replacement");replacement!=l->params.end())record(replacement->second);
 }
 }
}

qlie::Bytes SceneImages::save()const{StateWriter w;
 w.str("WHJ2-images-7");
 w.n(particleState);
 w.n(waveformCursor);
 w.n(layers.size());
 for(auto&entry:layers){w.str(entry.first);
 auto&l=entry.second;
 w.str(l.prefix);
 w.str(l.path);
 w.n(uint64_t(l.milliseconds*1000));
 w.n(l.audioMilliseconds<0?0:uint64_t(l.audioMilliseconds*1000)+1);
 w.n(l.audioStopPending);
 w.n(l.tweens.size());for(auto&t:l.tweens){w.str(t.first);w.f(t.second.from);w.f(t.second.to);w.f(t.second.power);w.n(uint64_t(t.second.elapsed*1000));w.n(uint64_t(t.second.duration*1000));w.n(t.second.mode|(t.second.loop?loopingTweenFlag:0));}
 const bool activeExtension=l.extension&&l.params.at("extmotion")!="def";
 const auto replacement=l.params.find("@replacement");
 const bool captured=game_profile::captureReplacements&&l.scriptReplacement&&
                     replacement!=l.params.end()&&replacement->second==captureReplacement;
 w.n(l.params.size()+(l.waveMilliseconds>=0)+activeExtension+captured);
 auto writeProperties=[&]{
  for(const auto& item:l.params){w.str(item.first);w.str(item.second);}
 };
 // WHJ3/2.5 version-7 saves put authored properties before transient clocks.
 if constexpr(game_profile::explicitCharacterExtensions)writeProperties();
 if(captured){
  w.str(capturePixels);
  const auto& pixels=l.scriptReplacement->pixels;
  w.blob(encodeSaveScreenshot(pixels,captureWidth,captureHeight,gameSaveScreenshotReduction));
 }
 if(activeExtension){
  if constexpr(game_profile::explicitCharacterExtensions){
   w.str("@extension-ms");w.str(std::to_string(l.extensionMilliseconds));
  }else{
   w.str("@extension-clock");w.str(std::to_string(uint64_t(l.extensionMilliseconds*1000)));
  }
 }
 if(l.waveMilliseconds>=0){w.str("@wave-clock");w.str(std::to_string(uint64_t(l.waveMilliseconds*1000)));}
 if constexpr(!game_profile::explicitCharacterExtensions)writeProperties();
 if(l.composite)l.composite->saveIdentity(w);
 }return w.bytes;
 }
SceneImages::SceneImages(const SceneImages&live,RestoreTarget)
 :windowAlpha(live.windowAlpha),particleState(live.particleState),
  faceRepId(live.faceRepId),faceRepFile(live.faceRepFile),waveRecipes(live.waveRecipes),extensionPositions(live.extensionPositions),splitCharacters(live.splitCharacters),imageObjects(live.imageObjects),
  hasCamera(live.hasCamera),hasNameText(live.hasNameText),
  faceType(live.faceType),faceDefaultFile(live.faceDefaultFile),
  assets(live.assets),canvas(live.canvas),cgCatalog(live.cgCatalog),eyecatchFilm(live.eyecatchFilm),templates(live.templates),cache(live.cache),
  prefetchNativeVideo(live.prefetchNativeVideo){}
std::unique_ptr<SceneImages> SceneImages::makeRestoreTarget()const{
 // Bitmap pixels are immutable. Live layers, decoders and speculative
 // requests never become part of the worker's restore target.
 return std::unique_ptr<SceneImages>(new SceneImages(*this,RestoreTarget{}));
}
SceneImages::SceneImages(const SceneImages&live,PresentationTarget)
 :windowAlpha(live.windowAlpha),waveformCursor(live.waveformCursor),
  extensionPositions(live.extensionPositions),hasCamera(live.hasCamera),
  assets(live.assets),canvas(live.canvas),cgCatalog(live.cgCatalog),eyecatchFilm(live.eyecatchFilm),layers(live.layers),
  readAhead(live.readAhead),videoReadAhead(live.videoReadAhead),prefetchNativeVideo(live.prefetchNativeVideo),
  panLayer(live.panLayer),panExtentY(live.panExtentY),panY(live.panY){}
std::unique_ptr<SceneImages> SceneImages::makePresentationCopy()const{
 return std::unique_ptr<SceneImages>(new SceneImages(*this,PresentationTarget{}));
}
bool SceneImages::syncContinuingVideos(const SceneImages& outgoing){
 for(auto& [name,layer]:layers){
  const auto& composite=layer.composite;
  const auto& replacement=layer.replacementVideo;
  if(!(composite&&composite->hasVideo)&&!replacement)continue;
  if(layer.videoStart!=VideoStart::None){
   // A restart can seek the same decoder. Avoid sampling it at the outgoing
   // clock while its opening picture is being prepared.
   for(const auto& entry:outgoing.layers){
    const auto& previous=entry.second;
    if((composite&&composite->hasVideo&&composite==previous.composite)||
       (replacement&&replacement==previous.replacementVideo))return false;
   }
   continue;
  }
  const auto old=outgoing.layers.find(name);
  if(old!=outgoing.layers.end()&&old->second.composite==composite&&
     old->second.replacementVideo==replacement&&old->second.params==layer.params)
   layer.milliseconds=old->second.milliseconds;
 }
 return true;
}
void SceneImages::stopVideos(){
 for(auto& entry:composites)entry.second->closeVideoClips(readAhead);
}
void SceneImages::restore(const qlie::Bytes&b){StateReader r{b};
 auto version=r.str();bool v7=version=="WHJ2-images-7",v6=v7||version=="WHJ2-images-6",v5=v6||version=="WHJ2-images-5",v4=v5||version=="WHJ2-images-4",v3=v4||version=="WHJ2-images-3";
 if(!v3&&version!="WHJ2-images-2")throw std::runtime_error("Image state version");
 auto savedParticleState=v3?uint32_t(r.n()):particleState;
 const auto savedWaveformCursor=v7?r.n():0;
 if(savedWaveformCursor>1023)throw std::runtime_error("Image waveform cursor");
 std::map<std::string,Layer>next;
 auto count=r.n();
 if(count>256)throw std::runtime_error("Image layer count");
 // Cached future assets must not reuse identities from the discarded timeline.
 clearComposites();
 while(count--){auto name=r.str();
 Layer l;
 l.prefix=r.str();
 l.path=r.str();
 l.milliseconds=r.n()/1000.;
 if(v4){auto cursor=r.n();l.audioMilliseconds=cursor?(cursor-1)/1000.:-1;}else l.audioMilliseconds=l.milliseconds;
 if(v5)l.audioStopPending=r.n()!=0;
 if(v6){auto count=r.n();if(count>16)throw std::runtime_error("Image tween count");while(count--){auto key=r.str();Tween t;t.from=r.f();t.to=r.f();t.power=r.f();t.elapsed=r.n()/1000.;t.duration=r.n()/1000.;const auto mode=unsigned(r.n());t.loop=(mode&loopingTweenFlag)!=0;t.mode=mode&~loopingTweenFlag;l.tweens[key]=t;}}
 auto n=r.n();
 if(n>256)throw std::runtime_error("Image property count");
 bool savedExtension=false;
 while(n--){auto k=r.str();
 auto v=r.str();
 if(k=="@wave-clock")l.waveMilliseconds=std::stoull(v)/1000.;
 else if(game_profile::captureReplacements&&k==capturePixels){
  auto pixels=decodeSaveScreenshot(reinterpret_cast<const uint8_t*>(v.data()),v.size(),
                                   captureWidth,captureHeight,gameSaveScreenshotReduction);
  l.scriptReplacement=sceneBitmap(Image{captureWidth,captureHeight,std::move(pixels)});
 }else if(k=="@extension-ms"){savedExtension=true;l.extensionMilliseconds=std::stod(v);}
 else if(k=="@extension-clock")l.extensionMilliseconds=std::stoull(v)/1000.;
 else l.params.emplace(std::move(k),std::move(v));
 }
#ifdef QLIE_PROFILE_WHJ6
 // Earlier builds stored the unsupported elastic curve as a step tween.
 const auto movement=l.params.find("move");
 if(movement!=l.params.end()&&movement->second=="outelastic")
  for(auto& entry:l.tweens)if(entry.second.mode==0)entry.second.mode=elasticTween;
#endif
 for(unsigned i=0;i<l.external.size();++i){
  const auto param=l.params.find("@exv"+std::to_string(i));
  if(param==l.params.end())continue;
  l.external[i]=numeric(param->second);
  l.externalMask|=uint16_t(1u<<i);
 }
 if(sceneCompositePath(l.path)){
 l.composite=sceneComposite(l.path);
 }else if(!l.path.empty()){auto it=cache.find(l.path);
 if(it==cache.end())it=cache.emplace(l.path,loadBitmap(l.path)).first;
 l.pixels=it->second;
 }if(l.composite&&l.params.count("@portrait")&&l.path!=l.params.at("@portrait")){auto portrait=l.params.at("@portrait");auto it=cache.find(portrait);if(it==cache.end())it=cache.emplace(portrait,loadBitmap(portrait)).first;l.pixels=it->second;}
 if(v3&&l.composite)l.composite->restoreIdentity(r);
 if((!game_profile::explicitCharacterExtensions||savedExtension)&&l.params.count("extfile")&&
    l.params.count("extmotion")&&l.params.at("extmotion")!="def")
  loadCharacterExtension(l,l.params.at("extfile"));
 if(game_profile::story.legacyAvg)for(unsigned i=1;i<8;++i){
  auto slot=l.params.find("rep"+std::to_string(i));
  if(slot==l.params.end()||slot->second.empty()||slot->second=="none")continue;
  prepareUiBitmap(slot->second);
  l.uiSlots[i]=cache.at(slot->second);
 }
 if(auto replacement=l.params.find("@replacement");replacement!=l.params.end()){
  if(!game_profile::captureReplacements||replacement->second!=captureReplacement)
   loadReplacement(l,replacement->second);
  else if(!l.scriptReplacement)throw std::runtime_error("Captured layer pixels missing");
 }
 if constexpr(indexedImageReplacements){
  if(l.composite)for(unsigned i=1;i<4;++i){
   auto slot=l.params.find("rep"+std::to_string(i));
   if(slot==l.params.end()||slot->second.empty()||slot->second=="pass")continue;
   auto path=imageReplacementPath(assets,slot->second);
   if(path.empty())l.uiSlots[i]=std::make_shared<Image>();
   else{
    prepareUiBitmap(path);
    l.uiSlots[i]=cache.at(path);
   }
  }
  // Older saves stored the last numbered replacement as slot zero.
  if(!l.uiSlots.empty()){
   auto primary=l.params.find("rep0");
   if(primary!=l.params.end())loadReplacement(l,imageReplacementPath(assets,primary->second));
   else{
    l.params.erase("@replacement");
    l.scriptReplacement.reset();
    l.replacementVideo.reset();
   }
  }
 }

 next[name]=std::move(l);
 }r.end();
 layers=std::move(next);
 particleState=savedParticleState;
 waveformCursor=uint32_t(savedWaveformCursor);
 }

}
