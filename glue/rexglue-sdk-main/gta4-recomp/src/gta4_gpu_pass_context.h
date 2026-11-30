#pragma once
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>
#include <rex/diagnostics/policy.h>
#include <rex/graphics/gta4_native/gpu_pass_origin.h>
#include <rex/graphics/gta4_native/title_commands.h>
#include "../../src/graphics/gta4_metal/temporal/title_boundary.h"

namespace gta4::gpu_pass {
using rex::graphics::gta4_native::GpuPassOrigin;
inline thread_local GpuPassOrigin current{};
inline thread_local bool final_composite = false;
class ScopedFinalComposite {
 public:
  explicit ScopedFinalComposite(bool final) : previous_(final_composite) {
    final_composite = final;
  }
  ~ScopedFinalComposite() { final_composite = previous_; }
  ScopedFinalComposite(const ScopedFinalComposite&) = delete;
  ScopedFinalComposite& operator=(const ScopedFinalComposite&) = delete;
 private:
  bool previous_;
};
inline std::atomic<bool> temporal_inputs{false};
// Draws submitted on this thread (the draw-list census reads the difference
// across one list's execution).
inline thread_local uint64_t submitted_draws=0;
// Every command submitted on this thread (draws and state).
inline thread_local uint64_t submitted_commands=0;
inline void CountSubmittedDraw(const void* command,size_t size){
  using rex::graphics::gta4_native::CommandHeader;using rex::graphics::gta4_native::CommandType;
  if(!command||size<sizeof(CommandHeader))return;
  ++submitted_commands;
  CommandHeader header;std::memcpy(&header,command,sizeof(header));
  if(header.type==CommandType::kDrawPrimitive||header.type==CommandType::kDrawPrimitiveUp||
     header.type==CommandType::kDrawIndexedPrimitive)++submitted_draws;
}
inline std::atomic<uint64_t> next_scope{1},unresolved_scopes{0},conflicting_scopes{0},oversized_envelopes{0};
// Submission batching (gta4_native_submit_batch): while a draw list runs on
// this thread, state commands wait here and go to the capture together with
// the draw that follows them, under one lock and one call. Anything else
// sends them first, so the capture sees every command in the same order. A
// draw's capture reads the device's registers, which is why every draw ends a
// batch at once: later state writes must not reach an earlier draw.
inline thread_local int batch_depth=0;
inline thread_local std::vector<uint8_t> batch_bytes;
inline thread_local void* batch_graphics=nullptr;
inline thread_local bool (*batch_send)(void*,const void*,size_t)=nullptr;
inline std::atomic<uint64_t> batches_sent{0},batched_commands{0};
inline bool FlushBatch(){
  if(batch_bytes.empty())return true;
  rex::graphics::gta4_native::CommandHeader header{uint32_t(batch_bytes.size()),
      rex::graphics::gta4_native::CommandType::kCommandBatch};
  std::memcpy(batch_bytes.data(),&header,sizeof(header));
  const bool ok=batch_send&&batch_send(batch_graphics,batch_bytes.data(),batch_bytes.size());
  batch_bytes.clear();
  batches_sent.fetch_add(1,std::memory_order_relaxed);
  return ok;
}
inline bool BatchedStateCommand(rex::graphics::gta4_native::CommandType type){
  using rex::graphics::gta4_native::CommandType;
  return type==CommandType::kSetRenderState||type==CommandType::kSetPixelShader||
         type==CommandType::kSetVertexShader||type==CommandType::kSetVertexDeclaration||
         type==CommandType::kSetTexture||type==CommandType::kSetVertexStream||
         type==CommandType::kSetIndexBuffer;
}
inline void AppendBatched(const void* command,size_t size){
  if(batch_bytes.empty())batch_bytes.resize(sizeof(rex::graphics::gta4_native::CommandHeader));
  const size_t at=batch_bytes.size();
  batch_bytes.resize(at+((size+7)&~size_t(7)));
  std::memcpy(batch_bytes.data()+at,command,size);
  batched_commands.fetch_add(1,std::memory_order_relaxed);
}
// A draw list running on this thread: batching on for its commands.
class ScopedSubmitBatch {
 public:
  explicit ScopedSubmitBatch(bool on):on_(on){if(on_)++batch_depth;}
  ~ScopedSubmitBatch(){if(on_&&!--batch_depth)FlushBatch();}
  ScopedSubmitBatch(const ScopedSubmitBatch&)=delete;
  ScopedSubmitBatch& operator=(const ScopedSubmitBatch&)=delete;
 private:bool on_;
};
inline bool Enabled(){
  static const bool markers=[] {const char* p=std::getenv("REX_GTA4_GPU_PASS_MARKERS");return p&&std::strcmp(p,"1")==0;}();
  return temporal_inputs.load(std::memory_order_relaxed)||markers||rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeProfiler);
}
class ScopedExecutedList {
 public:
  template <typename Read>
  ScopedExecutedList(uint32_t arena,uint32_t offset,uint32_t end,uint32_t ordinal,uint32_t r13,Read&& read)
      :active_(Enabled()) {
    if(!active_)return;
    previous_=current;
    current=rex::graphics::gta4_native::DecodeExecutedGpuDrawList(arena,offset,end,ordinal,r13,std::forward<Read>(read));
    current.scope=next_scope.fetch_add(1,std::memory_order_relaxed);
    if(!current.attributed())++unresolved_scopes;
    if(current.source==rex::graphics::gta4_native::GpuPassOriginSource::kMismatch)++conflicting_scopes;
  }
  ~ScopedExecutedList(){if(active_)current=previous_;}
  ScopedExecutedList(const ScopedExecutedList&)=delete;
  ScopedExecutedList& operator=(const ScopedExecutedList&)=delete;
 private:GpuPassOrigin previous_{};bool active_=false;
};
// Wrap at the final submission boundary, including replay and other diagnostic
// envelopes. The renderer owns a POD copy before this stack storage expires.
template <typename Graphics>
bool Submit(Graphics* graphics,uint32_t abi,const void* command,size_t size){
  using namespace rex::graphics::gta4_native;
  if(!graphics)return false;
  CountSubmittedDraw(command,size);
  if(!Enabled()){
    CommandHeader header{};
    if(size>=sizeof(header))std::memcpy(&header,command,sizeof(header));
    if(batch_depth>0&&abi==kTitleCommandAbi&&size>=sizeof(header)&&size<=0x4000){
      const bool draw=header.type==CommandType::kDrawPrimitive||
                      header.type==CommandType::kDrawPrimitiveUp||
                      header.type==CommandType::kDrawIndexedPrimitive;
      if(BatchedStateCommand(header.type)||(draw&&!batch_bytes.empty())){
        batch_graphics=graphics;
        batch_send=[](void* g,const void* bytes,size_t n){
          return static_cast<Graphics*>(g)->SubmitTitleCommand(kTitleId,kTitleCommandAbi,bytes,n);
        };
        AppendBatched(command,size);
        if(draw||batch_bytes.size()>=0x10000)return FlushBatch();
        return true;
      }
    }
    FlushBatch();
    return graphics->SubmitTitleCommand(kTitleId,abi,command,size);
  }
  FlushBatch();
  std::array<uint8_t,4096> storage;
  const size_t packed=PackGpuPassEnvelope(storage,command,size,abi,current);
  if(!packed){++oversized_envelopes;return graphics->SubmitTitleCommand(kTitleId,abi,command,size);}
  return graphics->SubmitTitleCommand(kTitleId,kGpuPassEnvelopeAbi,storage.data(),packed);
}
} // namespace gta4::gpu_pass
