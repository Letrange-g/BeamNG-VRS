#include <winsock2.h>
#include "windows_config.hpp"
#pragma comment(lib, "ws2_32.lib")
#include "openxr_turbo.hpp"
#include "d3d12_probe.hpp"
#include "lens_mask.hpp"
#include "pose_sync.hpp"
#include "triple_view.hpp"
#include "triple_view_d3d12.hpp"
#include <memory>
// OpenXR side of BeamNG-VRS: identify eye swapchains, publish resolution and
// projected gaze, and optionally overlap frame waiting with BeamNG's CPU work.
// GPU shading/cropping live in layer.cpp. See docs/SOURCE-GUIDE.md for navigation.
// Never call a blocking runtime function while holding stateMutex.
#include <windows.h>
#include "beamng_gaze_shared.hpp"
#include "m819_visibility_geometry.hpp"
#include "vr_far_scan.hpp"
#ifndef XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_GRAPHICS_API_VULKAN
#endif
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>
#include <cstring>
#include <cstdio>
#include <atomic>
#include <random>
#include <share.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <array>
#include <utility>
#include <string>
#include <algorithm>
#include <cmath>
namespace {
std::mutex stateMutex;
// Implicit layers sit above this explicit layer and may query global functions
// through it with XR_NULL_HANDLE; forward those to the chain below.
std::atomic<PFN_xrGetInstanceProcAddr> downstreamGetInstanceProcAddr{};
// One downstream function table per OpenXR instance. Each interceptor resolves
// ownership first, copies the needed entries, releases stateMutex, then forwards.
struct Dispatch {
 PFN_xrGetInstanceProcAddr next{};
 PFN_xrGetSystemProperties getSystemProperties{};
 PFN_xrDestroyInstance destroy{};
 PFN_xrCreateSession createSession{};
 PFN_xrAttachSessionActionSets attachSets{};
 PFN_xrSyncActions syncActions{};
 PFN_xrWaitFrame waitFrame{};
 PFN_xrBeginFrame beginFrame{};
 PFN_xrBeginSession beginSession{};
 PFN_xrEndSession endSession{};
 PFN_xrDestroySession destroySession{};
 PFN_xrDestroySwapchain destroySwapchain{};
 PFN_xrCreateReferenceSpace createReferenceSpace{};
 PFN_xrStringToPath stringToPath{};
 PFN_xrCreateActionSet createActionSet{};
 PFN_xrCreateAction createAction{};
 PFN_xrSuggestInteractionProfileBindings suggestBindings{};
 PFN_xrCreateActionSpace createActionSpace{};
 PFN_xrGetActionStatePose getActionStatePose{};
 PFN_xrLocateSpace locateSpace{};
 PFN_xrLocateViews locateViews{};
 PFN_xrEndFrame endFrame{};
 PFN_xrCreateSwapchain createSwapchain{};
 PFN_xrEnumerateSwapchainImages enumerateSwapchainImages{};
 PFN_xrAcquireSwapchainImage acquireSwapchainImage{};
 PFN_xrEnumerateViewConfigurationViews enumerateViews{};
 PFN_xrReleaseSwapchainImage releaseSwapchainImage{};
 PFN_xrWaitSwapchainImage waitSwapchainImage{};
 PFN_xrGetVisibilityMaskKHR getVisibilityMask{};
 bool visibilityMaskEnabled{};
 PFN_xrDestroySpace destroySpace{};
 PFN_xrDestroyActionSet destroyActionSet{};
 bool gazeExtension{};
};
std::unordered_map<XrInstance, Dispatch> instances;
// Session ownership exists even with VRS/eye sampling off: scissor still needs
// eye-image identification, and turbo is independent of gaze support.
struct GazeSession {
 XrInstance instance{XR_NULL_HANDLE};
 XrActionSet set{XR_NULL_HANDLE};
 XrAction action{XR_NULL_HANDLE};
 XrSpace gazeSpace{XR_NULL_HANDLE};
 XrSpace localSpace{XR_NULL_HANDLE};
 XrTime displayTime{};
 unsigned samples{};
 XrPosef lastGaze{};
 XrTime lastGazeTime{};
 bool ready{};
 std::shared_ptr<beamng_turbo::Scheduler> turbo;
};
std::unordered_map<XrSession, GazeSession> sessions;
// M8.40: BeamNG 0.40 defaults to Direct3D 12. Mirror the two D3D12 OpenXR
// structs so this layer needs no d3d12.h; only the COM pointers are recorded.
struct D3D12Binding { XrStructureType type; const void* next; void* device; void* queue; };
struct D3D12SwapchainImage { XrStructureType type; void* next; void* texture; };
// M7.5a: OpenXR swapchain -> VkImage (or ID3D12Resource), then projection view -> eye.
std::unordered_map<XrSwapchain, std::vector<uint64_t>> m75SwapchainImage;
std::unordered_map<XrSwapchain,XrSession> swapchainSessions;
// M8.43: D3D12 eye images are finished just before release. Acquired indices
// are released oldest first; the eye comes from the last projection layer.
struct M843Swapchain { int64_t format=0; int eye=-1; std::vector<uint32_t> acquired; };
std::unordered_map<XrSwapchain,M843Swapchain> m843Swapchains;
// M8.44: on D3D12 the [Scissor] margins are removed from the field of view and
// the recommended image size, so BeamNG renders only the kept part in every
// pass. The compositor places the smaller views by their reported FOV.
std::atomic<bool> m844Active{false};
XrSession m844Session{XR_NULL_HANDLE}; // Guarded by stateMutex.
std::array<beamng_scissor::Margins,2> m844Margins{};
// M8.54 triple view (triple_view.hpp). The session state is guarded by stateMutex;
// the output swapchains are used only on the frame thread (xrEndFrame).
std::atomic<bool> tripleActive{false};
XrSession tripleSession{XR_NULL_HANDLE};
beamng_triple::Settings tripleSettings{};
std::array<XrFovf,2> tripleFull{};bool tripleFullValid=false;
std::array<uint32_t,2> tripleFullWidth{},tripleFullHeight{}; // the runtime's own recommended sizes
beamng_triple::GazeFilter tripleGaze{};
bool tripleFovResolved=false; // MiddleFov=auto: set once the headset's field of view is known
struct TripleOutput { XrSwapchain swapchain{XR_NULL_HANDLE}; std::vector<uint64_t> images; uint32_t width=0,height=0; };
TripleOutput tripleOut[2]{};bool tripleOutFailed=false;
// Resolution is published as soon as the second matching swapchain exists;
// waiting for xrEndFrame would be too late for initial Vulkan framebuffer creation.
struct M814Dimensions { uint32_t width=0,height=0; };
struct M814PairState {uint64_t lastKey=0;unsigned streak=0;};
std::unordered_map<XrSession,M814PairState> m814PairStates;
HANDLE m814Mapping=nullptr;
beamng_eye_resolution::Data* m814Shared=nullptr;
void m814Publish(uint32_t width,uint32_t height) {
 if(!m814Shared){
  m814Mapping=CreateFileMappingA(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,
      sizeof(beamng_eye_resolution::Data),beamng_eye_resolution::mappingName);
  if(m814Mapping)m814Shared=static_cast<beamng_eye_resolution::Data*>(
      MapViewOfFile(m814Mapping,FILE_MAP_WRITE,0,0,sizeof(beamng_eye_resolution::Data)));
 }
 if(!m814Shared)return;
 auto* d=m814Shared;
 InterlockedIncrement(&d->sequence);MemoryBarrier();
 d->magic=beamng_eye_resolution::magicValue;
 d->processId=GetCurrentProcessId();d->width=width;d->height=height;
 d->changedTickMs=GetTickCount64();
 MemoryBarrier();InterlockedIncrement(&d->sequence);
}

void logLine(const char* msg);
// M8.19: query all three standardized visibility-mask representations.
// LINE_LOOP is preferred; VISIBLE_TRIANGLE_MESH falls back to a conservative
// convex hull. HIDDEN_TRIANGLE_MESH is probed but never inverted heuristically.
// A zero-count XR_SUCCESS means "mask unavailable" per OpenXR, even when the
// extension is advertised and enabled; the Vulkan layer must fail open.
struct M818SessionGeometry {
 unsigned polls=0,attempts=0;
 bool published=false,invalidated=false;
 std::array<std::vector<XrVector2f>,2> loop{};
};
std::unordered_map<XrSession,M818SessionGeometry> m818Sessions;
HANDLE m818Mapping=nullptr;
beamng_visibility_mesh::Data* m818Shared=nullptr;
bool m818Enabled() { char v[8]{};
 return beamng_config::read("BEAMNG_VRS_M818_STENCIL",v,sizeof(v)) && strcmp(v,"1")==0;
}
bool m819EnsureShared(){
 if(m818Shared)return true;
 m818Mapping=CreateFileMappingA(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,
        sizeof(beamng_visibility_mesh::Data),beamng_visibility_mesh::mappingName);
 if(m818Mapping)m818Shared=static_cast<beamng_visibility_mesh::Data*>(
     MapViewOfFile(m818Mapping,FILE_MAP_WRITE,0,0,sizeof(beamng_visibility_mesh::Data)));
 return m818Shared!=nullptr;
}
void m819InvalidateShared(){
 if(!m819EnsureShared())return;
 auto* d=m818Shared;
 InterlockedIncrement(&d->sequence);MemoryBarrier();
 d->magic=beamng_visibility_mesh::magicValue;
 d->processId=GetCurrentProcessId();d->validMask=0;
 MemoryBarrier();InterlockedIncrement(&d->sequence);
}
struct M819QueriedMask {
 XrResult result=XR_SUCCESS;
 uint32_t vertexCount=0,indexCount=0;
 std::vector<XrVector2f> points;
 std::vector<uint32_t> indices;
 bool valid=false;
};
M819QueriedMask m819Query(const Dispatch& d,XrSession session,uint32_t eye,XrVisibilityMaskTypeKHR type) {
 M819QueriedMask output{};
 XrVisibilityMaskKHR mask{XR_TYPE_VISIBILITY_MASK_KHR};
 output.result=d.getVisibilityMask(session,XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,eye,type,&mask);
 output.vertexCount=mask.vertexCountOutput;output.indexCount=mask.indexCountOutput;
 // OpenXR: XR_SUCCESS + zero vertices/indices explicitly means unavailable.
 if(XR_FAILED(output.result)||mask.vertexCountOutput<3||mask.indexCountOutput<3||
    mask.vertexCountOutput>8192 || mask.indexCountOutput>32768)return output;
 output.points.resize(mask.vertexCountOutput);
 output.indices.resize(mask.indexCountOutput);
 mask.vertexCapacityInput=static_cast<uint32_t>(output.points.size());
 mask.indexCapacityInput=static_cast<uint32_t>(output.indices.size());
 mask.vertices=output.points.data();mask.indices=output.indices.data();
 output.result=d.getVisibilityMask(session,XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,eye,type,&mask);
 output.vertexCount=mask.vertexCountOutput;output.indexCount=mask.indexCountOutput;
 if(XR_FAILED(output.result)||mask.vertexCountOutput<3||mask.indexCountOutput<3||
    mask.vertexCountOutput>output.points.size()||mask.indexCountOutput>output.indices.size())return output;
 output.points.resize(mask.vertexCountOutput);output.indices.resize(mask.indexCountOutput);
 for(uint32_t i:output.indices)if(i>=output.points.size())return output;
 for(const auto& p:output.points)if(!std::isfinite(p.x)||!std::isfinite(p.y))return output;
 output.valid=true;return output;
}
void m818Publish(XrSession session,const Dispatch& d,const XrView* views) {
 if(!m818Enabled() || !d.visibilityMaskEnabled || !d.getVisibilityMask || !views)return;
 auto& geo=m818Sessions[session]; // App serializes xrLocateViews per session.
 if(!geo.invalidated){m819InvalidateShared();geo.invalidated=true;}
 if(!geo.published && geo.attempts<3){
  ++geo.polls;
  // Give a runtime time to initialize masks; avoid per-frame queries.
  if(geo.polls==1 || geo.polls==10 || geo.polls==40){
   ++geo.attempts;
   for(uint32_t eye=0;eye<2;++eye){
    if(geo.loop[eye].size()>=3)continue;
    const auto outline=m819Query(d,session,eye,XR_VISIBILITY_MASK_TYPE_LINE_LOOP_KHR);
    const auto visible=m819Query(d,session,eye,XR_VISIBILITY_MASK_TYPE_VISIBLE_TRIANGLE_MESH_KHR);
    const auto hidden=m819Query(d,session,eye,XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR);
    for(const auto& entry:std::array<std::pair<const char*,const M819QueriedMask*>,3>{{
      {"LINE_LOOP",&outline},{"VISIBLE_TRIANGLES",&visible},{"HIDDEN_TRIANGLES",&hidden}}}){
     char msg[256]{};
     sprintf_s(msg,"M8.19 XR_MASK_QUERY attempt=%u eye=%u type=%s result=%d vertices=%u indices=%u usable=%u",
      geo.attempts,eye,entry.first,int(entry.second->result),entry.second->vertexCount,
      entry.second->indexCount,entry.second->valid?1u:0u);
     logLine(msg);
    }
    if(outline.valid && outline.indices.size()>=3 &&
       outline.indices.size()<=beamng_visibility_mesh::maxVertices){
     // LINE_LOOP indices are ordered around the boundary, per the spec.
     for(uint32_t idx:outline.indices)geo.loop[eye].push_back(outline.points[idx]);
     char msg[160]{};sprintf_s(msg,"M8.19 XR_MASK_SELECTED eye=%u representation=LINE_LOOP vertices=%u",
      eye,(unsigned)geo.loop[eye].size());logLine(msg);
    }else if(visible.valid && visible.indices.size()%3==0){
     // Convex hull of vertices referenced by visible triangles: intentionally
     // leaves extra pixels *visible*, never intentionally discards visible mesh.
     std::vector<beamng_visibility_geometry::Point> verts;
     verts.reserve(visible.points.size());
     // Every supplied vertex belongs to the visible mesh; including even
     // unreferenced ones can only enlarge the conservative hull.
     for(const auto& p:visible.points)verts.push_back({p.x,p.y});
     std::vector<beamng_visibility_geometry::Point> hull;
     if(beamng_visibility_geometry::convexHull(verts,hull,beamng_visibility_mesh::maxVertices)){
      for(const auto& p:hull)geo.loop[eye].push_back({p.x,p.y});
      char msg[160]{};sprintf_s(msg,"M8.19 XR_MASK_SELECTED eye=%u representation=VISIBLE_CONVEX_HULL vertices=%u",
       eye,(unsigned)hull.size());logLine(msg);
     }
    }
   }
   if(geo.attempts==3 && (geo.loop[0].size()<3||geo.loop[1].size()<3))
    logLine("M8.19 XR_MASK_UNAVAILABLE_ALL_ATTEMPTS failOpen=1 lensStencilDisabled=1");
  }
 }
 if(geo.published || geo.loop[0].size()<3 || geo.loop[1].size()<3)return;
 if(!m819EnsureShared())return;
 auto* shared=m818Shared;
 InterlockedIncrement(&shared->sequence);MemoryBarrier();
 shared->magic=beamng_visibility_mesh::magicValue;
 shared->processId=GetCurrentProcessId();shared->validMask=0;
 for(unsigned eye=0;eye<2;++eye){
  const auto& f=views[eye].fov;
  auto& dst=shared->eyes[eye];
  dst.tanLeft=tanf(f.angleLeft);dst.tanRight=tanf(f.angleRight);
  dst.tanDown=tanf(f.angleDown);dst.tanUp=tanf(f.angleUp);
  dst.count=static_cast<uint32_t>(geo.loop[eye].size());
  for(uint32_t i=0;i<dst.count;++i){dst.vertices[i].x=geo.loop[eye][i].x;dst.vertices[i].y=geo.loop[eye][i].y;}
  shared->validMask|=(1u<<eye);
 }
 MemoryBarrier();InterlockedIncrement(&shared->sequence);
 geo.published=true;
 logLine("M8.19 XR_MASK_PUBLISHED eyes=2 geometry=LINE_LOOP_OR_VISIBLE_HULL projection=PER_EYE_FOV");
}

HANDLE m75Mapping = nullptr;
beamng_eye_images::Data* m75Shared = nullptr;
void m75Publish(const uint64_t images[2][3]) {
 if(!m75Shared) {
  m75Mapping=CreateFileMappingA(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(beamng_eye_images::Data),beamng_eye_images::mappingName);
  if(m75Mapping)m75Shared=static_cast<beamng_eye_images::Data*>(MapViewOfFile(m75Mapping,FILE_MAP_WRITE,0,0,sizeof(beamng_eye_images::Data)));
 }
 if(!m75Shared)return;
 auto* d=m75Shared;
 InterlockedIncrement(&d->sequence);MemoryBarrier();
 d->magic=beamng_eye_images::magicValue;d->processId=GetCurrentProcessId();
 for(int eye=0;eye<2;++eye)for(int i=0;i<3;++i)d->image[eye][i]=images[eye][i];d->updatedTickMs=GetTickCount64();
 MemoryBarrier();InterlockedIncrement(&d->sequence);
}
HANDLE gazeMapping = nullptr;
beamng_gaze::Data* gazeShared = nullptr;
HANDLE m827GazeMapping=nullptr;
beamng_projected_gaze::Data* m827GazeShared=nullptr;
std::mutex m827GazeWriteMutex;
void publishProjectedGaze(const float u[2],const float v[2],uint32_t mask,
                         uint64_t poseTick,XrTime time){
 std::lock_guard<std::mutex> guard(m827GazeWriteMutex);
 if(!m827GazeShared){
  m827GazeMapping=CreateFileMappingA(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,
    sizeof(beamng_projected_gaze::Data),beamng_projected_gaze::mappingName);
  if(m827GazeMapping)m827GazeShared=static_cast<beamng_projected_gaze::Data*>(
    MapViewOfFile(m827GazeMapping,FILE_MAP_WRITE,0,0,sizeof(beamng_projected_gaze::Data)));
 }
 if(!m827GazeShared)return;
 auto* s=m827GazeShared;InterlockedIncrement(&s->sequence);MemoryBarrier();
 s->magic=beamng_projected_gaze::magicValue;s->processId=GetCurrentProcessId();
 s->poseTickMs=poseTick;s->projectionTickMs=GetTickCount64();
 s->poseTime=time;s->projectionTime=time;s->eyeValidMask=mask;
 for(int eye=0;eye<2;++eye){s->eyeU[eye]=u[eye];s->eyeV[eye]=v[eye];}
 MemoryBarrier();InterlockedIncrement(&s->sequence);
}
void publishGaze(const XrSpaceLocation& loc, XrTime predictedTime) {
 if (!gazeShared) {
  gazeMapping=CreateFileMappingA(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(beamng_gaze::Data),beamng_gaze::mappingName);
  if (gazeMapping) gazeShared=static_cast<beamng_gaze::Data*>(MapViewOfFile(gazeMapping,FILE_MAP_WRITE,0,0,sizeof(beamng_gaze::Data)));
  if (!gazeShared) return;
 }
 auto* d=gazeShared;
 InterlockedIncrement(&d->sequence); // odd: writing (single OpenXR session writer)
 MemoryBarrier();
 d->magic=beamng_gaze::magicValue;
 d->processId=GetCurrentProcessId();
 d->tickMs=GetTickCount64();
 d->predictedTime=static_cast<int64_t>(predictedTime);
 d->qx=loc.pose.orientation.x;d->qy=loc.pose.orientation.y;
 d->qz=loc.pose.orientation.z;d->qw=loc.pose.orientation.w;
 d->px=loc.pose.position.x;d->py=loc.pose.position.y;d->pz=loc.pose.position.z;
 d->flags=loc.locationFlags;
 MemoryBarrier();
 InterlockedIncrement(&d->sequence); // even: complete
}

// M8.17: logging level is shared by the Vulkan and OpenXR DLLs.
int m817LogLevel() {
 static const int level=[](){
  char v[8]{};
  const DWORD n=beamng_config::read("BEAMNG_VRS_LOG_LEVEL",v,sizeof(v));
  if(n && n<sizeof(v) && strcmp(v,"-1")==0)return -1;
  return n && n<sizeof(v) && v[0]=='0' && !v[1] ? 0 :
         n && n<sizeof(v) && v[0]=='2' && !v[1] ? 2 : 1;
 }();
 return level;
}
bool m817Verbose(){return m817LogLevel()==2;}
int m817MessageLevel(const char* msg){
 if(strstr(msg,"FAILED") || strstr(msg,"ERROR") || strstr(msg,"WARNING") ||
    strstr(msg,"FATAL") || strstr(msg,"result=-"))return 0;
 if(strstr(msg,"M8.14 XR_EYE_RESOLUTION") || strstr(msg,"M8.17") || strstr(msg,"M8.18") ||
    strstr(msg,"Runtime advertises") || strstr(msg,"System supports") ||
    strstr(msg,"M8.31 TURBO") || strstr(msg,"Next xrCreateApiLayerInstance") || strstr(msg,"Opt-in:") ||
    // D3D12 setup and first-use lines are flushed at once, so a crash right after still leaves them.
    strstr(msg,"M8.40 graphics") || strstr(msg,"hooks=") || strstr(msg,"foveation active") ||
    strstr(msg,"M8.42 shading-rate image") || strstr(msg,"foveation frames") || strstr(msg,"M8.43") || strstr(msg,"M8.44") || strstr(msg,"M8.47") || strstr(msg,"M8.59") || strstr(msg,"M8.50") || strstr(msg,"M8.51") || strstr(msg,"M8.54") || strstr(msg,"M8.55") || strstr(msg,"M8.56") || strstr(msg,"M8.57") || strstr(msg,"M8.58"))return 1;
 return 2;
}
void logLine(const char* msg) {
 if(m817LogLevel()<0)return;
 const int severity=m817MessageLevel(msg);
 if(severity>m817LogLevel())return;
 static std::mutex fileMutex;
 struct LogStream {
  FILE* file=nullptr;
  char buffer[16*1024]{};
  ~LogStream(){if(file)fclose(file);}
 };
 static LogStream stream;
 static bool attempted=false;
 static unsigned writes=0;
 std::lock_guard<std::mutex> lock(fileMutex);
 if(!attempted){
  attempted=true;
  char dir[MAX_PATH]{};
  const DWORD n=beamng_config::read("TEMP",dir,MAX_PATH);
  if(n && n<MAX_PATH && strcat_s(dir,"\\BeamNG_VRS_eye_probe.log")==0){
   if((stream.file=_fsopen(dir,"a",_SH_DENYNO))!=nullptr)
    setvbuf(stream.file,stream.buffer,_IOFBF,sizeof(stream.buffer));
  }
 }
 if(!stream.file)return;
 fprintf(stream.file,"%s\n",msg);
 if(severity<=1 || (++writes%128)==0)fflush(stream.file);
}

void logResult(const char* what,XrResult r){char s[256]{};sprintf_s(s,sizeof(s),"%s result=%d",what,(int)r);logLine(s);}
bool enabled(const char* name){char s[16]{};return beamng_config::read(name,s,sizeof(s)) && strcmp(s,"1")==0;}
}
namespace {
struct FrameContext {Dispatch dispatch{};std::shared_ptr<beamng_turbo::Scheduler> turbo;};
FrameContext frameContext(XrSession session){
 std::lock_guard<std::mutex> lock(stateMutex);FrameContext out;
 auto s=sessions.find(session);if(s==sessions.end())return out;
 auto i=instances.find(s->second.instance);if(i!=instances.end())out.dispatch=i->second;
 out.turbo=s->second.turbo;return out;
}
void turboReport(const std::shared_ptr<beamng_turbo::Scheduler>& turbo){
 if(!turbo)return;const auto s=turbo->stats();char msg[384]{};
 sprintf_s(msg,"M8.31 TURBO normalWaits=%llu predictedWaits=%llu readyWaits=%llu blockedWaits=%llu failures=%llu runtimeWaitMs=%.3f appWaitMs=%.3f endWaitMs=%.3f (cumulative CPU waits, not GPU time)",
  (unsigned long long)s.normal,(unsigned long long)s.predicted,(unsigned long long)s.ready,
  (unsigned long long)s.blocked,(unsigned long long)s.failures,s.runtimeWaitNs/1e6,s.appWaitNs/1e6,s.endWaitNs/1e6);
 logLine(msg);
}
void eraseSessionState(XrSession session){ // Caller holds stateMutex.
 sessions.erase(session);m818Sessions.erase(session);m814PairStates.erase(session);
 if(session==m844Session){m844Session=XR_NULL_HANDLE;m844Active=false;}
 if(session==tripleSession){tripleSession=XR_NULL_HANDLE;tripleActive=false;tripleFullValid=false;
  for(auto& o:tripleOut){o=TripleOutput{};}
  tripleOutFailed=false;}
 for(auto it=swapchainSessions.begin();it!=swapchainSessions.end();){
  if(it->second==session){m75SwapchainImage.erase(it->first);m843Swapchains.erase(it->first);it=swapchainSessions.erase(it);}else ++it;
 }
}
}
namespace {
// M8.54: [TripleView] from the INI (or the launcher's environment).
double tripleNumber(const char* name,double fallback,double low,double high){
 char v[32]{};const DWORD n=beamng_config::read(name,v,sizeof(v));
 if(!n||n>=sizeof(v))return fallback;
 char* end=nullptr;const double value=strtod(v,&end);
 return end!=v && !*end && std::isfinite(value) && value>=low && value<=high ? value : fallback;
}
beamng_triple::Settings tripleConfig(){
 beamng_triple::Settings t{};
 char renderer[16]{};
 // Direct3D 12 only (the launcher's default renderer).
 t.enabled=enabled("BEAMNG_VRS_TRIPLE_VIEW") &&
   (!beamng_config::read("BEAMNG_VRS_RENDERER",renderer,sizeof(renderer)) || !strcmp(renderer,"d3d12"));
 char v[16]{};
 t.middle=!beamng_config::read("BEAMNG_VRS_TRIPLE_MIDDLE",v,sizeof(v)) || strcmp(v,"0")!=0;
 t.gaze=!beamng_config::read("BEAMNG_VRS_TRIPLE_GAZE",v,sizeof(v)) || strcmp(v,"0")!=0;
 t.roundShape=!beamng_config::read("BEAMNG_VRS_TRIPLE_SHAPE",v,sizeof(v)) || _stricmp(v,"rectangle")!=0;
 t.sharpWidth=tripleNumber("BEAMNG_VRS_TRIPLE_SHARP_WIDTH",t.sharpWidth,0.1,1);
 t.sharpHeight=tripleNumber("BEAMNG_VRS_TRIPLE_SHARP_HEIGHT",t.sharpHeight,0.1,1);
 t.fixedWidth=tripleNumber("BEAMNG_VRS_TRIPLE_FIXED_WIDTH",0,0.1,1);   // "auto" is no number: 0
 t.fixedHeight=tripleNumber("BEAMNG_VRS_TRIPLE_FIXED_HEIGHT",0,0.1,1);
 t.feather=tripleNumber("BEAMNG_VRS_TRIPLE_FEATHER",t.feather,0,0.5);
 t.deadZone=std::tan(tripleNumber("BEAMNG_VRS_TRIPLE_DEADZONE",1.5,0,10)*3.14159265358979323846/180.0);
 // 0 (the default) = WideResolution: sized from the headset at session creation.
 const double mw=tripleNumber("BEAMNG_VRS_TRIPLE_MIDDLE_WIDTH",0,0,4096),mh=tripleNumber("BEAMNG_VRS_TRIPLE_MIDDLE_HEIGHT",0,0,4096);
 t.middleWidth=mw>0?uint32_t(std::max(256.0,mw)):0;t.middleHeight=mh>0?uint32_t(std::max(256.0,mh)):0;
 t.wideScale=tripleNumber("BEAMNG_VRS_TRIPLE_WIDE_SCALE",t.wideScale,0.1,1);
 t.middleFov=tripleNumber("BEAMNG_VRS_TRIPLE_MIDDLE_FOV",t.middleFov,30,150);
 return t;
}
const beamng_triple::Settings& tripleConfigured(){static const auto t=tripleConfig();return t;}
double testNumber(const char* name,double high){char t[32]{};const DWORD n=GetEnvironmentVariableA(name,t,sizeof(t));
 const double a=n&&n<sizeof(t)?strtod(t,nullptr):0;return std::isfinite(a)?std::clamp(a,0.0,high):0.0;}
// Imitate other headsets. VRSTEST_NOGAZE: 1 = no eye tracking, 2 = reported but silent.
// VRSTEST_CANT: degrees each eye is turned outward.
int testNoGaze(){static const int v=int(testNumber("VRSTEST_NOGAZE",2));return v;}
double testCant(){static const double v=testNumber("VRSTEST_CANT",20);return v;}
// M8.61: does this headset track the eyes? Asked before the game sizes its images.
bool headsetTracksEyes(const Dispatch& d,XrInstance instance,XrSystemId system){
 if(!d.gazeExtension||!d.getSystemProperties||testNoGaze()==1)return false;
 XrSystemEyeGazeInteractionPropertiesEXT gaze{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
 XrSystemProperties p{XR_TYPE_SYSTEM_PROPERTIES};p.next=&gaze;
 return XR_SUCCEEDED(d.getSystemProperties(instance,system,&p))&&gaze.supportsEyeGazeInteraction;
}
beamng_triple::SilentTracker silentTracker; // stateMutex
double followWidth=0,followHeight=0;       // stateMutex: the window that follows the gaze
beamng_triple::Tangents tangents(const XrFovf& f){return beamng_triple::fromAngles(f.angleLeft,f.angleRight,f.angleUp,f.angleDown);}
XrFovf angles(const beamng_triple::Tangents& t){
 return {float(std::atan(t.left)),float(std::atan(t.right)),float(std::atan(t.up)),float(std::atan(t.down))};
}
// Frame thread only. Creates this layer's two full-size output swapchains once.
bool tripleEnsureOutputs(const Dispatch& d,XrSession session,int64_t format,uint32_t fallbackWidth,uint32_t fallbackHeight){
 if(tripleOut[0].swapchain && tripleOut[1].swapchain)return true;
 if(tripleOutFailed || !d.createSwapchain || !d.enumerateSwapchainImages || !d.acquireSwapchainImage || !d.waitSwapchainImage || !d.releaseSwapchainImage)return false;
 std::array<uint32_t,2> w{},h{};
 {std::lock_guard<std::mutex> g(stateMutex);w=tripleFullWidth;h=tripleFullHeight;}
 for(int eye=0;eye<2;++eye){
  auto& o=tripleOut[eye];
  XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  ci.usageFlags=XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT|XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
  ci.format=format;ci.sampleCount=1;ci.faceCount=1;ci.arraySize=1;ci.mipCount=1;
  ci.width=w[eye]?w[eye]:fallbackWidth;ci.height=h[eye]?h[eye]:fallbackHeight;
  XrResult r=d.createSwapchain(session,&ci,&o.swapchain);
  uint32_t count=0;
  if(XR_SUCCEEDED(r))r=d.enumerateSwapchainImages(o.swapchain,0,&count,nullptr);
  std::vector<D3D12SwapchainImage> images(count,D3D12SwapchainImage{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR,nullptr,nullptr});
  if(XR_SUCCEEDED(r)&&count)r=d.enumerateSwapchainImages(o.swapchain,count,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
  char msg[200]{};
  sprintf_s(msg,sizeof(msg),"M8.55 quad views output swapchain eye=%d %ux%u format=%lld images=%u result=%d",eye,ci.width,ci.height,(long long)format,count,int(r));
  logLine(msg);
  if(XR_FAILED(r)||!count){tripleOutFailed=true;return false;}
  for(const auto& image:images)o.images.push_back(uint64_t(reinterpret_cast<uintptr_t>(image.texture)));
  o.width=ci.width;o.height=ci.height;
 }
 return true;
}
// M8.59 (pose_sync.hpp): the head poses located for the game, the one its camera script
// used, and the eye poses handed out per xrLocateViews call.
std::mutex syncMutex;
beamng_sync::Tracker tracker;
struct ServedPoses { uint64_t serial=0; XrQuaternionf orientation[2]{}; };
std::array<ServedPoses,64> servedPoses{};
uint64_t servedSerial=0,marksAtLocate=0;
beamng_sync::HalfRateControl halfRate;
struct SyncStats { uint64_t frames=0,none=0,one=0,more=0,halfFrames=0; double gapSum=0,gapMax=0,oldSum=0,oldMax=0; uint64_t gaps=0,age[4]{}; } syncStats;
std::atomic<double> displayPeriodMs{0};
// Tests without a wearer: a slow yaw added to every head pose, and pictures of the views.
double testSwayDegrees(){static const double v=[]{char t[32]{};const DWORD n=GetEnvironmentVariableA("VRSTEST_SWAY",t,sizeof(t));
  const double a=n&&n<sizeof(t)?strtod(t,nullptr):0;return std::isfinite(a)?std::clamp(a,0.0,45.0):0.0;}();return v;}
// VRSTEST_LEAN: metres the head also moves sideways, once every 1.5 s.
double testLeanMetres(){static const double v=[]{char t[32]{};const DWORD n=GetEnvironmentVariableA("VRSTEST_LEAN",t,sizeof(t));
  const double a=n&&n<sizeof(t)?strtod(t,nullptr):0;return std::isfinite(a)?std::clamp(a,0.0,0.5):0.0;}();return v;}
void testSway(XrPosef& p,XrTime time){
 const double amplitude=testSwayDegrees();if(amplitude<=0)return;
 const double half=amplitude*std::sin(double(time%int64_t(4000000000))*1e-9*3.14159265358979323846/2)*3.14159265358979323846/360;
 const float s=float(std::sin(half)),c=float(std::cos(half));
 const auto q=p.orientation;
 p.orientation={c*q.x+s*q.z,c*q.y+s*q.w,c*q.z-s*q.x,c*q.w-s*q.y};
 const float cs=c*c-s*s,sn=2*s*c;
 p.position={cs*p.position.x+sn*p.position.z,p.position.y,-sn*p.position.x+cs*p.position.z};
 p.position.x+=float(testLeanMetres()*std::sin(double(time%int64_t(1500000000))/1.5e9*2*3.14159265358979323846));
}
std::array<char,240> drawPattern{}; // Frame thread.
void testDump(){
 static const std::wstring folder=[]{std::wstring p(1024,L'\0');const DWORD n=GetEnvironmentVariableW(L"VRSTEST_DUMP",p.data(),DWORD(p.size()));
  p.resize(n<p.size()?n:0);return p;}();
 if(folder.empty())return;
 // A picture set whenever the file "go" appears in the folder; it is removed when taken.
 static unsigned poll=0;if(++poll%15)return;
 // gpu.txt: the game's GPU time now. Files "half" / "full" switch the wide views' rate.
 FILE* out=nullptr;if(!_wfopen_s(&out,(folder+L"\\gpu.txt").c_str(),L"w")&&out){fprintf(out,"%.2f\n",beamng_d3d12::gameGpuMs());fclose(out);}
 // pattern.txt: per frame, which wide views got a new picture (L, R, B both, - none).
 if(poll%240==0&&!_wfopen_s(&out,(folder+L"\\pattern.txt").c_str(),L"w")&&out){fwrite(drawPattern.data(),1,drawPattern.size(),out);fclose(out);}
 for(const bool half:{true,false})if(DeleteFileW((folder+(half?L"\\half":L"\\full")).c_str())){
  std::lock_guard<std::mutex> g(syncMutex);halfRate.mode=half?beamng_sync::HalfRate::on:beamng_sync::HalfRate::off;halfRate.active=half;}
 const std::wstring go=folder+L"\\go";
 if(GetFileAttributesW(go.c_str())==INVALID_FILE_ATTRIBUTES)return;
 DeleteFileW(go.c_str());beamng_triple_d3d12::dumpNext(folder.c_str());
}
// Frame thread. Ctrl+Shift+V switches HalfRate on or off in the headset; a line every 900 frames.
void syncFrame(){
 static bool keyDown=false;
 const bool down=(GetAsyncKeyState(VK_CONTROL)&0x8000)&&(GetAsyncKeyState(VK_SHIFT)&0x8000)&&(GetAsyncKeyState('V')&0x8000);
 std::lock_guard<std::mutex> g(syncMutex);
 if(down&&!keyDown){
  halfRate.mode=halfRate.active?beamng_sync::HalfRate::off:beamng_sync::HalfRate::on;halfRate.active=!halfRate.active;
  logLine(halfRate.active?"M8.59 wide views at half rate (Ctrl+Shift+V)":"M8.59 wide views at full rate (Ctrl+Shift+V)");
 }
 keyDown=down;
 auto& s=syncStats;
 if(s.frames<900)return;
 char m[640]{};sprintf_s(m,sizeof(m),"M8.59 pose sync: %s, script poses per frame none/one/more %llu/%llu/%llu, sample %d back, fit deg %.3f/%.3f/%.3f/%.3f over %u moving frames, wide vs eye deg mean %.3f max %.3f, half rate %llu of %llu, game GPU %.2f ms, display-time rule off by deg mean %.3f max %.3f, wide view age 0/1/2/other %llu/%llu/%llu/%llu",
   tracker.marks()?"on":"off (no script call; display-time rule used)",(unsigned long long)s.none,(unsigned long long)s.one,(unsigned long long)s.more,
   tracker.choice(),tracker.error(0),tracker.error(1),tracker.error(2),tracker.error(3),tracker.moving(),
   s.gaps?s.gapSum/double(s.gaps):0.0,s.gapMax,(unsigned long long)s.halfFrames,(unsigned long long)s.frames,beamng_d3d12::gameGpuMs(),s.oldSum/double(s.frames),s.oldMax,(unsigned long long)s.age[0],(unsigned long long)s.age[1],(unsigned long long)s.age[2],(unsigned long long)s.age[3]);
 logLine(m);s=SyncStats{};
}
// Frame thread. Composes and returns true when `out` replaces the game's projection layer.
bool tripleCompose(const Dispatch& d,XrSession session,const XrCompositionLayerProjection& projection,
                   XrCompositionLayerProjection& out,XrCompositionLayerProjectionView views[2]){
 if(projection.viewCount!=2 || !projection.views || !beamng_triple_d3d12::ready())return false;
 std::array<XrFovf,2> full{};int64_t format=0;bool fullValid=false;beamng_triple::Settings set{};
 {std::lock_guard<std::mutex> g(stateMutex);full=tripleFull;fullValid=tripleFullValid;set=tripleSettings;
  auto sc=m843Swapchains.find(projection.views[0].subImage.swapchain);if(sc!=m843Swapchains.end())format=sc->second.format;}
 if(!fullValid || !format)return false;
 uint64_t wideSerial[2]{};
 if(set.middle)beamng_triple_d3d12::keepWide(wideSerial);
 {static uint64_t was[2]{},n=0;const bool l=wideSerial[0]!=was[0],r=wideSerial[1]!=was[1];was[0]=wideSerial[0];was[1]=wideSerial[1];
  drawPattern[size_t(n++%drawPattern.size())]=l&&r?'B':l?'L':r?'R':'-';}
 const auto& rect=projection.views[0].subImage.imageRect;
 const double shareW=std::max(.05,set.sharpWidth),shareH=std::max(.05,set.sharpHeight);
 if(!tripleEnsureOutputs(d,session,format,uint32_t(rect.extent.width/shareW),uint32_t(rect.extent.height/shareH)))return false;
 uint32_t index[2]{};bool acquired[2]{};
 bool ok=true;
 for(int eye=0;eye<2&&ok;++eye){
  ok=XR_SUCCEEDED(d.acquireSwapchainImage(tripleOut[eye].swapchain,nullptr,&index[eye]));
  if(!ok)break;
  acquired[eye]=true;
  XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};wait.timeout=100000000; // 100 ms
  ok=XR_SUCCEEDED(d.waitSwapchainImage(tripleOut[eye].swapchain,&wait)) && index[eye]<tripleOut[eye].images.size();
 }
 if(ok){
  beamng_triple_d3d12::EyeInput in[2]{};
  for(int eye=0;eye<2;++eye){
   const auto& v=projection.views[eye];auto& c=in[eye].constants;
   // M8.55: each eye's wide view sits at that eye and faces its way (the Lua mod copies
   // the eye's camera); the right one is two rows taller, which tells them apart.
   auto wideSet=set;if(eye==1)wideSet.middleHeight+=2;
   double halfX=1,halfY=1;beamng_triple::middleHalf(wideSet,halfX,halfY);
   // M8.59: the picture in the wide view belongs to the eye pose it was drawn with, which is
   // an older one when it is drawn every other frame or a layer above adds frames.
   auto middlePose=v.pose.orientation;
   {std::lock_guard<std::mutex> g(syncMutex);const auto& w=servedPoses[wideSerial[eye]%servedPoses.size()];
    if(wideSerial[eye]&&w.serial==wideSerial[eye])middlePose=w.orientation[eye];
    // Which locate call this image's pose came from, to report how much older the wide view is.
    uint64_t age=3;
    for(uint64_t back=0;back<8&&back<servedSerial;++back){const auto& p=servedPoses[(servedSerial-back)%servedPoses.size()].orientation[eye];const auto& q=v.pose.orientation;
     if(p.x==q.x&&p.y==q.y&&p.z==q.z&&p.w==q.w){if(servedSerial-back>=wideSerial[eye])age=std::min<uint64_t>(servedSerial-back-wideSerial[eye],3);break;}}
    ++syncStats.age[age];}
   const auto o=tangents(full[eye]),w=tangents(v.fov);
   c.out[0]=float(o.left);c.out[1]=float(o.right);c.out[2]=float(o.up);c.out[3]=float(o.down);
   c.win[0]=float(w.left);c.win[1]=float(w.right);c.win[2]=float(w.up);c.win[3]=float(w.down);
   c.middle[0]=float(halfX);c.middle[1]=float(halfY);c.middle[2]=float(set.feather);
   float rows[3][4]{};
   beamng_triple::relativeRotation({middlePose.x,middlePose.y,middlePose.z,middlePose.w},
     {v.pose.orientation.x,v.pose.orientation.y,v.pose.orientation.z,v.pose.orientation.w},rows);
   std::copy(rows[0],rows[0]+4,c.rot0);std::copy(rows[1],rows[1]+4,c.rot1);std::copy(rows[2],rows[2]+4,c.rot2);
   c.flags[0]=set.roundShape?1.f:0.f;
   in[eye].rectX=v.subImage.imageRect.offset.x;in[eye].rectY=v.subImage.imageRect.offset.y;
   in[eye].rectWidth=v.subImage.imageRect.extent.width;in[eye].rectHeight=v.subImage.imageRect.extent.height;
  }
  testDump();
  const uint64_t outputs[2]{tripleOut[0].images[index[0]],tripleOut[1].images[index[1]]};
  ok=beamng_triple_d3d12::compose(in,outputs,set.middle);
 }
 for(int eye=0;eye<2;++eye)if(acquired[eye])d.releaseSwapchainImage(tripleOut[eye].swapchain,nullptr);
 if(!ok)return false;
 out=projection;
 for(int eye=0;eye<2;++eye){
  views[eye]=projection.views[eye];
  views[eye].next=nullptr; // The game's depth images no longer match the submitted colour.
  views[eye].fov=full[eye];
  views[eye].subImage.swapchain=tripleOut[eye].swapchain;
  views[eye].subImage.imageArrayIndex=0;
  views[eye].subImage.imageRect={{0,0},{int32_t(tripleOut[eye].width),int32_t(tripleOut[eye].height)}};
 }
 out.views=views;
 return true;
}
}
// M8.59: the launcher's in-game script talks to this layer over a loopback UDP socket (BeamNG
// gives its scripts sockets, not native calls). Bound to 127.0.0.1 only, on a free port that
// is written to the wide-view file together with a random key every message must start with.
//  "<key> P qx qy qz qw"  the head orientation the camera script just received
//  "<key> F gap"          once per script frame; gap = degrees between the last wide view and
//                         its eye (< 0: unknown). Answered with "1" (half rate) or "0".
// drainScript runs before every head pose is recorded and in xrLocateViews, so a message is
// matched against exactly the poses that were located before it was sent.
struct ScriptLink { SOCKET socket=INVALID_SOCKET; uint32_t port=0,key=0; bool tried=false; } scriptLink; // Guarded by syncMutex.
void openScriptLink(){ // Caller holds syncMutex.
 auto& l=scriptLink;if(l.tried)return;
 l.tried=true;
 WSADATA data{};if(WSAStartup(MAKEWORD(2,2),&data)){logLine("M8.59 WARNING: no sockets; display-time pose rule used");return;}
 l.socket=::socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
 sockaddr_in a{};a.sin_family=AF_INET;a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);a.sin_port=0;
 int size=sizeof(a);u_long nonblocking=1;
 if(l.socket==INVALID_SOCKET||bind(l.socket,reinterpret_cast<sockaddr*>(&a),sizeof(a))||getsockname(l.socket,reinterpret_cast<sockaddr*>(&a),&size)||
    ioctlsocket(l.socket,FIONBIO,&nonblocking)){
  if(l.socket!=INVALID_SOCKET)closesocket(l.socket);
  l.socket=INVALID_SOCKET;logLine("M8.59 WARNING: loopback socket failed; display-time pose rule used");return;
 }
 l.port=ntohs(a.sin_port);
 std::random_device random;l.key=random()%900000000u+100000000u;
}
void drainScript(){ // Caller holds syncMutex.
 const auto& l=scriptLink;if(l.socket==INVALID_SOCKET)return;
 for(int i=0;i<32;++i){
  char text[256];sockaddr_in from{};int size=sizeof(from);
  const int n=recvfrom(l.socket,text,sizeof(text)-1,0,reinterpret_cast<sockaddr*>(&from),&size);
  if(n==SOCKET_ERROR){if(WSAGetLastError()==WSAECONNRESET)continue;break;}
  text[n]=0;
  unsigned key=0;char kind=0;double v[4]{};
  const int got=sscanf_s(text,"%u %c %lf %lf %lf %lf",&key,&kind,1,&v[0],&v[1],&v[2],&v[3]);
  if(got<3||key!=l.key)continue;
  bool finite=true;for(double x:v)finite=finite&&std::isfinite(x);
  if(!finite)continue;
  if(kind=='P'&&got==6)tracker.mark({v[0],v[1],v[2],v[3]});
  else if(kind=='F'){
   if(v[0]>=0){syncStats.gapSum+=v[0];syncStats.gapMax=std::max(syncStats.gapMax,v[0]);++syncStats.gaps;}
   const bool half=halfRate.update(beamng_d3d12::gameGpuMs(),displayPeriodMs.load(),GetTickCount64());
   if(half)++syncStats.halfFrames;
   sendto(l.socket,half?"1":"0",1,0,reinterpret_cast<const sockaddr*>(&from),size);
  }
 }
}
// M8.57 quad views: one head pose for the focus and wide views. BeamNG's Lua camera (and
// so the wide views) takes the head pose the game locates early in the frame (the first
// xrLocateSpace of a VIEW space for that display time); the engine then calls
// xrLocateViews about 5 ms later and the runtime's newer prediction moves the eyes. While
// the head turns the two differ (M8.56 timeline: about 0.4 deg at 100 deg/s, more when
// frames run late), so the wide views swam around the world while the focus views held
// still. The eyes are now built from that first head pose too: each eye keeps its offset
// from the runtime's head but follows the camera's head pose, and the game submits what
// it rendered, so the runtime still reprojects correctly.
std::mutex headMutex;
std::unordered_set<uint64_t> viewSpaces;
struct HeadSample { XrSpace space=XR_NULL_HANDLE,base=XR_NULL_HANDLE; XrTime time=0; XrPosef pose{}; bool valid=false; };
HeadSample firstHead;
// The newest located head pose for the newest display time, and the last one for the
// display time before it: BeamNG's Lua update runs while the previous frame is still
// being rendered, so its camera takes the last pose located for that previous frame.
HeadSample lastHead,prevHead;
std::atomic<uint64_t> headAligned{0};
XrQuaternionf qMul(const XrQuaternionf& a,const XrQuaternionf& b){
 return {a.w*b.x+a.x*b.w+a.y*b.z-a.z*b.y,a.w*b.y-a.x*b.z+a.y*b.w+a.z*b.x,a.w*b.z+a.x*b.y-a.y*b.x+a.z*b.w,a.w*b.w-a.x*b.x-a.y*b.y-a.z*b.z};
}
XrQuaternionf qConj(const XrQuaternionf& q){return {-q.x,-q.y,-q.z,q.w};}
XrVector3f qRotate(const XrQuaternionf& q,const XrVector3f& v){
 const XrQuaternionf p{v.x,v.y,v.z,0};const XrQuaternionf r=qMul(qMul(q,p),qConj(q));return {r.x,r.y,r.z};
}
// The eye pose `eye` moved from head `from` to head `to`, keeping its offset from the head.
XrPosef moveWithHead(const XrPosef& eye,const XrPosef& from,const XrPosef& to){
 const XrQuaternionf inv=qConj(from.orientation);
 const XrQuaternionf relQ=qMul(inv,eye.orientation);
 const XrVector3f relP=qRotate(inv,{eye.position.x-from.position.x,eye.position.y-from.position.y,eye.position.z-from.position.z});
 XrPosef out{};out.orientation=qMul(to.orientation,relQ);
 const XrVector3f w=qRotate(to.orientation,relP);
 out.position={to.position.x+w.x,to.position.y+w.y,to.position.z+w.z};
 return out;
}

// M8.56 pose timeline (quad views): which head poses the game asks for and when, over
// 90 frames from the 1800th xrWaitFrame. The wide views take the head pose BeamNG's Lua
// gets while it updates the camera; if the engine asks the runtime again just before it
// renders the eyes, the two differ while the head turns and the views slip apart.
std::atomic<uint64_t> poseTraceWaits{0};
bool poseTraceOn(){const uint64_t n=poseTraceWaits.load(std::memory_order_relaxed);return tripleActive&&n>=1800&&n<1890;}
void poseTrace(const char* what,XrTime time,const XrPosef* pose,const void* a=nullptr,const void* b=nullptr){
 if(!poseTraceOn())return;
 LARGE_INTEGER now{},freq{};QueryPerformanceCounter(&now);QueryPerformanceFrequency(&freq);
 char msg[300]{};
 if(pose)sprintf_s(msg,sizeof(msg),"M8.56 f=%llu t=%.3f ms %s display=%lld q=(%.4f,%.4f,%.4f,%.4f) p=(%.4f,%.4f,%.4f) %p %p",
   (unsigned long long)poseTraceWaits.load(),double(now.QuadPart)*1000.0/double(freq.QuadPart),what,(long long)time,
   pose->orientation.x,pose->orientation.y,pose->orientation.z,pose->orientation.w,pose->position.x,pose->position.y,pose->position.z,a,b);
 else sprintf_s(msg,sizeof(msg),"M8.56 f=%llu t=%.3f ms %s display=%lld",(unsigned long long)poseTraceWaits.load(),
   double(now.QuadPart)*1000.0/double(freq.QuadPart),what,(long long)time);
 logLine(msg);
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeLocateSpace(XrSpace space,XrSpace baseSpace,XrTime time,XrSpaceLocation* location){
 Dispatch d{};
 {std::lock_guard<std::mutex> g(stateMutex);if(!instances.empty())d=instances.begin()->second;}
 if(!d.locateSpace)return XR_ERROR_FUNCTION_UNSUPPORTED;
 const XrResult r=d.locateSpace(space,baseSpace,time,location);
 if(XR_SUCCEEDED(r)&&location&&tripleActive&&testSwayDegrees()>0){
  std::lock_guard<std::mutex> g(headMutex);if(viewSpaces.count(uint64_t(space)))testSway(location->pose,time);
 }
 if(XR_SUCCEEDED(r)&&location&&tripleActive&&(location->locationFlags&XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)&&
    (location->locationFlags&XR_SPACE_LOCATION_POSITION_VALID_BIT)){
  std::lock_guard<std::mutex> g(headMutex);
  // The first located head pose for a display time is the one the Lua camera takes.
  if(viewSpaces.count(uint64_t(space))){
   if(time!=firstHead.time||baseSpace!=firstHead.base)firstHead={space,baseSpace,time,location->pose,true};
   if(lastHead.valid&&time>lastHead.time)prevHead=lastHead;
   if(!lastHead.valid||time>=lastHead.time)lastHead={space,baseSpace,time,location->pose,true};
   const auto& o=location->pose.orientation;const auto& p=location->pose.position;
   std::lock_guard<std::mutex> g2(syncMutex);
   drainScript();
   tracker.sample({uint64_t(space),uint64_t(baseSpace),time,{o.x,o.y,o.z,o.w},{p.x,p.y,p.z},true});
  }
 }
 if(XR_SUCCEEDED(r)&&location&&poseTraceOn())poseTrace("locateSpace",time,&location->pose,(void*)space,(void*)baseSpace);
 return r;
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeBeginSession(XrSession session,const XrSessionBeginInfo* info){
 auto c=frameContext(session);if(!c.dispatch.beginSession)return XR_ERROR_FUNCTION_UNSUPPORTED;
 const auto result=c.dispatch.beginSession(session,info);
 if(result==XR_SUCCESS && c.turbo && info && info->primaryViewConfigurationType==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO){
  c.turbo->start();logLine("M8.31 TURBO enabled: single-frame async wait; experimental, motion reprojection may be incompatible");
 }
 return result;
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeEndSession(XrSession session){
 auto c=frameContext(session);if(!c.dispatch.endSession)return XR_ERROR_FUNCTION_UNSUPPORTED;
 if(c.turbo){c.turbo->stop();turboReport(c.turbo);}
 return c.dispatch.endSession(session);
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeDestroySession(XrSession session){
 auto c=frameContext(session);if(!c.dispatch.destroySession)return XR_ERROR_FUNCTION_UNSUPPORTED;
 if(c.turbo){c.turbo->stop();turboReport(c.turbo);}
 if(tripleActive && c.dispatch.destroySwapchain){
  bool ours=false;{std::lock_guard<std::mutex> g(stateMutex);ours=session==tripleSession;}
  if(ours)for(auto& o:tripleOut)if(o.swapchain){c.dispatch.destroySwapchain(o.swapchain);o=TripleOutput{};}
 }
 const auto result=c.dispatch.destroySession(session);
 if(XR_SUCCEEDED(result)){std::lock_guard<std::mutex> lock(stateMutex);eraseSessionState(session);}
 return result;
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeBeginFrame(XrSession session,const XrFrameBeginInfo* info){
 auto c=frameContext(session);if(!c.dispatch.beginFrame)return XR_ERROR_FUNCTION_UNSUPPORTED;
 poseTrace("beginFrame",0,nullptr);
 return c.turbo?c.turbo->begin(info):c.dispatch.beginFrame(session,info);
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeDestroySwapchain(XrSwapchain swapchain){
 FrameContext c{};
 {std::lock_guard<std::mutex> lock(stateMutex);auto owner=swapchainSessions.find(swapchain);
  if(owner!=swapchainSessions.end()){
   auto s=sessions.find(owner->second);if(s!=sessions.end()){
    c.turbo=s->second.turbo;auto i=instances.find(s->second.instance);if(i!=instances.end())c.dispatch=i->second;
   }
  }
  if(!c.dispatch.destroySwapchain && !instances.empty())c.dispatch=instances.begin()->second;
 }
 if(!c.dispatch.destroySwapchain)return XR_ERROR_FUNCTION_UNSUPPORTED;
 if(c.turbo)c.turbo->drain();
 const auto result=c.dispatch.destroySwapchain(swapchain);
 if(XR_SUCCEEDED(result)){std::lock_guard<std::mutex> lock(stateMutex);swapchainSessions.erase(swapchain);m75SwapchainImage.erase(swapchain);m843Swapchains.erase(swapchain);}
 return result;
}
// M7.4e: read-only OpenXR stereo projection diagnostics.
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeCreateSwapchain(XrSession session,const XrSwapchainCreateInfo* ci,XrSwapchain* out){
 Dispatch d{};
 {std::lock_guard<std::mutex> g(stateMutex); auto s=sessions.find(session);if(s!=sessions.end()){auto i=instances.find(s->second.instance);if(i!=instances.end())d=i->second;}}
 if(!d.createSwapchain)return XR_ERROR_FUNCTION_UNSUPPORTED;
 XrResult r=d.createSwapchain(session,ci,out);
 if(XR_SUCCEEDED(r)&&ci&&out){
  {std::lock_guard<std::mutex> lock(stateMutex);swapchainSessions[*out]=session;m843Swapchains[*out].format=ci->format;}
  char msg[384]{};
  sprintf_s(msg,sizeof(msg),"M7.4e swapchain=%p dims=%ux%u array=%u faces=%u samples=%u usage=0x%llX format=%lld",
    (void*)*out,ci->width,ci->height,ci->arraySize,ci->faceCount,ci->sampleCount,
    (unsigned long long)ci->usageFlags,(long long)ci->format);logLine(msg);
  // Require a PAIR of identically sized render swapchains. Ignore single UI
  // swapchains, cubemaps and array layers. No hardcoded headset resolution.
  if(ci->width>=640 && ci->height>=640 && ci->arraySize==1 && ci->faceCount==1 && ci->sampleCount==1){
   const uint64_t key=(uint64_t(ci->width)<<32)|ci->height;
   bool publish=false;
   {std::lock_guard<std::mutex> g(stateMutex);
    auto& pair=m814PairStates[session];
    if(pair.lastKey!=key){pair.lastKey=key;pair.streak=1;}
    else ++pair.streak;
    publish=(pair.streak % 2u)==0;
   }
   if(publish){m814Publish(ci->width,ci->height);
    char m[200]{};sprintf_s(m,"M8.14 XR_EYE_RESOLUTION width=%u height=%u source=SWAPCHAIN_PAIR",ci->width,ci->height);logLine(m);
   }
  }
 }
 return r;
}
// M7.4f: log actual VkImage handles from each OpenXR swapchain.
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeEnumerateSwapchainImages(
 XrSwapchain swapchain,uint32_t capacity,uint32_t* count,XrSwapchainImageBaseHeader* images){
 Dispatch d{};
 {std::lock_guard<std::mutex> g(stateMutex);
  // Swapchain ownership is not exposed in this callback; use the resolved
  // runtime function from the live OpenXR instance (BeamNG has one instance).
  for(const auto& kv:instances){if(kv.second.enumerateSwapchainImages){d=kv.second;break;}}
 }
 if(!d.enumerateSwapchainImages)return XR_ERROR_FUNCTION_UNSUPPORTED;
 XrResult r=d.enumerateSwapchainImages(swapchain,capacity,count,images);
 static unsigned reported=0;
 if(XR_SUCCEEDED(r)&&count&&images&&capacity>=*count&&reported<160){
  if(*count && images[0].type==XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR){
   for(uint32_t i=0;i<*count&&reported<160;++i){
    const auto* vi=&reinterpret_cast<const XrSwapchainImageVulkanKHR*>(images)[i];
    if(vi->type!=XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR)break;
    char msg[256]{};
    sprintf_s(msg,sizeof(msg),"M7.4f swapchain=%p imageIndex=%u VkImage=%p",
      (void*)swapchain,i,(void*)vi->image);
    logLine(msg);
    {std::lock_guard<std::mutex> guard(stateMutex); {auto& entries=m75SwapchainImage[swapchain];if(entries.size()<=i)entries.resize(i+1);entries[i]=static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vi->image));}}
    ++reported;
   }
  }else if(*count && images[0].type==XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR){
   for(uint32_t i=0;i<*count&&reported<160;++i){
    const auto* di=&reinterpret_cast<const D3D12SwapchainImage*>(images)[i];
    if(di->type!=XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR)break;
    char msg[256]{};
    sprintf_s(msg,sizeof(msg),"M8.40 swapchain=%p imageIndex=%u ID3D12Resource=%p",
      (void*)swapchain,i,di->texture);
    logLine(msg);
    {std::lock_guard<std::mutex> guard(stateMutex); {auto& entries=m75SwapchainImage[swapchain];if(entries.size()<=i)entries.resize(i+1);entries[i]=static_cast<uint64_t>(reinterpret_cast<uintptr_t>(di->texture));}}
    ++reported;
   }
  }else{logLine("M7.4f swapchain images are neither Vulkan nor D3D12 KHR type");++reported;}
 }
 return r;
}
Dispatch swapchainDispatch(XrSwapchain swapchain){ // Caller holds stateMutex.
 auto owner=swapchainSessions.find(swapchain);
 if(owner!=swapchainSessions.end()){auto s=sessions.find(owner->second);
  if(s!=sessions.end()){auto i=instances.find(s->second.instance);if(i!=instances.end())return i->second;}}
 return instances.empty()?Dispatch{}:instances.begin()->second;
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeAcquireSwapchainImage(XrSwapchain swapchain,const XrSwapchainImageAcquireInfo* info,uint32_t* index){
 Dispatch d{};{std::lock_guard<std::mutex> g(stateMutex);d=swapchainDispatch(swapchain);}
 if(!d.acquireSwapchainImage)return XR_ERROR_FUNCTION_UNSUPPORTED;
 const auto r=d.acquireSwapchainImage(swapchain,info,index);
 if(XR_SUCCEEDED(r)&&index){std::lock_guard<std::mutex> g(stateMutex);auto it=m843Swapchains.find(swapchain);
  if(it!=m843Swapchains.end()&&it->second.acquired.size()<8)it->second.acquired.push_back(*index);}
 return r;
}
// M8.43: crop/lens/outline on D3D12 eye images; the game has submitted its
// rendering, and the runtime reads the image only after this release.
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeReleaseSwapchainImage(XrSwapchain swapchain,const XrSwapchainImageReleaseInfo* info){
 Dispatch d{};uint64_t texture=0;int eye=-1;int64_t format=0;
 {std::lock_guard<std::mutex> g(stateMutex);d=swapchainDispatch(swapchain);
  auto it=m843Swapchains.find(swapchain);
  if(it!=m843Swapchains.end()&&!it->second.acquired.empty()){
   const uint32_t index=it->second.acquired.front();it->second.acquired.erase(it->second.acquired.begin());
   eye=it->second.eye;format=it->second.format;
   auto images=m75SwapchainImage.find(swapchain);
   if(images!=m75SwapchainImage.end()&&index<images->second.size())texture=images->second[index];
  }
 }
 if(!d.releaseSwapchainImage)return XR_ERROR_FUNCTION_UNSUPPORTED;
 if(texture&&eye>=0){
  // M8.54: the runtime owns the image after release, so the sharp window is copied now.
  if(tripleActive)beamng_triple_d3d12::captureEye(texture,eye,uint64_t(swapchain));
  else beamng_d3d12::finishEyeImage(texture,eye,uint32_t(format));
 }
 return d.releaseSwapchainImage(swapchain,info);
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeEndFrame(XrSession session,const XrFrameEndInfo* info){
 Dispatch d{};
 {std::lock_guard<std::mutex> g(stateMutex);auto s=sessions.find(session);if(s!=sessions.end()){auto i=instances.find(s->second.instance);if(i!=instances.end())d=i->second;}}
 if(!d.endFrame)return XR_ERROR_FUNCTION_UNSUPPORTED;
 if(info&&info->layers&&tripleActive)for(uint32_t li=0;li<info->layerCount;++li){
  const auto* l=reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[li]);
  if(!l||l->type!=XR_TYPE_COMPOSITION_LAYER_PROJECTION||l->viewCount!=2||!l->views)continue;
  const uint64_t keys[2]{uint64_t(l->views[0].subImage.swapchain),uint64_t(l->views[1].subImage.swapchain)};
  beamng_triple_d3d12::pinEyes(keys);break;
 }
 if(info&&poseTraceOn())for(uint32_t li=0;li<info->layerCount;++li){
  const auto* l=reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[li]);
  if(l&&l->type==XR_TYPE_COMPOSITION_LAYER_PROJECTION&&l->viewCount>=1&&l->views)
   poseTrace("endFrame L",info->displayTime,&l->views[0].pose,(void*)l->space);
 }
 static unsigned reported=0;
 if(info && reported<64){
  for(uint32_t li=0;li<info->layerCount && reported<64;++li){
   const XrCompositionLayerBaseHeader* layer=info->layers?info->layers[li]:nullptr;
   if(!layer || layer->type!=XR_TYPE_COMPOSITION_LAYER_PROJECTION)continue;
   const auto* projection=reinterpret_cast<const XrCompositionLayerProjection*>(layer);
   for(uint32_t vi=0;vi<projection->viewCount && reported<64;++vi){
    const auto& v=projection->views[vi];const auto& sub=v.subImage;
    char msg[400]{};
    sprintf_s(msg,sizeof(msg),"M7.4e projection layer=%u eyeView=%u viewCount=%u swapchain=%p arrayIndex=%u rect=%d,%d %dx%d",
      li,vi,projection->viewCount,(void*)sub.swapchain,sub.imageArrayIndex,
      sub.imageRect.offset.x,sub.imageRect.offset.y,sub.imageRect.extent.width,sub.imageRect.extent.height);
    logLine(msg);++reported;
   }
  }
 }
 // Publish only projection layer 0; eye 0/1 must both have known images.
 if(info && info->layers) {
  uint64_t images[2][3]{};
  for(uint32_t li=0;li<info->layerCount;++li){
   const auto* layer=info->layers[li];
   if(!layer || layer->type!=XR_TYPE_COMPOSITION_LAYER_PROJECTION)continue;
   const auto* projection=reinterpret_cast<const XrCompositionLayerProjection*>(layer);
   if(projection->viewCount>=2 && projection->views){
    // The projection rect is the eye image the game renders, unlike UI swapchain pairs.
    const auto& extent=projection->views[0].subImage.imageRect.extent;
    if(extent.width>0 && extent.height>0)beamng_d3d12::setEyeSize(uint32_t(extent.width),uint32_t(extent.height));
    std::lock_guard<std::mutex> guard(stateMutex);
    for(int eye=0;eye<2;++eye){auto sc=m843Swapchains.find(projection->views[eye].subImage.swapchain);if(sc!=m843Swapchains.end())sc->second.eye=eye;}
    for(int eye=0;eye<2;++eye){auto it=m75SwapchainImage.find(projection->views[eye].subImage.swapchain);
     if(it!=m75SwapchainImage.end())for(size_t j=0;j<it->second.size()&&j<3;++j)images[eye][j]=it->second[j];}
   }
   break;
  }
  if(images[0][0] && images[1][0] && images[0][0]!=images[1][0]){
   m75Publish(images);
   beamng_d3d12::setEyeImages(&images[0][0],6);
   static unsigned n=0;if(m817Verbose() && (++n%180)==1){char b[256]{};sprintf_s(b,"M7.5a OpenXR eyeImages L=%p R=%p",(void*)(uintptr_t)images[0][0],(void*)(uintptr_t)images[1][0]);logLine(b);}
  }
 }
 beamng_d3d12::frame();
 const auto c=frameContext(session);
 // M8.54: submit this layer's full-field-of-view images in place of the narrow eyes.
 XrFrameEndInfo tripleInfo{};std::vector<const XrCompositionLayerBaseHeader*> tripleLayers;
 XrCompositionLayerProjection tripleProjection{};XrCompositionLayerProjectionView tripleViews[2]{};
 bool ours=false;
 if(tripleActive && info && info->layers){{std::lock_guard<std::mutex> g(stateMutex);ours=session==tripleSession;}}
 if(ours){
  syncFrame();
  for(uint32_t li=0;li<info->layerCount;++li){
   const auto* layer=info->layers[li];
   if(!layer || layer->type!=XR_TYPE_COMPOSITION_LAYER_PROJECTION)continue;
   if(tripleCompose(d,session,*reinterpret_cast<const XrCompositionLayerProjection*>(layer),tripleProjection,tripleViews)){
    tripleLayers.assign(info->layers,info->layers+info->layerCount);
    tripleLayers[li]=reinterpret_cast<const XrCompositionLayerBaseHeader*>(&tripleProjection);
    tripleInfo=*info;tripleInfo.layers=tripleLayers.data();
    info=&tripleInfo;
   }
   break;
  }
 }
 return c.turbo?c.turbo->end(info):d.endFrame(session,info);
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeGetInstanceProcAddr(XrInstance instance,const char* name,PFN_xrVoidFunction* function);
// Loader entrypoint: chain to the next API layer, enable supported optional
// extensions, and resolve only downstream pointers (never our own interceptors).
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeCreateApiLayerInstance(const XrInstanceCreateInfo* info,const XrApiLayerCreateInfo* layerInfo,XrInstance* instance);

// M8.42: D3D12 foveation uses the same [Foveation]/[Tracking] settings as the Vulkan layer.
float m842Size(const char* name,float fallback){
 char v[32]{};const DWORD n=beamng_config::read(name,v,sizeof(v));
 if(!n||n>=sizeof(v))return fallback;
 char* end=nullptr;const float value=strtof(v,&end);
 return end!=v && !*end && std::isfinite(value) && value>=0.f && value<=1.f ? value : fallback;
}
uint8_t m842Rate(const char* name,uint8_t fallback){
 char v[16]{};if(!beamng_config::read(name,v,sizeof(v)))return fallback;
 return !strcmp(v,"1x1")?beamng_ffr::rate(1,1):!strcmp(v,"2x2")?beamng_ffr::rate(2,2):!strcmp(v,"4x4")?beamng_ffr::rate(4,4):fallback;
}
// M8.43: [Scissor], [LensMask] and [Debug] on D3D12, same settings as the Vulkan layer.
double m843Fraction(const char* name,double fallback){
 char v[32]{};const DWORD n=beamng_config::read(name,v,sizeof(v));
 if(!n||n>=sizeof(v))return fallback;
 char* end=nullptr;const double value=strtod(v,&end);
 return end!=v && !*end && std::isfinite(value) ? std::clamp(value,0.0,0.49) : fallback;
}
// M8.50: [Renderer] VRDrawDistance replaces the 10000 m far distance of the game's VR views.
// Called once the game's OpenXR instance exists (the VR code is loaded by then).
// The launcher passes the saved in-game pick in the same variable when the INI
// value is unchanged; "off" leaves the variable unset and nothing is scanned.
void m850VrDrawDistance(){
 static std::once_flag once;
 std::call_once(once,[]{
  char v[32]{};const DWORD n=beamng_config::read("BEAMNG_VRS_VR_DRAW_DISTANCE",v,sizeof(v));
  if(!n||n>=sizeof(v))return;
  char* end=nullptr;const double distance=strtod(v,&end);
  if(end!=v && !*end && std::isfinite(distance) && distance>0)beamng_far::patchRunningGame(logLine,distance);
 });
}
// M8.51: the launcher names a file (BEAMNG_VRS_VR_DRAW_DISTANCE_FILE) that the game's
// Lua UI app and radial menu write as "distance=N". A new value is applied live.
// Called from xrWaitFrame every 45 frames (~0.5 s at 90 Hz): one file-time check
// per call, and the file is only read when its write time changes.
void m851LiveDrawDistance(){
 static const std::wstring path=[]{
  std::wstring p(32768,L'\0');const DWORD n=GetEnvironmentVariableW(L"BEAMNG_VRS_VR_DRAW_DISTANCE_FILE",p.data(),DWORD(p.size()));
  p.resize(n<p.size()?n:0);return p;
 }();
 if(path.empty())return;
 // xrWaitFrame may run on more than one thread; a busy poll is just skipped.
 static std::mutex pollMutex;
 std::unique_lock<std::mutex> lock(pollMutex,std::try_to_lock);
 if(!lock.owns_lock())return;
 static FILETIME seen{};
 static double applied=0;
 WIN32_FILE_ATTRIBUTE_DATA a{};
 if(!GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&a) || !CompareFileTime(&a.ftLastWriteTime,&seen))return;
 const HANDLE file=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
 if(file==INVALID_HANDLE_VALUE)return;
 char text[128]{};DWORD size=0;
 const BOOL ok=ReadFile(file,text,sizeof(text)-1,&size,nullptr);
 CloseHandle(file);
 if(!ok)return;
 text[size]='\0';
 const char* at=strstr(text,"distance=");
 if(!at)return; // Possibly read mid-write: retried at the next poll.
 char* end=nullptr;const double distance=strtod(at+9,&end);
 if(end==at+9 || !std::isfinite(distance) || distance<100 || distance>1000000)return;
 // Only a complete, valid value marks this write time as handled.
 seen=a.ftLastWriteTime;
 if(distance==applied)return;
 applied=distance;
 char msg[128]{};
 if(beamng_far::setDistance(distance))sprintf_s(msg,sizeof(msg),"M8.51 VR draw distance live: %.0f m",distance);
 else sprintf_s(msg,sizeof(msg),"M8.51 VR draw distance WARNING: %.0f m not applied (VRDrawDistance off or nothing patched at start)",distance);
 logLine(msg);
}
beamng_d3d12::Effects m843Effects(){
 beamng_d3d12::Effects e{};
 e.crop=enabled("BEAMNG_VRS_SCISSOR_ENABLE");
 const double top=m843Fraction("BEAMNG_VRS_SCISSOR_TOP",.30),bottom=m843Fraction("BEAMNG_VRS_SCISSOR_BOTTOM",.30);
 const double left=m843Fraction("BEAMNG_VRS_SCISSOR_LEFT",0),right=m843Fraction("BEAMNG_VRS_SCISSOR_RIGHT",0);
 e.margins[0]={top,bottom,m843Fraction("BEAMNG_VRS_SCISSOR_LEFT_EYE_LEFT",left),m843Fraction("BEAMNG_VRS_SCISSOR_LEFT_EYE_RIGHT",right)};
 e.margins[1]={top,bottom,m843Fraction("BEAMNG_VRS_SCISSOR_RIGHT_EYE_LEFT",left),m843Fraction("BEAMNG_VRS_SCISSOR_RIGHT_EYE_RIGHT",right)};
 e.lensMask=enabled("BEAMNG_VRS_LENS_MASK");
 char v[32]{};const DWORD n=beamng_config::read("BEAMNG_VRS_LENS_MASK_SIZE",v,sizeof(v));
 if(n&&n<sizeof(v)){char* end=nullptr;const double size=strtod(v,&end);
  if(end!=v && !*end && std::isfinite(size) && size>=beamng_lens::minSize && size<=beamng_lens::maxSize)e.lensSize=size;}
 e.outline=enabled("BEAMNG_VRS_DEBUG_OUTLINE");
 return e;
}
// M8.58 quad views: [Scissor] Enabled=true cuts the same edges from the composed eyes
// (see beamng_triple::Cut); all zero when Scissor is off.
const std::array<beamng_triple::Cut,2>& tripleCut(){
 static const auto cut=[]{
  std::array<beamng_triple::Cut,2> c{};
  const auto e=m843Effects();
  if(e.crop)for(int i=0;i<2;++i)c[i]={e.margins[i].top,e.margins[i].bottom,e.margins[i].left,e.margins[i].right};
  return c;
 }();
 return cut;
}
beamng_d3d12::Foveation m842Foveation(bool gazeAvailable){
 beamng_d3d12::Foveation f{};
 f.enabled=enabled("BEAMNG_VRS_ENABLE_FEATURES");
 char mode[16]{};
 f.gaze=gazeAvailable && enabled("BEAMNG_EYE_SAMPLE") &&
   (!beamng_config::read("BEAMNG_VRS_FOVEATION_MODE",mode,sizeof(mode)) || !strcmp(mode,"eye"));
 f.center=m842Size("BEAMNG_VRS_CENTER_RADIUS",.25f);
 f.middle=std::max(f.center,m842Size("BEAMNG_VRS_MID_RADIUS",.55f));
 f.middleRate=m842Rate("BEAMNG_VRS_MID_RATE",beamng_ffr::rate(2,2));
 f.outerRate=m842Rate("BEAMNG_VRS_OUTER_RATE",beamng_ffr::rate(4,4));
 char shape[16]{};
 if(beamng_config::read("BEAMNG_VRS_SHAPE",shape,sizeof(shape)))
  f.shape=!_stricmp(shape,"square")?beamng_ffr::Shape::Square:!_stricmp(shape,"ellipse")?beamng_ffr::Shape::Ellipse:beamng_ffr::Shape::Circle;
 char grace[16]{};
 if(beamng_config::read("BEAMNG_VRS_GAZE_GRACE_MS",grace,sizeof(grace))){
  char* end=nullptr;const unsigned long ms=strtoul(grace,&end,10);
  if(end!=grace && !*end && ms<=1000)f.graceMs=uint32_t(ms);
 }
 return f;
}
// M7.2b diagnostic gaze action. Failures never block BeamNG's original calls.
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeCreateSession(XrInstance inst,const XrSessionCreateInfo* ci,XrSession* session){
 Dispatch d{}; {std::lock_guard<std::mutex> g(stateMutex);auto it=instances.find(inst);if(it==instances.end())return XR_ERROR_HANDLE_INVALID;d=it->second;}
 if(!d.createSession)return XR_ERROR_FUNCTION_UNSUPPORTED;
 XrResult r=d.createSession(inst,ci,session);
 if(XR_SUCCEEDED(r) && session && m818Enabled()){
  // Invalidate on session creation, BEFORE any eye Vulkan work can start.
  m818Sessions[*session]=M818SessionGeometry{};
  m819InvalidateShared();
  m818Sessions[*session].invalidated=true;
 }
 logResult("M7.2b xrCreateSession",r);
 if(XR_SUCCEEDED(r) && session){
  GazeSession gs{};gs.instance=inst;
  bool vulkan=false,d3d12=false;
  if(ci)for(auto* next=reinterpret_cast<const XrBaseInStructure*>(ci->next);next;next=next->next){
   if(next->type==XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR)vulkan=true;
   if(next->type==XR_TYPE_GRAPHICS_BINDING_D3D12_KHR){
    d3d12=true;const auto* b=reinterpret_cast<const D3D12Binding*>(next);
    char msg[200]{};sprintf_s(msg,sizeof(msg),"M8.40 graphics=D3D12 device=%p queue=%p",b->device,b->queue);logLine(msg);
    // M8.42 foveation, M8.44 FOV crop and M8.43 lens mask/outline when enabled; M8.41 report in diagnostics runs.
    auto fx=m843Effects();
    if(tripleConfigured().enabled)fx.crop=false; // M8.54 below replaces the crop.
    if(fx.crop){
     fx.crop=false;fx.fovCrop=true;
     {std::lock_guard<std::mutex> g(stateMutex);m844Session=*session;m844Margins={fx.margins[0],fx.margins[1]};}
     m844Active=true;
     char m[240]{};sprintf_s(m,sizeof(m),"M8.44 FOV crop active: kept width %.0f%%/%.0f%% height %.0f%% of each eye",
       100*(1-fx.margins[0].left-fx.margins[0].right),100*(1-fx.margins[1].left-fx.margins[1].right),100*(1-fx.margins[0].top-fx.margins[0].bottom));
     logLine(m);
    }else m844Active=false;
    // M8.55 quad views ([VR] Mode=quad or quad-black) replace VRS, the crop and the lens effects.
    auto t=tripleConfigured();
    if(t.enabled){
     const bool wanted=t.gaze,tracked=ci&&headsetTracksEyes(d,inst,ci->systemId);
     t=beamng_triple::forHeadset(t,tracked);
     logLine(t.gaze?"M8.61 eye tracking found: the focus view follows the eyes":
             wanted?"M8.61 no eye tracking on this headset: fixed focus view":"M8.61 FollowGaze=false: fixed focus view");
     // WideResolution: the runtime's own per-eye size (not the narrowed one this layer reports).
     {uint32_t n=0;std::array<XrViewConfigurationView,2> rv{};for(auto& v:rv)v.type=XR_TYPE_VIEW_CONFIGURATION_VIEW;
      uint32_t fw=0,fh=0;
      if(d.enumerateViews&&ci&&XR_SUCCEEDED(d.enumerateViews(inst,ci->systemId,XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,2,&n,rv.data()))&&n>=1){
       fw=rv[0].recommendedImageRectWidth;fh=rv[0].recommendedImageRectHeight;}
      const bool fixed=t.middleWidth&&t.middleHeight;
      // M8.58: with [Scissor] the wide views only cover the kept part, at the same detail.
      double keepW=1,keepH=1;beamng_triple::wideKeep(tripleCut().data(),keepW,keepH);
      const bool moved=beamng_triple::resolveWideSize(t,fw,fh,keepW,keepH);
      if(keepW<1||keepH<1){const auto& c=tripleCut();char k[300]{};sprintf_s(k,sizeof(k),
        "M8.58 quad views scissor: eyes keep %.0f%%/%.0f%% x %.0f%%/%.0f%%, wide views %.0f%% x %.0f%% of their uncut size",
        100*(1-c[0].left-c[0].right),100*(1-c[1].left-c[1].right),100*(1-c[0].top-c[0].bottom),100*(1-c[1].top-c[1].bottom),100*keepW,100*keepH);logLine(k);}
      char m[260]{};sprintf_s(m,sizeof(m),"M8.55 wide views %ux%u (%s of the headset's %ux%u per eye)%s",t.middleWidth,t.middleHeight,
        fixed?"fixed WideWidth/WideHeight, instead":(std::to_string(int(std::lround(t.wideScale*100)))+"%").c_str(),fw,fh,
        moved?", widened so no focus-view target has the same size":"");
      logLine(m);}
     m844Active=false;
     {std::lock_guard<std::mutex> g(stateMutex);m844Session=XR_NULL_HANDLE;}
     beamng_d3d12::Effects tfx{};
     // Set in triple-black too, so the hooks (and the M8.47 GPU line) stay on; no target has that size then.
     tfx.middleWidth=t.middleWidth;tfx.middleHeight=t.middleHeight;
     beamng_d3d12::attach(b->device,b->queue,logLine,m817Verbose(),beamng_d3d12::Foveation{},tfx);
     if(beamng_triple_d3d12::init(b->device,b->queue,logLine)){
      {std::lock_guard<std::mutex> g(stateMutex);tripleSettings=t;silentTracker={};followWidth=t.sharpWidth;followHeight=t.sharpHeight;tripleSession=*session;tripleGaze=beamng_triple::GazeFilter{};tripleFovResolved=false;
       tripleFullValid=false;tripleOutFailed=false;}
      {std::lock_guard<std::mutex> g(syncMutex);openScriptLink();tracker.reset();marksAtLocate=0;syncStats=SyncStats{};
       halfRate=beamng_sync::HalfRateControl{};
       char v[16]{};const DWORD n=beamng_config::read("BEAMNG_VRS_TRIPLE_HALF_RATE",v,sizeof(v));
       halfRate.mode=n&&!strcmp(v,"on")?beamng_sync::HalfRate::on:n&&!strcmp(v,"auto")?beamng_sync::HalfRate::automatic:beamng_sync::HalfRate::off;}
      tripleActive=true;
      double hx=1,hy=1;beamng_triple::middleHalf(t,hx,hy);
      char m[300]{};sprintf_s(m,sizeof(m),"M8.55 quad views active: focus %.0f%%x%.0f%% gaze=%d shape=%s wide=%s",
        100*t.sharpWidth,100*t.sharpHeight,int(t.gaze),t.roundShape?"circle":"rectangle",
        t.middle?"on":"off (black)");
      logLine(m);
      if(t.middle && t.middleFov>0){sprintf_s(m,sizeof(m),"M8.55 wide views %ux%u fov %.0f deg horizontal (half-extent tan %.2f x %.2f)",
        t.middleWidth,t.middleHeight,t.middleFov,hx,hy);logLine(m);}
     }else logLine("M8.55 quad views WARNING: compositor unavailable; the game's narrow eyes are shown as they are");
    }else beamng_d3d12::attach(b->device,b->queue,logLine,m817Verbose(),m842Foveation(d.gazeExtension),fx);
   }
  }
  if(vulkan)logLine("M8.40 graphics=Vulkan");
  else if(!d3d12)logLine("M8.40 graphics=other (only gaze and eye resolution are available)");
  // Frame timing is graphics-API neutral; D3D12 still needs in-headset validation.
  if(enabled("BEAMNG_VRS_TURBO_MODE")){
   if((vulkan||d3d12) && d.waitFrame && d.beginFrame && d.endFrame && d.beginSession && d.endSession && d.destroySession && d.destroySwapchain){
    try {gs.turbo=std::make_shared<beamng_turbo::Scheduler>(*session,d.waitFrame,d.beginFrame,d.endFrame,true);}
    catch(...) {logLine("M8.31 TURBO WARNING: scheduler allocation failed; retaining normal timing");}
   }else logLine("M8.31 TURBO unavailable: requires Vulkan or D3D12 session and complete frame/lifecycle callbacks");
  }
  if(d.gazeExtension && enabled("BEAMNG_EYE_SAMPLE") && d.createReferenceSpace){
   XrReferenceSpaceCreateInfo si{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
   si.referenceSpaceType=XR_REFERENCE_SPACE_TYPE_LOCAL;si.poseInReferenceSpace.orientation.w=1.f;
   logResult("M7.2b local space",d.createReferenceSpace(*session,&si,&gs.localSpace));
  }
  {std::lock_guard<std::mutex> g(stateMutex);sessions[*session]=gs;}
 }
 return r;
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeAttachSessionActionSets(XrSession session,const XrSessionActionSetsAttachInfo* info){
 Dispatch d{};GazeSession gs{};
 {std::lock_guard<std::mutex> g(stateMutex);auto it=sessions.find(session);if(it!=sessions.end()){gs=it->second;d=instances[it->second.instance];}
 else if(!instances.empty())d=instances.begin()->second;}
 if(!d.attachSets)return XR_ERROR_FUNCTION_UNSUPPORTED;
 char msg[160]{};sprintf_s(msg,sizeof(msg),"M7.2b xrAttachSessionActionSets appCount=%u",info?info->countActionSets:0);logLine(msg);
 bool add=false;
 if(info && gs.localSpace!=XR_NULL_HANDLE && d.createActionSet && d.createAction && d.stringToPath && d.suggestBindings){
  XrActionSetCreateInfo asci{XR_TYPE_ACTION_SET_CREATE_INFO};
  strcpy_s(asci.actionSetName,"beamng_eye_probe");
  strcpy_s(asci.localizedActionSetName,"BeamNG Eye Probe");
  asci.priority=0;
  XrResult r=d.createActionSet(gs.instance,&asci,&gs.set);
  logResult("M7.2b xrCreateActionSet",r);
  if(XR_SUCCEEDED(r)){
   XrActionCreateInfo aci{XR_TYPE_ACTION_CREATE_INFO};
   aci.actionType=XR_ACTION_TYPE_POSE_INPUT;
   strcpy_s(aci.actionName,"eye_gaze");
   strcpy_s(aci.localizedActionName,"Eye Gaze");
   r=d.createAction(gs.set,&aci,&gs.action);
   logResult("M7.2b xrCreateAction",r);
   if(XR_SUCCEEDED(r)){
    XrPath profile=XR_NULL_PATH,path=XR_NULL_PATH;
    XrResult rp=d.stringToPath(gs.instance,"/interaction_profiles/ext/eye_gaze_interaction",&profile);
    XrResult rb=d.stringToPath(gs.instance,"/user/eyes_ext/input/gaze_ext/pose",&path);
    logResult("M7.2b profile path",rp);logResult("M7.2b gaze path",rb);
    if(XR_SUCCEEDED(rp)&&XR_SUCCEEDED(rb)){
     XrActionSuggestedBinding binding{gs.action,path};
     XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
     sb.interactionProfile=profile;sb.countSuggestedBindings=1;sb.suggestedBindings=&binding;
     r=d.suggestBindings(gs.instance,&sb);
     logResult("M7.2b suggest gaze binding",r);
     add=XR_SUCCEEDED(r);
    }
   }
  }
 }
 std::vector<XrActionSet> sets;
 XrSessionActionSetsAttachInfo modified{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
 const XrSessionActionSetsAttachInfo* forwarded=info;
 if(add){
  sets.assign(info->actionSets,info->actionSets+info->countActionSets);
  sets.push_back(gs.set);
  modified=*info;modified.countActionSets=(uint32_t)sets.size();modified.actionSets=sets.data();
  forwarded=&modified;
 }
 XrResult result=d.attachSets(session,forwarded);
 logResult("M7.2b attach",result);
 if(XR_SUCCEEDED(result) && add && d.createActionSpace){
  XrActionSpaceCreateInfo space{XR_TYPE_ACTION_SPACE_CREATE_INFO};
  space.action=gs.action;space.poseInActionSpace.orientation.w=1.f;
  XrResult r=d.createActionSpace(session,&space,&gs.gazeSpace);
  logResult("M7.2b xrCreateActionSpace",r);
  gs.ready=XR_SUCCEEDED(r);
 }
 if(XR_FAILED(result) && add){
  logLine("M7.2b augmented attach failed; retrying original app attach");
  result=d.attachSets(session,info);
  logResult("M7.2b original attach retry",result);
  gs.ready=false;
 }
 {std::lock_guard<std::mutex> g(stateMutex);auto it=sessions.find(session);if(it!=sessions.end())it->second=gs;}
 return result;
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeSyncActions(XrSession session,const XrActionsSyncInfo* info){
 Dispatch d{};GazeSession gs{};
 {std::lock_guard<std::mutex> g(stateMutex);auto it=sessions.find(session);if(it!=sessions.end()){gs=it->second;d=instances[it->second.instance];}
 else if(!instances.empty())d=instances.begin()->second;}
 if(!d.syncActions)return XR_ERROR_FUNCTION_UNSUPPORTED;
 std::vector<XrActiveActionSet> active;
 XrActionsSyncInfo modified{XR_TYPE_ACTIONS_SYNC_INFO};
 const XrActionsSyncInfo* forwarded=info;
 if(info && gs.ready){
  active.assign(info->activeActionSets,info->activeActionSets+info->countActiveActionSets);
  active.push_back({gs.set,XR_NULL_PATH});
  modified=*info;modified.countActiveActionSets=(uint32_t)active.size();modified.activeActionSets=active.data();
  forwarded=&modified;
 }
 XrResult r=d.syncActions(session,forwarded);
 if(gs.ready && XR_SUCCEEDED(r) && d.getActionStatePose && d.locateSpace && gs.displayTime){
  XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};gi.action=gs.action;
  XrActionStatePose pose{XR_TYPE_ACTION_STATE_POSE};
  XrResult pr=d.getActionStatePose(session,&gi,&pose);
  XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
  XrResult lr=XR_ERROR_RUNTIME_FAILURE;
  if(XR_SUCCEEDED(pr)&&pose.isActive)lr=d.locateSpace(gs.gazeSpace,gs.localSpace,gs.displayTime,&loc);
  if(XR_SUCCEEDED(lr) && (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
   {publishGaze(loc,gs.displayTime); gs.lastGaze=loc.pose; gs.lastGazeTime=gs.displayTime;}
  if((++gs.samples%90)==1){
   char line[320]{};
   sprintf_s(line,sizeof(line),"M7.2b gaze state=%d active=%u locate=%d flags=0x%llX quat=(%.4f,%.4f,%.4f,%.4f)",
    (int)pr,(unsigned)pose.isActive,(int)lr,(unsigned long long)loc.locationFlags,
    loc.pose.orientation.x,loc.pose.orientation.y,loc.pose.orientation.z,loc.pose.orientation.w);
   logLine(line);
  }
  {std::lock_guard<std::mutex> g(stateMutex);auto it=sessions.find(session);if(it!=sessions.end()){it->second.samples=gs.samples;it->second.lastGaze=gs.lastGaze;it->second.lastGazeTime=gs.lastGazeTime;}}
 }
 return r;
}
// App-facing timing (real or extrapolated) is also the time used for gaze/view
// location. Raw worker results never independently refresh projected-gaze IPC.
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeWaitFrame(XrSession session,const XrFrameWaitInfo* info,XrFrameState* state){
 Dispatch d{};
 {std::lock_guard<std::mutex> g(stateMutex);auto it=sessions.find(session);if(it!=sessions.end())d=instances[it->second.instance];
 else if(!instances.empty())d=instances.begin()->second;}
 if(!d.waitFrame)return XR_ERROR_FUNCTION_UNSUPPORTED;
 const auto c=frameContext(session);
 LARGE_INTEGER waitStart{},waitEnd{},freq{};QueryPerformanceCounter(&waitStart);
 XrResult r=c.turbo?c.turbo->wait(info,state):d.waitFrame(session,info,state);
 QueryPerformanceCounter(&waitEnd);QueryPerformanceFrequency(&freq);
 if(XR_SUCCEEDED(r)&&tripleActive){poseTraceWaits.fetch_add(1,std::memory_order_relaxed);if(state)poseTrace("waitFrame",state->predictedDisplayTime,nullptr);}
 // M8.52: how long the runtime held the game here, for the M8.47 frame-pacing verdict.
 if(XR_SUCCEEDED(r))beamng_d3d12::frameWaited(double(waitEnd.QuadPart-waitStart.QuadPart)*1000.0/double(freq.QuadPart),
   state&&state->predictedDisplayPeriod>0?double(state->predictedDisplayPeriod)/1e6:0.0);
 if(XR_SUCCEEDED(r)&&state){
  if(state->predictedDisplayPeriod>0)displayPeriodMs=double(state->predictedDisplayPeriod)/1e6;
  std::lock_guard<std::mutex> g(stateMutex);auto it=sessions.find(session);
  if(it!=sessions.end())it->second.displayTime=state->predictedDisplayTime;
 }
 static unsigned calls=0,drawDistancePolls=0;
 if(++drawDistancePolls%45==0)m851LiveDrawDistance();
 if(m817Verbose() && (++calls%300)==1){char msg[160]{};sprintf_s(msg,sizeof(msg),"M7.2b xrWaitFrame result=%d predictedDisplayTime=%lld",(int)r,(long long)(state?state->predictedDisplayTime:0));logLine(msg);}
 return r;
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeCreateReferenceSpace(XrSession session,const XrReferenceSpaceCreateInfo* info,XrSpace* space){
 PFN_xrCreateReferenceSpace fn{};
 {std::lock_guard<std::mutex> g(stateMutex);auto it=sessions.find(session);if(it!=sessions.end())fn=instances[it->second.instance].createReferenceSpace;
 else if(!instances.empty())fn=instances.begin()->second.createReferenceSpace;}
 if(!fn)return XR_ERROR_FUNCTION_UNSUPPORTED;
 XrResult r=fn(session,info,space);
 if(XR_SUCCEEDED(r)&&info&&space&&info->referenceSpaceType==XR_REFERENCE_SPACE_TYPE_VIEW){std::lock_guard<std::mutex> g(headMutex);viewSpaces.insert(uint64_t(*space));}
 char msg[128]{};sprintf_s(msg,sizeof(msg),"M7.2b xrCreateReferenceSpace type=%d result=%d",info?(int)info->referenceSpaceType:-1,(int)r);logLine(msg);
 return r;
}


// M7.3b: project gaze into each eye's actual OpenXR FOV. Diagnostic only.
struct V3 {float x,y,z;};
V3 rotateQ(const XrQuaternionf& q,V3 v){
 V3 u{q.x,q.y,q.z};
 V3 t{2.f*(u.y*v.z-u.z*v.y),2.f*(u.z*v.x-u.x*v.z),2.f*(u.x*v.y-u.y*v.x)};
 return {v.x+q.w*t.x+u.y*t.z-u.z*t.y,v.y+q.w*t.y+u.z*t.x-u.x*t.z,v.z+q.w*t.z+u.x*t.y-u.y*t.x};
}
// M8.44: the recommended size shrinks with the kept fraction of each eye.
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeEnumerateViewConfigurationViews(XrInstance instance,XrSystemId system,
  XrViewConfigurationType type,uint32_t capacity,uint32_t* count,XrViewConfigurationView* views){
 Dispatch d{};std::array<beamng_scissor::Margins,2> margins{};
 {std::lock_guard<std::mutex> g(stateMutex);auto it=instances.find(instance);if(it!=instances.end())d=it->second;margins=m844Margins;}
 if(!d.enumerateViews)return XR_ERROR_FUNCTION_UNSUPPORTED;
 const XrResult r=d.enumerateViews(instance,system,type,capacity,count,views);
 // M8.54: the eyes render only the sharp window; the output keeps the runtime's size.
 if(XR_SUCCEEDED(r)&&views&&count&&*count>=2&&capacity>=2&&type==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO&&tripleConfigured().enabled){
  const auto t=beamng_triple::forHeadset(tripleConfigured(),headsetTracksEyes(d,instance,system));
  {std::lock_guard<std::mutex> g(stateMutex);
   // M8.58: the composed eye covers only what [Scissor] keeps.
   const auto& cut=tripleCut();
   for(int i=0;i<2;++i){tripleFullWidth[i]=beamng_triple::scaledSize(views[i].recommendedImageRectWidth,1.0-cut[i].left-cut[i].right);
    tripleFullHeight[i]=beamng_triple::scaledSize(views[i].recommendedImageRectHeight,1.0-cut[i].top-cut[i].bottom);}}
  for(int i=0;i<2;++i){
   views[i].recommendedImageRectWidth=beamng_triple::scaledSize(views[i].recommendedImageRectWidth,t.sharpWidth);
   views[i].recommendedImageRectHeight=beamng_triple::scaledSize(views[i].recommendedImageRectHeight,t.sharpHeight);
  }
  char msg[220]{};sprintf_s(msg,sizeof(msg),"M8.55 quad views: focus views render %ux%u of %ux%u",
    views[0].recommendedImageRectWidth,views[0].recommendedImageRectHeight,tripleFullWidth[0],tripleFullHeight[0]);
  logLine(msg);
  return r;
 }
 if(XR_SUCCEEDED(r)&&m844Active&&views&&count&&*count>=2&&capacity>=2&&type==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO){
  for(int i=0;i<2;++i){
   auto& v=views[i];const auto& m=margins[i];
   v.recommendedImageRectWidth=std::max<uint32_t>(16,uint32_t(std::lround(v.recommendedImageRectWidth*(1.0-m.left-m.right))));
   v.recommendedImageRectHeight=std::max<uint32_t>(16,uint32_t(std::lround(v.recommendedImageRectHeight*(1.0-m.top-m.bottom))));
  }
  char msg[200]{};sprintf_s(msg,sizeof(msg),"M8.44 FOV crop recommended size L=%ux%u R=%ux%u",
    views[0].recommendedImageRectWidth,views[0].recommendedImageRectHeight,views[1].recommendedImageRectWidth,views[1].recommendedImageRectHeight);
  logLine(msg);
 }
 return r;
}
// M8.55: the launcher names a file (BEAMNG_VRS_TRIPLE_FOV_FILE) in the game's settings folder;
// its Lua mod waits for "fov=N width=W height=H" there before creating the wide views.
void tripleWriteFov(double fov,uint32_t width,uint32_t height){
 std::wstring p(32768,L'\0');const DWORD n=GetEnvironmentVariableW(L"BEAMNG_VRS_TRIPLE_FOV_FILE",p.data(),DWORD(p.size()));
 if(!n||n>=p.size()){logLine("M8.55 quad views WARNING: no wide-view FOV file named by the launcher");return;}
 p.resize(n);
 const std::wstring temp=p+L".tmp";
 uint32_t port,key;{std::lock_guard<std::mutex> g(syncMutex);port=scriptLink.port;key=scriptLink.key;}
 char text[160]{};const int len=sprintf_s(text,sizeof(text),"fov=%.3f\nwidth=%u\nheight=%u\nport=%u\nkey=%u\n",fov,width,height,port,key);
 const HANDLE file=CreateFileW(temp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
 DWORD written=0;
 const bool ok=file!=INVALID_HANDLE_VALUE && WriteFile(file,text,DWORD(len),&written,nullptr) && written==DWORD(len);
 if(file!=INVALID_HANDLE_VALUE)CloseHandle(file);
 if(!ok || !MoveFileExW(temp.c_str(),p.c_str(),MOVEFILE_REPLACE_EXISTING))
  logLine("M8.55 quad views WARNING: wide-view FOV file not written");
}
// Image rows and columns are linear in the tangent of the view angle.
void m844CropFov(XrFovf& fov,const beamng_scissor::Margins& m){
 const double l=tan(fov.angleLeft),r=tan(fov.angleRight),u=tan(fov.angleUp),dn=tan(fov.angleDown);
 fov.angleLeft=float(atan(l+m.left*(r-l)));fov.angleRight=float(atan(r-m.right*(r-l)));
 fov.angleUp=float(atan(u-m.top*(u-dn)));fov.angleDown=float(atan(dn+m.bottom*(u-dn)));
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeLocateViews(XrSession session,const XrViewLocateInfo* info,XrViewState* state,uint32_t capacity,uint32_t* count,XrView* views){
 Dispatch d{};GazeSession gs{};bool crop=false;std::array<beamng_scissor::Margins,2> margins{};
 {std::lock_guard<std::mutex> g(stateMutex);auto it=sessions.find(session);if(it!=sessions.end()){gs=it->second;d=instances[it->second.instance];}else if(!instances.empty())d=instances.begin()->second;
  crop=m844Active&&session==m844Session;margins=m844Margins;}
 if(!d.locateViews)return XR_ERROR_FUNCTION_UNSUPPORTED;
 XrResult r=d.locateViews(session,info,state,capacity,count,views);
 if(XR_SUCCEEDED(r)&&info&&views&&count&&*count>=1&&capacity>=1&&poseTraceOn())poseTrace("locateViews L",info->displayTime,&views[0].pose,(void*)info->space);
 if(tripleActive&&testSwayDegrees()>0&&XR_SUCCEEDED(r)&&info&&views&&count)for(uint32_t i=0;i<*count&&i<capacity;++i)testSway(views[i].pose,info->displayTime);
 if(tripleActive&&testCant()>0&&XR_SUCCEEDED(r)&&views&&count&&*count>=2&&capacity>=2)for(int i=0;i<2;++i){
  const double a=(i?-1:1)*testCant()*3.14159265358979323846/360;
  views[i].pose.orientation=qMul(views[i].pose.orientation,XrQuaternionf{0,float(std::sin(a)),0,float(std::cos(a))});}
 // Everything below, the gaze projection included, then sees the kept views.
 if(crop&&XR_SUCCEEDED(r)&&info&&info->viewConfigurationType==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO&&views&&count&&*count>=2&&capacity>=2){
  for(int i=0;i<2;++i)m844CropFov(views[i].fov,margins[i]);
  static std::atomic<bool> logged{false};
  if(!logged.exchange(true)){char msg[240]{};sprintf_s(msg,sizeof(msg),"M8.44 FOV crop L=(%.3f,%.3f,%.3f,%.3f) rad",
    views[0].fov.angleLeft,views[0].fov.angleRight,views[0].fov.angleUp,views[0].fov.angleDown);logLine(msg);}
 }
 // M8.54 triple view: keep the full field of view for the composition and hand the
 // game a window of it around the gaze (or straight ahead). The gaze projection below
 // then reports positions inside the window, as it does for the M8.44 crop.
 bool triple=false;beamng_triple::Settings tset{};
 if(tripleActive){std::lock_guard<std::mutex> g(stateMutex);triple=session==tripleSession;tset=tripleSettings;}
 if(triple&&XR_SUCCEEDED(r)&&info&&info->viewConfigurationType==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO&&views&&count&&*count>=2&&capacity>=2){
  // M8.57: the eyes follow the head pose the Lua camera (and so the wide views) used:
  // the last one located for the previous display time (the camera runs during the
  // previous frame), or failing that the first one for this display time.
  if(tset.middle&&d.locateSpace){
   HeadSample first{},prev{},last{};{std::lock_guard<std::mutex> g(headMutex);first=firstHead;prev=prevHead;last=lastHead;}
   // prev is for the frame before only when this display time is the newest one seen.
   // M8.59: the pose the script reported, when it does; the display-time rule otherwise.
   HeadSample told{};
   {std::lock_guard<std::mutex> g(syncMutex);beamng_sync::Sample s{};
    drainScript();
    const uint64_t marks=tracker.marks(),fresh=marks-marksAtLocate;marksAtLocate=marks;
    ++syncStats.frames;++(fresh==0?syncStats.none:fresh==1?syncStats.one:syncStats.more);
    if(tracker.head(s)&&s.base==uint64_t(info->space)&&std::llabs(info->displayTime-s.time)<200000000)
     told={XrSpace(s.space),XrSpace(s.base),s.time,{{float(s.q.x),float(s.q.y),float(s.q.z),float(s.q.w)},{float(s.p[0]),float(s.p[1]),float(s.p[2])}},true};}
   if(told.valid){ // How far off the display-time rule would have been.
    const HeadSample& old=(last.valid&&last.time==info->displayTime&&prev.valid&&prev.time<info->displayTime&&prev.base==info->space)?prev:first;
    const auto& a=old.pose.orientation;const auto& b=told.pose.orientation;
    const double off=beamng_sync::angleDeg({a.x,a.y,a.z,a.w},{b.x,b.y,b.z,b.w});
    std::lock_guard<std::mutex> g(syncMutex);syncStats.oldSum+=off;syncStats.oldMax=std::max(syncStats.oldMax,off);
   }
   const HeadSample& h=told.valid?told:(last.valid&&last.time==info->displayTime&&prev.valid&&prev.time<info->displayTime&&prev.base==info->space)?prev:first;
   XrSpaceLocation now{XR_TYPE_SPACE_LOCATION};
   if(h.valid&&h.base==info->space&&(h.time==info->displayTime||&h==&prev||&h==&told)&&
      XR_SUCCEEDED(d.locateSpace(h.space,info->space,info->displayTime,&now))&&
      (now.locationFlags&XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)&&(now.locationFlags&XR_SPACE_LOCATION_POSITION_VALID_BIT)){
    testSway(now.pose,info->displayTime);
    const auto q=qMul(h.pose.orientation,qConj(now.pose.orientation));
    const double angle=2.0*std::acos(std::min(1.0,std::fabs(double(q.w))))*180.0/3.14159265358979;
    for(int i=0;i<2;++i)views[i].pose=moveWithHead(views[i].pose,now.pose,h.pose);
    static double maxAngle=0;static double sumAngle=0;static uint64_t fromPrev=0;
    maxAngle=std::max(maxAngle,angle);sumAngle+=angle;if(&h==&prev)++fromPrev;
    const uint64_t n=headAligned.fetch_add(1)+1;
    if(n==1||n%5400==0){char msg[220]{};sprintf_s(msg,sizeof(msg),"M8.57 eyes follow the camera's head pose: %llu frames (%llu from the previous frame's pose), mean %.2f deg, max %.2f deg moved back",
      (unsigned long long)n,(unsigned long long)fromPrev,sumAngle/double(n%5400==0?5400:1),maxAngle);logLine(msg);if(n%5400==0){maxAngle=0;sumAngle=0;fromPrev=0;}}
   }
  }
  {std::lock_guard<std::mutex> g(syncMutex);
   auto& served=servedPoses[++servedSerial%servedPoses.size()];
   served.serial=servedSerial;for(int i=0;i<2;++i)served.orientation[i]=views[i].pose.orientation;
   beamng_d3d12::setPoseSerial(servedSerial);}
  // M8.58: [Scissor] cuts the composed eye's edges; the focus window stays inside the rest.
  const auto& cut=tripleCut();
  std::array<XrFovf,2> full{angles(beamng_triple::cutTangents(tangents(views[0].fov),cut[0])),
                            angles(beamng_triple::cutTangents(tangents(views[1].fov),cut[1]))};
  double gx[2]{},gy[2]{};uint32_t valid=0;
  if(tset.gaze&&!testNoGaze()&&gs.ready&&gs.gazeSpace&&d.locateSpace&&state&&(state->viewStateFlags&XR_VIEW_STATE_ORIENTATION_VALID_BIT)){
   XrSpaceLocation gaze{XR_TYPE_SPACE_LOCATION};
   if(XR_SUCCEEDED(d.locateSpace(gs.gazeSpace,info->space,info->displayTime,&gaze))&&(gaze.locationFlags&XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)){
    const V3 forward=rotateQ(gaze.pose.orientation,{0.f,0.f,-1.f});
    for(int i=0;i<2;++i){
     const auto q=views[i].pose.orientation;
     const V3 ray=rotateQ(XrQuaternionf{-q.x,-q.y,-q.z,q.w},forward);
     if(ray.z>=-0.0001f)continue;
     gx[i]=ray.x/-ray.z;gy[i]=ray.y/-ray.z;
     if(std::isfinite(gx[i])&&std::isfinite(gy[i]))valid|=1u<<i;
    }
   }
  }
  double cx[2]{},cy[2]{};
  {const auto& a=views[0].pose.orientation;const auto& b=views[1].pose.orientation;
   const beamng_triple::Quat eyes[2]{{a.x,a.y,a.z,a.w},{b.x,b.y,b.z,b.w}};beamng_triple::straightAhead(eyes,cx,cy);}
  double autoFov=0;int widened=0;
  {std::lock_guard<std::mutex> g(stateMutex);
   tripleFull=full;tripleFullValid=true;
   // WideFov=auto: sized once so each eye's wide view, facing that eye's way, covers its
   // full field of view; one value for both. Rounded as written for the Lua side.
   if(!tripleFovResolved && tset.middle){
    double fov=tset.middleFov; // WideFov set in the INI: written as is
    if(fov<=0)for(int i=0;i<2;++i){
     const beamng_triple::Tangents t2[2]{tangents(full[i]),tangents(full[i])};
     const auto& o=views[i].pose.orientation;const beamng_triple::Quat q[2]{{o.x,o.y,o.z,o.w},{o.x,o.y,o.z,o.w}};
     fov=std::max(fov,beamng_triple::autoMiddleFov(t2,q,q[0],tset.middleWidth,tset.middleHeight+uint32_t(i)*2));
    }
    autoFov=std::round(fov*1000)/1000;
    tripleSettings.middleFov=autoFov;tripleFovResolved=true;
   }
   if(tset.gaze){tripleGaze.update(gx,gy,valid,tset.deadZone,GetTickCount64());
    if(tripleGaze.seeded)for(int i=0;i<2;++i){cx[i]=tripleGaze.cx[i];cy[i]=tripleGaze.cy[i];}
    const bool wide=silentTracker.widen((valid&3u)==3u,GetTickCount64());
    const double w=wide?beamng_triple::fixedShare(tset.fixedWidth,followWidth):followWidth,
                 h=wide?beamng_triple::fixedShare(tset.fixedHeight,followHeight):followHeight;
    if(w!=tset.sharpWidth||h!=tset.sharpHeight){widened=wide?1:2;
     tripleSettings.sharpWidth=tset.sharpWidth=w;tripleSettings.sharpHeight=tset.sharpHeight=h;}}
  }
  if(widened)logLine(widened==1?"M8.61 WARNING: the headset reports eye tracking but sends no gaze; the focus view is widened and stays centred. Turn eye tracking on, or set [QuadViews] FollowGaze=false for a sharper fixed view":
                                "M8.61 gaze found: the focus view is small again and follows the eyes");
  if(autoFov>0){
   tripleWriteFov(autoFov,tset.middleWidth,tset.middleHeight);
   char msg[200]{};sprintf_s(msg,sizeof(msg),"M8.55 wide views FOV %s: %.1f deg horizontal for %ux%u",tset.middleFov>0?"from the INI":"auto",autoFov,tset.middleWidth,tset.middleHeight);logLine(msg);
  }
  for(int i=0;i<2;++i)views[i].fov=angles(beamng_triple::window(tangents(full[i]),
    beamng_triple::keptShare(tset.sharpWidth,1.0-cut[i].left-cut[i].right),
    beamng_triple::keptShare(tset.sharpHeight,1.0-cut[i].top-cut[i].bottom),cx[i],cy[i]));
  static std::atomic<bool> logged{false};
  if(!logged.exchange(true)){char msg[240]{};sprintf_s(msg,sizeof(msg),"M8.55 quad views focus L=(%.3f,%.3f,%.3f,%.3f) rad gaze=%d",
    views[0].fov.angleLeft,views[0].fov.angleRight,views[0].fov.angleUp,views[0].fov.angleDown,int(tset.gaze));logLine(msg);}
 }
 if(XR_SUCCEEDED(r)&&info&&views&&count&&*count>=2&&capacity>=2)
   m818Publish(session,d,views);
 // Capacity queries do not invalidate a previous sample. An actual failed
 // projection publishes invalidity promptly, allowing the existing grace.
 if(!info||!views||capacity<2||!gs.ready)return r;
 float u[2]{},v[2]{};
 auto invalid=[&](){publishProjectedGaze(u,v,0,0,info->displayTime);return r;};
 if(XR_FAILED(r)||!count||*count<2||!state)return invalid();
 // The eye view poses must be in the view space supplied by the application, using xrLocateSpace.
 if(!(state->viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))return invalid();
 if(!gs.gazeSpace||!d.locateSpace)return invalid();
 XrSpaceLocation gaze{XR_TYPE_SPACE_LOCATION};
 if(XR_FAILED(d.locateSpace(gs.gazeSpace,info->space,info->displayTime,&gaze)) || !(gaze.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))return invalid();
 const uint64_t poseTick=GetTickCount64();
 uint32_t mask=0;
 V3 forward=rotateQ(gaze.pose.orientation,{0.f,0.f,-1.f});
 for(int i=0;i<2;++i){
  const auto& eye=views[i];auto q=eye.pose.orientation;
  XrQuaternionf inverse{-q.x,-q.y,-q.z,q.w};
  V3 ray=rotateQ(inverse,forward);
  if(ray.z>=-0.0001f)continue;
  float slopeX=ray.x/-ray.z,slopeY=ray.y/-ray.z;
  float left=tanf(eye.fov.angleLeft),right=tanf(eye.fov.angleRight);
  float down=tanf(eye.fov.angleDown),up=tanf(eye.fov.angleUp);
  if(right<=left||up<=down)continue;
  u[i]=(slopeX-left)/(right-left);v[i]=(up-slopeY)/(up-down);
  if(std::isfinite(u[i])&&std::isfinite(v[i]))mask|=(1u<<i);
 }
 publishProjectedGaze(u,v,mask,poseTick,info->displayTime);
 beamng_d3d12::setGaze(u,v,mask);
 if(gazeShared){
  auto* s=gazeShared;InterlockedIncrement(&s->sequence);MemoryBarrier();
  for(int i=0;i<2;++i){s->eyeU[i]=u[i];s->eyeV[i]=v[i];}
  s->eyeValidMask=mask;MemoryBarrier();InterlockedIncrement(&s->sequence);
 }
 static unsigned logs=0;if(m817Verbose() && (++logs%180)==1){char msg[240]{};sprintf_s(msg,sizeof(msg),"M8.27 projected gaze mask=%u L=(%.3f,%.3f) R=(%.3f,%.3f)",mask,u[0],v[0],u[1],v[1]);logLine(msg);}
 return r;
}

extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeGetSystemProperties(XrInstance instance,XrSystemId system,XrSystemProperties* properties){
 Dispatch d{};
 {std::lock_guard<std::mutex> g(stateMutex);auto it=instances.find(instance);if(it==instances.end())return XR_ERROR_HANDLE_INVALID;d=it->second;}
 if(!d.getSystemProperties)return XR_ERROR_FUNCTION_UNSUPPORTED;
 if(!d.gazeExtension || !properties)return d.getSystemProperties(instance,system,properties);
 XrSystemEyeGazeInteractionPropertiesEXT gaze{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
 gaze.next=properties->next;properties->next=&gaze;
 XrResult r=d.getSystemProperties(instance,system,properties);
 properties->next=gaze.next;
 logResult("xrGetSystemProperties",r);
 if(XR_SUCCEEDED(r))logLine(gaze.supportsEyeGazeInteraction ? "System supports eye gaze interaction" : "System reports NO eye gaze interaction support");
 return r;
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeDestroyInstance(XrInstance instance){
 Dispatch d{};std::vector<std::shared_ptr<beamng_turbo::Scheduler>> workers;
 {std::lock_guard<std::mutex> g(stateMutex);auto it=instances.find(instance);if(it==instances.end())return XR_ERROR_HANDLE_INVALID;d=it->second;
  for(const auto& pair:sessions)if(pair.second.instance==instance && pair.second.turbo)workers.push_back(pair.second.turbo);
 }
 for(auto& worker:workers){worker->stop();turboReport(worker);}
 const auto result=d.destroy?d.destroy(instance):XR_ERROR_FUNCTION_UNSUPPORTED;
 if(XR_SUCCEEDED(result)){
  std::lock_guard<std::mutex> g(stateMutex);instances.erase(instance);
  std::vector<XrSession> owned;
  for(const auto& pair:sessions)if(pair.second.instance==instance)owned.push_back(pair.first);
  for(auto session:owned)eraseSessionState(session);
 }
 return result;
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeGetInstanceProcAddr(XrInstance instance,const char* name,PFN_xrVoidFunction* function){
 if(!name||!function)return XR_ERROR_VALIDATION_FAILURE;
 if(!strcmp(name,"xrGetInstanceProcAddr")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeGetInstanceProcAddr);return XR_SUCCESS;}
 if(!strcmp(name,"xrCreateApiLayerInstance")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeCreateApiLayerInstance);return XR_SUCCESS;}
 if(instance==XR_NULL_HANDLE){
  const auto next=downstreamGetInstanceProcAddr.load();
  if(next)return next(instance,name,function);
  *function=nullptr;return XR_ERROR_FUNCTION_UNSUPPORTED;
 }
 Dispatch d{};
 {std::lock_guard<std::mutex> g(stateMutex);auto it=instances.find(instance);if(it==instances.end())return XR_ERROR_HANDLE_INVALID;d=it->second;}
 if(!strcmp(name,"xrGetSystemProperties")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeGetSystemProperties);return XR_SUCCESS;}
 if(!strcmp(name,"xrCreateSession")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeCreateSession);return XR_SUCCESS;}
 if(!strcmp(name,"xrAttachSessionActionSets")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeAttachSessionActionSets);return XR_SUCCESS;}
 if(!strcmp(name,"xrSyncActions")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeSyncActions);return XR_SUCCESS;}
 if(!strcmp(name,"xrLocateViews")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeLocateViews);return XR_SUCCESS;}
 if(!strcmp(name,"xrLocateSpace")){if(!d.locateSpace)return d.next(instance,name,function);*function=reinterpret_cast<PFN_xrVoidFunction>(probeLocateSpace);return XR_SUCCESS;}
 if(!strcmp(name,"xrEnumerateViewConfigurationViews")){if(!d.enumerateViews)return d.next(instance,name,function);*function=reinterpret_cast<PFN_xrVoidFunction>(probeEnumerateViewConfigurationViews);return XR_SUCCESS;}
 if(!strcmp(name,"xrBeginFrame")){if(!d.beginFrame)return d.next(instance,name,function);*function=reinterpret_cast<PFN_xrVoidFunction>(probeBeginFrame);return XR_SUCCESS;}
 if(!strcmp(name,"xrBeginSession")){if(!d.beginSession)return d.next(instance,name,function);*function=reinterpret_cast<PFN_xrVoidFunction>(probeBeginSession);return XR_SUCCESS;}
 if(!strcmp(name,"xrEndSession")){if(!d.endSession)return d.next(instance,name,function);*function=reinterpret_cast<PFN_xrVoidFunction>(probeEndSession);return XR_SUCCESS;}
 if(!strcmp(name,"xrDestroySession")){if(!d.destroySession)return d.next(instance,name,function);*function=reinterpret_cast<PFN_xrVoidFunction>(probeDestroySession);return XR_SUCCESS;}
 if(!strcmp(name,"xrDestroySwapchain")){if(!d.destroySwapchain)return d.next(instance,name,function);*function=reinterpret_cast<PFN_xrVoidFunction>(probeDestroySwapchain);return XR_SUCCESS;}
 if(!strcmp(name,"xrEndFrame")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeEndFrame);return XR_SUCCESS;}
 if(!strcmp(name,"xrCreateSwapchain")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeCreateSwapchain);return XR_SUCCESS;}
 if(!strcmp(name,"xrEnumerateSwapchainImages")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeEnumerateSwapchainImages);return XR_SUCCESS;}
 if(!strcmp(name,"xrAcquireSwapchainImage")){if(!d.acquireSwapchainImage)return d.next(instance,name,function);*function=reinterpret_cast<PFN_xrVoidFunction>(probeAcquireSwapchainImage);return XR_SUCCESS;}
 if(!strcmp(name,"xrReleaseSwapchainImage")){if(!d.releaseSwapchainImage)return d.next(instance,name,function);*function=reinterpret_cast<PFN_xrVoidFunction>(probeReleaseSwapchainImage);return XR_SUCCESS;}
 if(!strcmp(name,"xrWaitFrame")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeWaitFrame);return XR_SUCCESS;}
 if(!strcmp(name,"xrCreateReferenceSpace")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeCreateReferenceSpace);return XR_SUCCESS;}
 if(!strcmp(name,"xrDestroyInstance")){*function=reinterpret_cast<PFN_xrVoidFunction>(probeDestroyInstance);return XR_SUCCESS;}
 return d.next(instance,name,function);
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL probeCreateApiLayerInstance(const XrInstanceCreateInfo* info,const XrApiLayerCreateInfo* layerInfo,XrInstance* instance){
 if(!info||!layerInfo||!layerInfo->nextInfo||!instance)return XR_ERROR_VALIDATION_FAILURE;
 auto* next=layerInfo->nextInfo;
 downstreamGetInstanceProcAddr.store(next->nextGetInstanceProcAddr);
 XrApiLayerCreateInfo forwarded=*layerInfo;forwarded.nextInfo=next->next;
 bool appGaze=false;
 bool appVisibilityMask=false;
 for(uint32_t i=0;i<info->enabledExtensionCount;++i){
  if(!strcmp(info->enabledExtensionNames[i],XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME))appGaze=true;
  if(!strcmp(info->enabledExtensionNames[i],"XR_KHR_visibility_mask"))appVisibilityMask=true;
 }
 logLine("M7.1 OpenXR probe: xrCreateInstance intercepted");
 logLine(appGaze?"App requested XR_EXT_eye_gaze_interaction":"App did not request XR_EXT_eye_gaze_interaction");
 PFN_xrVoidFunction raw{};
 XrResult lookup=next->nextGetInstanceProcAddr(XR_NULL_HANDLE,"xrEnumerateInstanceExtensionProperties",&raw);
 logResult("Lookup xrEnumerateInstanceExtensionProperties",lookup);
 bool runtimeGaze=false;
 bool runtimeVisibilityMask=false;
 if(XR_SUCCEEDED(lookup)&&raw){
  auto enumerate=reinterpret_cast<PFN_xrEnumerateInstanceExtensionProperties>(raw);
  uint32_t count=0;
  XrResult r=enumerate(nullptr,0,&count,nullptr);
  logResult("Enumerate runtime extension count",r);
  if(XR_SUCCEEDED(r)){
   std::vector<XrExtensionProperties> props(count);
   for(auto& p:props){p.type=XR_TYPE_EXTENSION_PROPERTIES;p.next=nullptr;}
   r=enumerate(nullptr,count,&count,props.data());
   logResult("Enumerate runtime extensions",r);
   if(XR_SUCCEEDED(r))for(const auto& p:props){
    if(!strcmp(p.extensionName,XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME))runtimeGaze=true;
    if(!strcmp(p.extensionName,"XR_KHR_visibility_mask"))runtimeVisibilityMask=true;
   }
  }
 }
 logLine(runtimeGaze?"Runtime advertises XR_EXT_eye_gaze_interaction":"Runtime gaze extension NOT found (or enumeration unavailable)");
 {char msg[200]{};
  sprintf_s(msg,"M8.17 VISIBILITY_MASK runtimeAdvertised=%u appEnabled=%u diagnosticOnly=%u",
   runtimeVisibilityMask?1u:0u,appVisibilityMask?1u:0u,m818Enabled()?0u:1u);
  logLine(msg);
 }
 bool force=enabled("BEAMNG_EYE_FORCE_EXTENSION");
 XrInstanceCreateInfo modified=*info;
 std::vector<const char*> extensionNames;
 bool injected=false;
 if(force && !appGaze && runtimeGaze){
  extensionNames.assign(info->enabledExtensionNames,info->enabledExtensionNames+info->enabledExtensionCount);
  extensionNames.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
  modified.enabledExtensionCount=static_cast<uint32_t>(extensionNames.size());
  modified.enabledExtensionNames=extensionNames.data();
  injected=true;
  logLine("Opt-in: injecting XR_EXT_eye_gaze_interaction into xrCreateInstance");
 }else if(force){logLine("Opt-in requested, but injection skipped (already enabled or unavailable)");}
 // Explicit opt-in permits use even if BeamNG itself did not enable the extension.
 bool injectedMask=false;
 if(m818Enabled() && runtimeVisibilityMask && !appVisibilityMask){
  if(!injected){extensionNames.assign(info->enabledExtensionNames,info->enabledExtensionNames+info->enabledExtensionCount);}
  extensionNames.push_back("XR_KHR_visibility_mask");
  modified.enabledExtensionCount=static_cast<uint32_t>(extensionNames.size());
  modified.enabledExtensionNames=extensionNames.data();
  injected=true;injectedMask=true;
  logLine("M8.18 XR_MASK_EXTENSION_INJECTED");
 }
 XrResult r=next->nextCreateApiLayerInstance(injected?&modified:info,&forwarded,instance);
 logResult("Next xrCreateApiLayerInstance",r);
 if(XR_FAILED(r)&&injected){
  // Another layer below may reject an extension BeamNG did not ask for: fail open.
  logLine("OpenXR WARNING: instance creation failed with injected extensions; retrying with the game's own request");
  injected=false;injectedMask=false;force=false;
  r=next->nextCreateApiLayerInstance(info,&forwarded,instance);
  logResult("Next xrCreateApiLayerInstance retry",r);
 }
 if(XR_FAILED(r))return r;
 m850VrDrawDistance();
 Dispatch d{};d.next=next->nextGetInstanceProcAddr;d.gazeExtension=appGaze||(force && runtimeGaze);d.visibilityMaskEnabled=appVisibilityMask||injectedMask;
 PFN_xrVoidFunction fn{};
 if(XR_SUCCEEDED(d.next(*instance,"xrGetSystemProperties",&fn)))d.getSystemProperties=reinterpret_cast<PFN_xrGetSystemProperties>(fn);
 fn=nullptr;if(XR_SUCCEEDED(d.next(*instance,"xrDestroyInstance",&fn)))d.destroy=reinterpret_cast<PFN_xrDestroyInstance>(fn);
 fn=nullptr;if(XR_SUCCEEDED(d.next(*instance,"xrCreateSession",&fn)))d.createSession=reinterpret_cast<PFN_xrCreateSession>(fn);
 fn=nullptr;if(XR_SUCCEEDED(d.next(*instance,"xrAttachSessionActionSets",&fn)))d.attachSets=reinterpret_cast<PFN_xrAttachSessionActionSets>(fn);
 fn=nullptr;if(XR_SUCCEEDED(d.next(*instance,"xrSyncActions",&fn)))d.syncActions=reinterpret_cast<PFN_xrSyncActions>(fn);
 fn=nullptr;if(XR_SUCCEEDED(d.next(*instance,"xrWaitFrame",&fn)))d.waitFrame=reinterpret_cast<PFN_xrWaitFrame>(fn);
 fn=nullptr;if(XR_SUCCEEDED(d.next(*instance,"xrCreateReferenceSpace",&fn)))d.createReferenceSpace=reinterpret_cast<PFN_xrCreateReferenceSpace>(fn);
#define RESOLVE_XR(member, name, type) fn=nullptr; if(XR_SUCCEEDED(d.next(*instance,name,&fn))) d.member=reinterpret_cast<type>(fn);
 RESOLVE_XR(stringToPath,"xrStringToPath",PFN_xrStringToPath)
 RESOLVE_XR(createActionSet,"xrCreateActionSet",PFN_xrCreateActionSet)
 RESOLVE_XR(createAction,"xrCreateAction",PFN_xrCreateAction)
 RESOLVE_XR(suggestBindings,"xrSuggestInteractionProfileBindings",PFN_xrSuggestInteractionProfileBindings)
 RESOLVE_XR(createActionSpace,"xrCreateActionSpace",PFN_xrCreateActionSpace)
 RESOLVE_XR(getActionStatePose,"xrGetActionStatePose",PFN_xrGetActionStatePose)
 RESOLVE_XR(locateSpace,"xrLocateSpace",PFN_xrLocateSpace)
 RESOLVE_XR(locateViews,"xrLocateViews",PFN_xrLocateViews)
 if(d.visibilityMaskEnabled){ RESOLVE_XR(getVisibilityMask,"xrGetVisibilityMaskKHR",PFN_xrGetVisibilityMaskKHR) }
 RESOLVE_XR(endFrame,"xrEndFrame",PFN_xrEndFrame)
 RESOLVE_XR(beginFrame,"xrBeginFrame",PFN_xrBeginFrame)
 RESOLVE_XR(beginSession,"xrBeginSession",PFN_xrBeginSession)
 RESOLVE_XR(endSession,"xrEndSession",PFN_xrEndSession)
 RESOLVE_XR(destroySession,"xrDestroySession",PFN_xrDestroySession)
 RESOLVE_XR(destroySwapchain,"xrDestroySwapchain",PFN_xrDestroySwapchain)
 RESOLVE_XR(createSwapchain,"xrCreateSwapchain",PFN_xrCreateSwapchain)
 RESOLVE_XR(enumerateSwapchainImages,"xrEnumerateSwapchainImages",PFN_xrEnumerateSwapchainImages)
 RESOLVE_XR(acquireSwapchainImage,"xrAcquireSwapchainImage",PFN_xrAcquireSwapchainImage)
 RESOLVE_XR(enumerateViews,"xrEnumerateViewConfigurationViews",PFN_xrEnumerateViewConfigurationViews)
 RESOLVE_XR(releaseSwapchainImage,"xrReleaseSwapchainImage",PFN_xrReleaseSwapchainImage)
 RESOLVE_XR(waitSwapchainImage,"xrWaitSwapchainImage",PFN_xrWaitSwapchainImage)
 RESOLVE_XR(destroySpace,"xrDestroySpace",PFN_xrDestroySpace)
 RESOLVE_XR(destroyActionSet,"xrDestroyActionSet",PFN_xrDestroyActionSet)
#undef RESOLVE_XR
 {std::lock_guard<std::mutex> g(stateMutex);instances[*instance]=d;}
 logLine("M7.2a OpenXR lifecycle probe attached");
 return r;
}
extern "C" XRAPI_ATTR XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* loader,const char* layerName,XrNegotiateApiLayerRequest* request){
 if(!loader||!request||!layerName)return XR_ERROR_INITIALIZATION_FAILED;
 if(loader->minInterfaceVersion>1||loader->maxInterfaceVersion<1)return XR_ERROR_INITIALIZATION_FAILED;
 request->layerInterfaceVersion=1;
 request->layerApiVersion=XR_CURRENT_API_VERSION;
 request->getInstanceProcAddr=probeGetInstanceProcAddr;
 request->createApiLayerInstance=probeCreateApiLayerInstance;
 return XR_SUCCESS;
}
