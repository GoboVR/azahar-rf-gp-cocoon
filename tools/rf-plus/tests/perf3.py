"""Generate a standalone C++20 host test from the current Perf3 implementation.

python tools/rf-plus/tests/perf3.py test3.cpp
cl /std:c++20 /O2 /EHsc test3.cpp && test3.exe
or c++ -std=c++20 -O2 -pthread test3.cpp -o test3 && ./test3
"""
from pathlib import Path
import sys

src = Path(__file__).resolve().parents[3] / "src"
vk = src / "video_core/renderer_vulkan"
stream = (vk / "vk_stream_buffer.cpp").read_text(encoding="utf-8")
pipe = (vk / "vk_graphics_pipeline.cpp").read_text(encoding="utf-8")
header = (vk / "vk_graphics_pipeline.h").read_text(encoding="utf-8")
tracker = (src / "common/hitch_tracker.cpp").read_text(encoding="utf-8")


def section(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]


def block(text, start):
    return section(text, start, "\n}") + "\n}"


code = r"""
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <vector>
using u8=uint8_t; using u32=uint32_t; using u64=uint64_t;
using Nanos=int64_t; using Clock=std::chrono::steady_clock;
constexpr Nanos MS=1000000, DISCONTINUITY=500*MS;
constexpr std::chrono::seconds SUMMARY_INTERVAL{5};
"""
code += block(tracker, "template <typename T, std::size_t N>\nclass Ring") + ";\n"
code += block(tracker, "struct FrameSample {") + ";\n"
code += section(tracker, "struct FrameWindow {", "/// Summary of recent hitches.")
code += r"""
void Frames() {
    Ring<FrameSample,256> frames;
    const auto now=Clock::now();
    assert(RecentFrames(frames,now).count==0);
    for(int n=1;n<=100;n++) {
        frames.Push({u32(n),now-std::chrono::milliseconds(16*(100-n)),MS*n,MS*n,MS*(101-n)});
    }
    auto w=RecentFrames(frames,now);
    assert(w.count==100 && w.Percentile(95)==95*MS && w.Percentile(99)==99*MS);
    assert(w.over_50ms==50 && w.peak_pipeline==100*MS && w.peak_gpu==100*MS);
    assert(RecentFrames(frames,now+std::chrono::milliseconds(500)).count==0);
    frames.Push({101,now+std::chrono::seconds(1),16*MS});
    w=RecentFrames(frames,now+std::chrono::seconds(1));
    assert(w.count==1 && w.Percentile(99)==16*MS);
    for(int i=0;i<300;i++) frames.Push({0,now,25*MS});
    assert(RecentFrames(frames,now).count==120);
    frames.Clear();
    for(int i=0;i<100;i++) frames.Push({0,now-std::chrono::milliseconds(100*(99-i)),100*MS});
    assert(RecentFrames(frames,now).count==51);
    std::cout<<"Frame percentiles, threshold, pause, ring wrap and 5s window OK\n";
}
"""
code += (src / "common/gpu_fault.h").read_text(encoding="utf-8").replace(
    "#pragma once", "").replace('#include "common/logging/log.h"', '#define LOG_CRITICAL(...) ((void)0)') + "\n"
code += block(header,"struct AsyncHandle {") + ";\n"
code += r"""
struct Shader:AsyncHandle {
    std::atomic_flag compile_claimed{};
    std::atomic<int> builder{};
    std::function<void()> compile;
    int module{};
    bool CompileIfUnclaimed();
};
int BuilderId(){return 1;}
void LetBuilderGo(int){}
#define CITRA_TRACE_SCOPE(...)
"""
code += block(pipe,"bool Shader::CompileIfUnclaimed()")
code += r"""
void Stages(std::array<Shader*,3> stages,bool fail_on_compile_required=false,bool optimize=false) {
    for(std::size_t i=0;i<stages.size();++i){
"""
code += section(pipe,"        Shader* shader = stages[i];","        if (!shader->Handle())")
code += r"""
        assert(shader->module != 0);
    }
}
void Shaders() {
    for(int run=0;run<100;++run) {
        Shader v,f;
        std::atomic<int> calls{0};
        f.compile=[&]{
            assert(!v.IsDone());
            ++calls;
            f.module=2;
            f.MarkDone();
        };
        std::thread vertex([&] { f.WaitDone(); v.module=1; v.MarkDone(); });
        std::array<std::thread,6> builders;
        for(auto& b:builders) b=std::thread([&]{Stages({&v,&f,nullptr});});
        vertex.join();
        for(auto& b:builders) b.join();
        assert(calls==1 && v.module==1 && f.module==2);
    }
    // Race several builds against an already active shader worker.
    Shader active, waiting;
    std::atomic<int> claimed{0};
    std::atomic<bool> release{false};
    active.compile=[&]{
        ++claimed;
        while(!release.load()) std::this_thread::yield();
        active.module=2;
        active.MarkDone();
    };
    std::thread worker([&]{active.CompileIfUnclaimed();});
    while(!claimed.load()) std::this_thread::yield();
    std::thread draw([&]{Stages({&waiting,&active,nullptr});});
    while(!waiting.compile_claimed.test()) std::this_thread::yield();
    waiting.module=1;
    waiting.MarkDone();
    release=true;
    draw.join();
    worker.join();
    assert(claimed==1);
    Shader ready;
    ready.module=1; ready.MarkDone();
    Stages({&ready,nullptr,nullptr},true);
    Stages({&ready,nullptr,nullptr},false,true);
    std::cout<<"100 concurrent shader rounds, one claim each, overlap and publication OK\n";
}
struct Scheduler {
    u64 current=1,completed=0,calls=0;
    bool IsFree(u64 t){return completed>=t;}
    u64 CurrentTick(){return current;}
    void Wait(u64 t){assert(t<=current); if(t==current) ++current;
                     completed=std::max(completed,t); ++calls;}
};
struct Watch {u64 tick,upper_bound;};
constexpr u64 WATCHES_RESERVE_CHUNK=16;
struct StreamBuffer {
    Scheduler scheduler;
    std::vector<Watch> current_watches,previous_watches;
    std::optional<size_t> invalidation_mark;
    size_t current_watch_cursor=0, wait_cursor=0;
    u64 offset=0,wait_bound=0;
    void WaitPendingOperations(u64);
    void ReserveWatches(std::vector<Watch>& w,size_t n){w.resize(w.size()+n);}
    void Commit(u32);
    void Map(u32 size,u64 alignment) {
        constexpr u64 stream_buffer_size=4096, wrapped=0;
        offset=(offset+alignment-1)/alignment*alignment;
"""
code += section(stream, "    bool invalidate{false};","    return std::make_tuple")
code += "\n    }\n};\nvoid StreamBuffer::Commit(u32 size){\n"
code += block(stream,"    offset += size;")
code += block(stream,"void StreamBuffer::WaitPendingOperations(")
code += r"""
// Perf2.1 keeps one entry per commit and visits every overlapping entry.
struct Reference {
    Scheduler scheduler;
    std::vector<Watch> current,previous;
    size_t cursor=0;
    u64 offset=0,bound=0;
    void Map(u32 size,u64 alignment) {
        offset=(offset+alignment-1)/alignment*alignment;
        if(offset+size>4096){
            previous.swap(current);current.clear();
            offset=cursor=bound=0;
        }
        while(offset+size>bound && cursor<previous.size()){
            bound=previous[cursor].upper_bound;
            scheduler.Wait(previous[cursor++].tick);
        }
    }
    void Commit(u32 size){offset+=size;current.push_back({scheduler.CurrentTick(),offset});}
};
void Buffers(){
    Reference ref;
    StreamBuffer b;
    std::mt19937 gen(273);
    size_t records=0,wraps=0;
    for(int i=0;i<200000;i++){
        if(gen()%9==0){++ref.scheduler.current;++b.scheduler.current;}
        if(gen()%41==0)ref.scheduler.completed=b.scheduler.completed=b.scheduler.current-1;
        u32 size=1+gen()%((i%1000<900)?128:4096);
        u32 alignment=1u<<(gen()%7);
        u32 committed=gen()%(size+1);
        ref.Map(size,alignment); b.Map(size,alignment);
        assert(ref.offset==b.offset);
        assert(ref.scheduler.current==b.scheduler.current);
        assert(ref.scheduler.completed==b.scheduler.completed);
        size_t before=b.current_watch_cursor;
        wraps+=b.offset==0 && i>0 && before==0;
        ref.Commit(committed); b.Commit(committed);
        records+=b.current_watch_cursor-before;
    }
    assert(records<200000 && b.scheduler.calls<ref.scheduler.calls && wraps>1000);
    std::cout<<"200000 maps: "<<wraps<<" wraps; records 200000 -> "<<records
             <<"; scheduler.Wait calls "<<ref.scheduler.calls<<" -> "<<b.scheduler.calls
             <<"; identical completion at every map\n";
}
#define VK_NULL_HANDLE 0
namespace vk {
using Buffer=unsigned;
using DeviceMemory=unsigned;
struct Device {
    std::string& order;
    void unmapMemory(unsigned m){ assert(m==2); order+='U'; }
    void destroyBuffer(unsigned b){ assert(b==1); order+='D'; }
    void freeMemory(unsigned m){ assert(m==2); order+='F'; }
};
}
using u8=unsigned char;
"""
code += section(stream,"static void ReleaseBuffer(","StreamBuffer::~StreamBuffer()")
code += r"""
void ReleaseTests(){
    for(unsigned stage=0;stage<4;stage++){
        std::string order;
        vk::Device device{order};
        vk::Buffer buffer=stage>0?1:0;
        vk::DeviceMemory memory=stage>1?2:0;
        u8 byte{}, *mapped=stage>2?&byte:nullptr;
        ReleaseBuffer(device, buffer, memory, mapped);
        ReleaseBuffer(device, buffer, memory, mapped);
        assert(!buffer && !memory && !mapped);
        assert(order==(stage==0?"":stage==1?"D":stage==2?"DF":"UDF"));
    }
    std::cout<<"4 partial Vulkan allocation states: cleanup order and repeat release passed\n";
}
int main(){Frames(); Shaders(); Buffers(); ReleaseTests();}
"""
Path(sys.argv[1]).write_text(code, encoding="utf-8")
