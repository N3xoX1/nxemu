#include <span>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <cstdio>
#include "video_settings.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/puller.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/ir/control_command.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
using Maxwell3D=Tegra::Engines::Maxwell3D;
struct Fixture;
namespace Engines {
using namespace Tegra::Engines;
// The extracted dispatcher calls engines through this interface; the fixture stands in for it.
using EngineInterface = Fixture;
}
using BufferMethods=Tegra::BufferMethods;
constexpr uint32_t MacroRegistersStart=0xe00, non_puller_methods=0x40;
#include "stream_kind.inc"
void Check(bool v,const char* s) { if(!v) throw std::runtime_error(s); }
using Regs=Maxwell3D::Regs;
struct Memory {
 std::map<GPUVAddr,Regs::ReportSemaphore::Compare> values;
 unsigned reads{};
 std::map<GPUVAddr,DAddr> remapped_pages;
 void ReadBlock(GPUVAddr a,void* p,size_t n) {
  ++reads;
  auto it=values.upper_bound(a);
  if(it==values.begin()||a-std::prev(it)->first>=sizeof(Regs::ReportSemaphore::Compare)){std::memset(p,0,n);return;}
  --it; const size_t offset=a-it->first;
  Check(offset+n<=sizeof(it->second),"read past the condition");
  std::memcpy(p,reinterpret_cast<const uint8_t*>(&it->second)+offset,n);
 }
 std::optional<DAddr> GpuToCpuAddress(GPUVAddr a) const {
  const auto page=remapped_pages.find(a&~GPUVAddr{0xfff});
  return page==remapped_pages.end()?a:page->second+(a&0xfff);
 }
};
VideoSettings videoSettings{};
struct Draw {
 std::function<void()> on_flush=[]{};
 void DrawDeferred(){on_flush();}
 void ProcessMethodCall(uint32_t,uint32_t){}
};
struct Raster {
 std::function<bool()> accelerate=[]{return false;};
 unsigned calls{};
 bool AccelerateConditionalRendering(){++calls;return accelerate();}
 std::set<DAddr> pending;
 bool TryFlushQueryResults(DAddr a,uint64_t n){ std::set<DAddr>::const_iterator it=pending.lower_bound(a); return it==pending.end()||*it>=a+n; }
 void Synchronize(VideoCommon::IR::SyncCommand){} void InvalidateGPUCache(){}
 void ReleaseDrawLocks(){}
};
struct Macro { void ClearCode(uint32_t){} void AddCode(uint32_t,uint32_t){} };
struct Fixture {
 using Regs=Maxwell3D::Regs;
 Regs regs{},shadow_state{},front_regs{};
 Memory memory_manager;
 Draw draw; Draw* draw_manager=&draw;
 Raster raster; Raster* rasterizer=&raster;
 Macro macro; Macro* macro_engine=&macro;
 bool execute_on=true;
 bool render_condition_skipped=false;
 uint32_t executing_macro{};
 GPUVAddr current_dma_segment{};
 std::vector<std::pair<uint32_t,uint32_t>> method_sink;
 std::bitset<65535> execution_mask;
 // Commands for the execute side: the test runs single-threaded, so publish right after every
 // call that has one (PublishWords=1) instead of batching like production.
 static constexpr uint32_t PublishWords = 1;
 static constexpr uint32_t EarlyPublishWords = 1;
 struct Back { bool IsRunningOut() const { return false; } } back; Back* back_queue=&back;
 Engines::WordStream stream;
 // No register belongs to an IR block here
 std::array<uint8_t,Regs::NUM_REGS> ir_use_indices{};
 std::array<VideoCommon::IR::RegisterUse,1> ir_use_values{};
 VideoCommon::IR::RegisterUseTable ir_uses{ir_use_indices.data(),ir_use_values.data()};
 VideoCommon::IR::RegisterUse ir_dirty{};
 struct { VideoCommon::IR::Predicate predicate{}; } graphics;
 bool verify_registers{},stream_writes_anywhere{},stream_writes_memory{};
 std::array<uint32_t,0x80> macro_positions{};
 struct DecodeSyncpoints { void IncrementHostAtDecode(uint32_t){} } *decode_syncpoints{};
 Fixture(){ for(uint32_t i=0;i<Regs::NUM_REGS;++i) execution_mask[i]=IsMethodExecutable(i); }
 bool IsMethodExecutable(uint32_t);
 uint32_t ProcessShadowRam(uint32_t,uint32_t);
 void FrontRenderCondition();
 void ProcessRenderCondition(const VideoCommon::IR::Predicate&);
 bool ShouldExecuteClear();
 bool RenderConditionPasses(bool);
 std::optional<Regs::ReportSemaphore::Compare> ReadRenderCondition(bool,bool);
 void FrontCallMethod(uint32_t,uint32_t,uint32_t);
 void CallMethod(uint32_t,uint32_t,bool);
 void PublishRegularly();
 static bool IsConditionReplaced(std::span<const uint32_t>);
 void PushMethod(uint32_t m,uint32_t a){method_sink.emplace_back(m,a);}
 void ConsumeSink(){for(auto [m,a]:method_sink)FrontWrite(m,ProcessShadowRam(m,a));method_sink.clear();}
 void ProcessMacro(uint32_t,const uint32_t*,uint32_t,bool){}
 void SyncBack(){} void FrontConstBufferData(std::span<const uint32_t>){} void FrontBindUniform(size_t){}
 void FrontQuery(){} void FrontFeedback(){} void FrontUpload(){}
 void FrontSync(VideoCommon::IR::SyncOperation,uint32_t=0){}
 bool IsThreaded() const { return true; }
 void FrontWrite(uint32_t method,uint32_t value){ front_regs.reg_array[method]=value; }
 void StreamHeader(uint32_t,uint32_t){}
 void Publish(){
  for(size_t i=0;i<stream.Size();i+=1+(stream[i]>>8)){
   Check((stream[i]&0xff)==StreamCondition,"unexpected command");
   ProcessRenderCondition(Engines::ReadCommand<VideoCommon::IR::Predicate>(stream.Data()+i+1));
  }
  stream.Clear();
 }
};
struct Dma {
 struct {uint32_t method{},subchannel{},method_count=1; GPUVAddr dma_get{}; uint32_t dma_word_offset{};bool is_last_call=true;} dma_state;
 std::array<Fixture*,8> subchannels{};
 std::array<Engines::EngineTypes,8> subchannel_type{};
 struct {void CallPullerMethod(Engines::Puller::MethodCall) const{}} puller;
 void* maxwell3d_engine=nullptr;
 mutable std::vector<Engines::Puller::MethodCall> pending_puller;
 mutable std::array<std::vector<std::pair<uint32_t,uint32_t>>,8> front_sinks;
 mutable std::array<uint32_t,non_puller_methods> front_puller_regs{};
 bool IsThreaded() const { return false; }
 void DrainMaxwell3D() const {}
 void UpdateUniformPrefetchAtAcquire(uint32_t,uint32_t) const {}
 void FrontSyncpointIncrement(uint32_t,uint32_t) const {}
 bool IsPullerRegisterOnly(uint32_t) const { return false; }
 bool IsPullerWait(uint32_t,uint32_t) const { return false; }
 struct BackWrites {};
 template<typename F> void PostBack(F&& f) const { f(); }
 template<typename F> void PostBack(F&& f, BackWrites) const { f(); }
 BackWrites PullerWrites(uint32_t, std::span<const uint32_t>) const { return {}; }
 BackWrites EngineWrites(uint32_t, uint32_t) const { return {}; }
 mutable uint64_t posted_dispatch{};
 void DispatchRan(uint64_t) const {}
 void TrackFrontRegister(uint32_t, uint32_t, uint32_t) const {}
 void ApplyFrontSink(uint32_t) const {}
 std::vector<std::pair<uint32_t,uint32_t>>& SinkFor(uint32_t sc) const {
  if (IsThreaded() && subchannel_type[sc] != Engines::EngineTypes::Maxwell3D) { return front_sinks[sc]; }
  return subchannels[sc]->method_sink;
 }
 void CallMethod(uint32_t) const;
};
#include "engine.inc"
unsigned TestReplacedConditions(){
 unsigned checks{};
 // An entry whose words all look like a condition: only the walk knows they are not headers
 auto entry=[](uint32_t kind,size_t count,uint32_t number){
  std::vector<uint32_t> words(count+1,StreamCondition); words[0]=kind|number<<8; return words;
 };
 auto replaced=[&](std::initializer_list<std::vector<uint32_t>> entries,bool expected,const char* s){
  std::vector<uint32_t> words;
  for(const std::vector<uint32_t>& e:entries) words.insert(words.end(),e.begin(),e.end());
  Check(Fixture::IsConditionReplaced(words)==expected,s); ++checks;
 };
 const std::vector<uint32_t> condition=entry(StreamCondition,4,4), draw=entry(StreamDraw,6,6);
 const std::vector<uint32_t> reg=entry(StreamRegister,1,0x123), bind=entry(StreamCBBind,3,1);
 const std::vector<uint32_t> blocks=entry(StreamBlocks,7,7), feedback=entry(StreamFeedback,5,5);
 replaced({},false,"nothing follows the condition");
 replaced({condition},true,"next condition ignored");
 replaced({reg,bind,blocks,feedback,condition,draw},true,"state between two conditions kept the first");
 replaced({draw,condition},false,"condition of a draw skipped");
 replaced({reg,bind,blocks,feedback,draw,condition},false,"condition of a later draw skipped");
 replaced({reg,bind,blocks,feedback},false,"last condition of the words skipped");
 for(uint32_t kind=StreamDraw;kind<=StreamSync;++kind){
  if(kind==StreamCBBind||kind==StreamBlocks||kind==StreamFeedback||kind==StreamCondition) continue;
  replaced({entry(kind,2,2),condition},false,"condition skipped before a command");
 }
 return checks;
}
int main(){
 unsigned cases=0;
 const auto test=[&](bool host){
  Fixture f; Dma d;d.subchannels[0]=&f;
  bool active=false;unsigned flushes=0;bool pending=false;bool old_cpu=false,old_host=false;
  f.draw.on_flush=[&]{++flushes;if(pending){Check(f.execute_on==old_cpu&&active==old_host,"deferred draw changed predicate");pending=false;}};
  f.raster.accelerate=[&]{Check(!pending,"predicate changed before deferred flush");active=host&&f.graphics.predicate.mode==VideoCommon::IR::Predicate::Mode::Conditional;return active;};
  auto write=[&](uint32_t m,uint32_t v){d.dma_state.method=m;d.CallMethod(v);};
  auto mode=[&](Regs::RenderEnable::Mode m){write(MAXWELL3D_REG_INDEX(render_enable.mode),uint32_t(m));};
  auto over=[&](Regs::RenderEnable::Override o){write(MAXWELL3D_REG_INDEX(render_enable_override),uint32_t(o));};
  const auto a=MAXWELL3D_REG_INDEX(render_enable.address_low),hi=MAXWELL3D_REG_INDEX(render_enable.address_high);
  mode(Regs::RenderEnable::Mode::True);
  auto calls=f.raster.calls;
  write(a,0x100);write(hi,0);Check(f.raster.calls==calls,"unconditional address write recomputed predicate");
  f.memory_manager.values[0x100]={1,1,0,0,1,1};
  f.memory_manager.values[0x200]={0,0,0,0,1,1};
  mode(Regs::RenderEnable::Mode::Conditional);Check(f.execute_on,"conditional true");
  pending=true;old_cpu=f.execute_on;old_host=active;
  over(Regs::RenderEnable::Override::NeverRender);Check(!f.execute_on&&!active,"NeverRender kept previous predicate");
  over(Regs::RenderEnable::Override::AlwaysRender);Check(f.execute_on&&!active,"AlwaysRender kept predicate");
  calls=f.raster.calls;write(a,0x200);Check(f.raster.calls==calls,"override address write recomputed predicate");
  over(Regs::RenderEnable::Override::UseRenderEnable);Check(f.execute_on==host,"restored override ignored current predicate");
  mode(Regs::RenderEnable::Mode::IfEqual);Check(!f.execute_on&&!active,"unequal values allowed");
  write(a,0x100);Check(f.execute_on,"address-only update ignored");
  mode(Regs::RenderEnable::Mode::IfNotEqual);Check(!f.execute_on,"not equal polarity");
  write(a,0x200);Check(f.execute_on,"address-only not equal update");
  f.memory_manager.values[0x100000200ULL]={1,1,0,0,1,1};
  write(hi,1);Check(!f.execute_on,"high address-only update ignored");
  mode(Regs::RenderEnable::Mode::False);Check(!f.execute_on&&!active,"False did not stop render");
  calls=f.raster.calls;write(a,0x300);Check(f.raster.calls==calls,"False address write recomputed predicate");
  Check(f.method_sink.empty(),"conditional register remained in method sink");
  Check(flushes==f.raster.calls,"deferred flush ordering/count");
  cases+=14;
 };
 test(false);test(true);
 {
  Fixture f; Dma d;d.subchannels[0]=&f;
  auto write=[&](uint32_t m,uint32_t v){d.dma_state.method=m;d.CallMethod(v);};
  auto mode=[&](Regs::RenderEnable::Mode m){write(MAXWELL3D_REG_INDEX(render_enable.mode),uint32_t(m));};
  videoSettings.skip_conditional_render_wait=true;
  f.memory_manager.values[0x100]={0,0,0,0,1,1};
  write(MAXWELL3D_REG_INDEX(render_enable.address_low),0x100);
  f.raster.pending={0x108};
  auto reads=f.memory_manager.reads;
  mode(Regs::RenderEnable::Mode::Conditional);
  Check(!f.execute_on&&f.memory_manager.reads==reads+1,"pending result outside the compared words skipped a known condition");
  f.raster.pending={0x110};
  mode(Regs::RenderEnable::Mode::Conditional);
  Check(!f.execute_on,"conditional mode waited on the current operand");
  reads=f.memory_manager.reads;
  mode(Regs::RenderEnable::Mode::IfEqual);
  Check(f.execute_on&&f.memory_manager.reads==reads&&f.render_condition_skipped,"pending current operand was waited for");
  Check(!f.ShouldExecuteClear()&&f.memory_manager.reads==reads+2&&!f.execute_on,"clear did not wait for the skipped result");
  Check(!f.ShouldExecuteClear()&&f.memory_manager.reads==reads+2,"clear read a known result again");
  f.raster.pending={0x104};
  mode(Regs::RenderEnable::Mode::IfNotEqual);
  Check(f.execute_on&&f.render_condition_skipped,"pending initial operand was waited for");
  write(MAXWELL3D_REG_INDEX(render_enable_override),uint32_t(Regs::RenderEnable::Override::NeverRender));
  Check(!f.render_condition_skipped&&!f.ShouldExecuteClear(),"override kept a skipped result");
  write(MAXWELL3D_REG_INDEX(render_enable_override),uint32_t(Regs::RenderEnable::Override::UseRenderEnable));
  f.memory_manager.values[0x1ffc]={0,0,0,0,1,1};
  f.memory_manager.remapped_pages[0x2000]=0x9000;
  write(MAXWELL3D_REG_INDEX(render_enable.address_low),0x1ffc);
  f.raster.pending={0x2000};
  mode(Regs::RenderEnable::Mode::Conditional);
  Check(!f.execute_on&&!f.render_condition_skipped,"operand word on another page probed the adjacent device page");
  f.raster.pending={0x9000};
  mode(Regs::RenderEnable::Mode::IfEqual);
  Check(f.execute_on&&f.render_condition_skipped,"operand word on another page was not probed");
  videoSettings.skip_conditional_render_wait=false;
  cases+=9;
 }
 cases+=TestReplacedConditions();
 std::printf("engine transitions: %u checks PASS (production dispatch, CPU and mocked host paths)\n",cases);
}
