"""Generate a C++20 host test. Compile with -Isrc and assertions enabled."""
from pathlib import Path
import sys

src = Path(__file__).resolve().parents[3] / "src"
stream = (src / "video_core/renderer_vulkan/vk_stream_buffer.cpp").read_text(encoding="utf8")


def method(name):
    start = stream.index("StreamBuffer::" + name + "(")
    return stream[stream.rindex("\n", 0, start) + 1:stream.index("\n}", start) + 2] + "\n"


code = (src / "common/gpu_fault.h").read_text(encoding="utf8").replace(
    "#pragma once", "").replace('#include "common/logging/log.h"', '#define LOG_CRITICAL(...) ((void)0)')
code += r"""
#define GP_PERFLAB 1
#define LOG_ERROR(...) ((void)0)
#define LOG_INFO(...) ((void)0)
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <memory>
#include <numeric>
#include <optional>
#include <tuple>
#include <vector>
#include "video_core/perf_lab.h"
#include "video_core/renderer_vulkan/upload_capacity.h"

using u8=std::uint8_t;
using u32=std::uint32_t;
using u64=std::uint64_t;
namespace Common {
template<class T> T AlignUp(T n,T by) { return (n+by-1)/by*by; }
}
namespace vk { struct MappedMemoryRange { u64 memory,offset,size; }; }
struct Device { void flushMappedMemoryRanges(vk::MappedMemoryRange) {} };
struct Instance {
    u64 NonCoherentAtomSize() const { return 256; }
    u64 StorageMinAlignment() const { return 16; }
};
enum class BufferType { Upload, Download, Stream };
constexpr unsigned WATCHES_RESERVE_CHUNK=4;
struct Scheduler {
    u64 tick=1, done=0, waits=0, finishes=0;
    bool fail=false;
    u64 CurrentTick() { return tick; }
    Scheduler* GetMasterSemaphore() { return this; }
    u64 KnownGpuTick() { return done; }
    bool IsFree(u64 t) { return t<=done; }
    void Wait(u64 t) { ++waits; assert(t<=tick); done=t; if(t==tick) ++tick; }
    void Finish() { ++finishes; done=tick++; }
};
// No GPU allocation or pointer arithmetic over unallocated storage.
struct Mapping { u8* operator+(u32) const { return nullptr; } };
struct StreamBuffer {
    struct Watch {u64 tick,upper_bound;};
    Instance instance;
    Scheduler& scheduler;
    Device device;
    BufferType type;
    u64 stream_buffer_size,memory_size;
    int usage{},buffer{};
    u64 memory{};
    Mapping mapped;
    bool is_coherent=true;
    u32 offset{},mapped_size{};
"""
header = (src / "video_core/renderer_vulkan/vk_stream_buffer.h").read_text("utf8")
start = header.index("    struct DownloadSpan {")
code += header[start:header.index("    bool is_coherent",start)]
code += r"""
    bool FitsDownload(u32) const;
    std::vector<Watch> current_watches,previous_watches;
    std::size_t current_watch_cursor{},wait_cursor{};
    std::optional<std::size_t> invalidation_mark;
    u64 wait_bound{};
    std::unique_ptr<StreamBuffer> prior_download;
    StreamBuffer(Instance i,Scheduler& s,int,u64 capacity,BufferType t,u64 minimum=0)
        :instance(i),scheduler(s),type(t),stream_buffer_size(capacity),memory_size(capacity) {
        assert(capacity>=minimum);
        if(s.fail) throw std::bad_alloc{};
    }
    void ReleaseReadbacks();
    void GrowTransfer(u32,bool=false);
    void ReserveWatches(std::vector<Watch>&,std::size_t);
    void WaitPendingOperations(u64);
    std::tuple<u8*,u32,bool> Map(u32,u64);
    void Commit(u32);
};
"""
for item in ("ReleaseReadbacks", "DownloadOffset", "ReleaseSpan", "FitsDownload", "GrowTransfer", "Map", "Commit", "ReserveWatches", "WaitPendingOperations"):
    code += method(item)
code += r"""
int main() {
    using namespace VideoCore::PerfLab;
    constexpr u32 MiB=1u<<20;
    {
        Scheduler scheduler;
        StreamBuffer b({},scheduler,0,1024,BufferType::Download);
        b.Map(128,16); b.Commit(128);
        b.Map(640,16); b.Commit(640);
        b.Map(256,16); b.Commit(256);
        b.ReleaseSpan(128);
        const auto [ptr,at,wrapped]=b.Map(640,16);
        assert(wrapped && at==128 && !scheduler.finishes);
        b.Commit(640);
        assert(b.pending_downloads.size()==3 && b.pending_downloads[1].offset==128);
    }
    {
        Scheduler scheduler;
        StreamBuffer b({},scheduler,0,1024,BufferType::Download);
        b.is_coherent=false;
        b.offset=768;
        b.Map(1,16); b.Commit(1);
        assert(!b.FitsDownload(1));
        const auto [ptr,at,wrapped]=b.Map(257,16);
        assert(wrapped && !at && !scheduler.finishes);
        b.Commit(257);
        b.ReleaseSpan(0);
        assert(b.FitsDownload(256) && !b.FitsDownload(257));
        b.Map(256,16); b.Commit(256);
        assert(b.pending_downloads.size()==2 && b.pending_downloads.back().offset==768);
        // Both occupied spans must survive a genuinely conflicting reservation.
        b.Map(769,16);
        assert(scheduler.finishes==1 && b.prior_download);
        assert(b.prior_download->pending_downloads.size()==2);
    }
    for (int size : {512,256,128}) {
        const u32 cap=static_cast<u32>(Vulkan::UploadCapacity::Resolve(size));
        Scheduler scheduler;
        StreamBuffer b({},scheduler,0,cap,BufferType::Upload);
        stats.Begin();
        // 600 MiB movie stream. One submission per MiB with two final outstanding.
        for (u32 i=0;i<600;++i) {
            const auto [ptr,at,wrapped]=b.Map(MiB,16);
            assert(at==i%size*MiB && wrapped==(i && i%size==0));
            b.Commit(MiB);
            ++scheduler.tick;
            if(i>=1) scheduler.done=scheduler.tick-2;
        }
        Window w;
        assert(stats.Sample(w,true));
        assert(w.wraps==599/size && w.upload_pending==2*MiB && !w.upload_waits);
        assert(!w.grows && w.upload_capacity==cap);
        // If the GPU has not advanced, reuse must wait, even within one submit.
        stats.Begin();
        b.Map(cap,16); b.Commit(cap);
        assert(std::get<1>(b.Map(1,16))==0 && scheduler.waits==2);
        b.Commit(1);
        assert(stats.Sample(w,true) && w.upload_waits==2 && w.upload_pending==cap);
        // Oversized request, atom padding, and replacement allocation failure.
        b.is_coherent=false;
        scheduler.fail=true;
        GpuFault::Guard("grow",[&]{b.Map(cap+1,16);});
        assert(GpuFault::reason==GpuFault::Reason::HostMemory && b.stream_buffer_size==cap);
        GpuFault::reason=GpuFault::Reason::None;
        scheduler.fail=false;
        stats.Begin();
        const auto [ptr,at,wrapped]=b.Map(cap+1,16);
        assert(!at && !wrapped && scheduler.finishes==2 && b.stream_buffer_size==2ULL*cap);
        b.Commit(cap+1);
        assert(stats.Sample(w,true) && w.grows==1 && w.upload_pending==cap+1);
        std::printf("%d MiB: wrap, delayed completion, oversized map and failed allocation passed\n",size);
    }
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf8")
