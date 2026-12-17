"""Extract Compat1 C++20 host checks. Run python compat1.py compat.cpp then
c++ -std=c++20 -pthread compat.cpp -o compat && ./compat
No device calls. Vulkan, the watch queue and the draw target are test doubles.
"""
from pathlib import Path
import sys

src = Path(__file__).resolve().parents[3] / "src"
vk = src / "video_core/renderer_vulkan"


def part(name, begin, end):
    text = (vk / name).read_text(encoding="utf8")
    start = text.index(begin)
    return text[start:text.index(end, start)]


code = r"""
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <iostream>
#include <functional>
#include <tuple>
#include <memory>
#include <mutex>
#include <limits>
#include <numeric>
#include <thread>
#include <vector>
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using namespace std::chrono_literals;
namespace vk {struct CommandBuffer {};}
namespace Common {
template<class T> constexpr T AlignUp(T n,T a){return (n+a-1)/a*a;}
}
#define LOG_CRITICAL(...)
#define LOG_INFO(...)
#define LOG_ERROR(...)
"""
code += (src / "common/gpu_fault.h").read_text(encoding="utf8").replace(
    "#pragma once", "").replace('#include "common/logging/log.h"', "")
code += (vk / "vk_resource_pool_policy.h").read_text(encoding="utf8").replace(
    "#pragma once", "").replace('#include "common/common_types.h"', "")
code += part("vk_scheduler.h", "    class Command {", "\nprivate:\n    void WorkerThread")
code += part("vk_scheduler.cpp", "void Scheduler::CommandChunk::ExecuteAll",
             "Scheduler::Scheduler(").replace("Scheduler::CommandChunk", "CommandChunk")
code += r"""
enum class BufferType { Stream, Upload, Download };
struct StreamBuffer {
    struct Device {
        u64 NonCoherentAtomSize() const {return 16;}
        u64 StorageMinAlignment() const {return 16;}
    } instance;
    bool is_coherent=true;
    BufferType type=BufferType::Stream;
    u64 stream_buffer_size=64, bound=0;
    u32 offset=0,mapped_size=0;
    u32 invalidation_mark=0,current_watch_cursor=3,previous_watches=0,current_watches=0;
    u32 wait_cursor=0,wait_bound=0;
    u8 mapped[8192]{};
    bool BeginDraw(u64);
    std::unique_ptr<StreamBuffer> prior_download;
"""
code += part("vk_stream_buffer.h", "    struct DownloadSpan {", "    bool is_coherent")
code += r"""
    void AbandonDownload(u32,const u8*) noexcept;
    bool FitsDownload(u32) const;
    void ReleaseReadbacks();
    void GrowTransfer(u32 n,bool rotate=false){assert(!rotate && n<=128); stream_buffer_size=n;offset=0;}
    void WaitPendingOperations(u64 n){bound=n;assert(n<=stream_buffer_size);}
    std::tuple<u8*,u32,bool> Map(u32,u64);
    void Commit(u32);
};
"""
code += part("vk_stream_buffer.cpp", "void StreamBuffer::ReleaseReadbacks()",
             "void StreamBuffer::GrowTransfer(")
code += 'using Vulkan::ResourcePoolPolicy;\n'
code += part("vk_stream_buffer.cpp", "bool StreamBuffer::BeginDraw(",
             "    const vk::MappedMemoryRange range") + "}\n"
code += r"""
bool check_stage(int handle, bool optimize, bool& done) {
    struct Mod {int value; int Handle() const {return value;}} mod{handle};
    auto* shader=&mod;
    auto MarkDone=[&]{done=true;};
"""
code += part("vk_graphics_pipeline.cpp", "        if (!shader->Handle())",
             "        shader_stages[shader_count++]")
code += r"""
    return true;
}
void draw_test(unsigned n) {
    using HardwareVertex = unsigned;
    struct {size_t UsableBytes() {return sizeof(HardwareVertex)*8;}} stream_buffer;
    struct {int finishes=0; void Finish(){++finishes;}} scheduler;
    int hints=0;
    std::vector<unsigned> vertex_batch, output;
    for(unsigned i=0;i<n;i++) vertex_batch.push_back(i);
    auto Draw=[&](bool,bool,int){
        assert(vertex_batch.size()<=8 && vertex_batch.size()%3==0);
        output.insert(output.end(), vertex_batch.begin(), vertex_batch.end());
        vertex_batch.clear();
    };
"""
code += part("vk_rasterizer.cpp", "    const auto limit = stream_buffer.UsableBytes()",
             "    stand_in_cpu_draw = false;")
code += r"""
    assert(output.size()==n);
    for(unsigned i=0;i<n;i++)assert(output[i]==i);
    assert(scheduler.finishes==(n-1)/6);
}

#define MICROPROFILE_SCOPE(...)
#define CITRA_TRACE_SCOPE(...)
#define VK_NULL_HANDLE nullptr
namespace vk {
enum class Result {eSuccess, eSuboptimalKHR, eErrorSurfaceLostKHR, eErrorOutOfDateKHR,
                   eTimeout, eNotReady, eErrorPipelineCompileRequiredEXT,
                   eErrorOutOfHostMemory=-1, eErrorOutOfDeviceMemory=-2, eErrorDeviceLost=-4};
using Pipeline = int;
using PipelineCache = int;
enum PipelineCreateFlagBits { eFailOnPipelineCompileRequiredEXT = 1 };
struct GraphicsPipelineCreateInfo { unsigned flags{}; };
struct UniquePipeline {
    Pipeline handle{};
    Pipeline get() const { return handle; }
    explicit operator bool() const { return handle != 0; }
};
struct Device {
    Result value{};
    Pipeline handle{};
    Result createGraphicsPipelines(int, int, const GraphicsPipelineCreateInfo*, void*, Pipeline* p) const {
        *p = handle;
        return value;
    }
    struct Built { Result result; UniquePipeline value; };
    Built createGraphicsPipelineUnique(PipelineCache, const GraphicsPipelineCreateInfo&) const {
        return {value, {handle}};
    }
    Result acquireNextImageKHR(int, u64, int, void*, u32*) const {return value;}
};
}
"""
code += part("vk_shader_util.cpp", "vk::Pipeline RequirePipeline(", "vk::ShaderModule CompileRequiredSPV(")
code += part("renderer_vulkan.cpp", "static vk::Pipeline CreateDisplayPipeline(",
             "vk::Pipeline RendererVulkan::BuildPresentPipeline(")
code += part("vk_graphics_pipeline.cpp", "static vk::UniquePipeline CreateGraphicsPipeline(",
             "bool GraphicsPipeline::Build(")
code += r"""
struct RendererVulkan {
    int present_shaders[1]{};
    vk::Pipeline present_pipelines[1]{}, opaque_present_pipelines[1]{};
    int first{}, second{}, attempts{};
    struct Stub {
        int released{};
        Stub& GetDevice() { return *this; }
        void destroyPipeline(int p) { assert(p == 7); ++released; }
    } instance;
    vk::Pipeline BuildPresentPipeline(u32, bool blends) {
        ++attempts;
        return blends ? first : second;
    }
    bool BuildPresentPair(u32);
};
"""
code += part("renderer_vulkan.cpp", "bool RendererVulkan::BuildPresentPair(",
             "void RendererVulkan::BuildPipelines(")
code += r"""
void pipeline_test() {
    RendererVulkan renderer;
    assert(!renderer.BuildPresentPair(0) && renderer.attempts == 0);
    renderer.present_shaders[0] = 1;
    assert(!renderer.BuildPresentPair(0) && renderer.attempts == 1);
    renderer.first = 7;
    assert(!renderer.BuildPresentPair(0) && renderer.instance.released == 1);
    assert(!renderer.present_pipelines[0] && !renderer.opaque_present_pipelines[0]);
    renderer.second = 8;
    assert(renderer.BuildPresentPair(0));
    assert(renderer.present_pipelines[0] == 7 && renderer.opaque_present_pipelines[0] == 8);
    using GpuFault::reason, GpuFault::Guard, GpuFault::Reason;
    using enum vk::Result;
    for (auto [result, expected] : {
             std::pair{eErrorDeviceLost, Reason::Device},
             std::pair{eErrorOutOfDeviceMemory, Reason::Capacity},
             std::pair{eErrorOutOfHostMemory, Reason::Capacity},
             std::pair{eErrorSurfaceLostKHR, Reason::Driver},
             std::pair{eSuccess, Reason::Driver}}) { // success with a null handle
        vk::Device broken{result};
        if (expected == Reason::Driver) {
            assert(!CreateDisplayPipeline(broken, {}, nullptr));
            assert(!GpuFault::Failed());
        } else {
            Guard("optional", [&] { CreateDisplayPipeline(broken, {}, nullptr); assert(false); });
            assert(reason == expected);
            reason = Reason::None;
        }
        for (auto stage : {"present pipeline", "cursor pipeline"}) {
            Guard("startup", [&] { CreateDisplayPipeline(broken, {}, stage); assert(false); });
            GpuFault::Report(Reason::Runtime, "cleanup", "secondary failure");
            assert(reason == expected);
            reason = Reason::None;
        }
    }
    const vk::Device miss{eErrorPipelineCompileRequiredEXT};
    assert(!CreateGraphicsPipeline(miss, {}, {vk::eFailOnPipelineCompileRequiredEXT}));
    assert(!GpuFault::Failed());
    for (auto broken : {miss, vk::Device{eSuccess, 0}}) {
        Guard("build", [&] { CreateGraphicsPipeline(broken, {}, {}); assert(false); });
        assert(reason == Reason::Driver);
        reason = Reason::None;
    }
    const vk::Device good{eSuccess, 7};
    assert(CreateGraphicsPipeline(good, {}, {}).get() == 7);
    assert(CreateDisplayPipeline(good, {}, "present pipeline") == 7);
    assert(CreateDisplayPipeline(good, {}, nullptr) == 7);
    assert(!GpuFault::Failed());
    std::cout<<"Pipeline errors, null handles, optional shaders, cache miss and retry OK\n";
}
struct Swapchain {
    struct Stub {vk::Device device; vk::Device GetDevice(){return device;}} instance;
    bool needs_recreation=false,reuse_surface=false;
    int swapchain=0, image_acquired[1]={0};
    u32 frame_index=0, image_index=0;
    bool AcquireNextImage(const std::function<bool()>&);
};
"""
code += part("vk_swapchain.cpp","bool Swapchain::AcquireNextImage(","std::optional<u32> Swapchain::Acquire(")
code += r"""
void acquire_test(){
    using enum vk::Result;
    for(auto result : {eSuccess,eSuboptimalKHR,eErrorSurfaceLostKHR,eErrorOutOfDateKHR,eErrorDeviceLost}){
        Swapchain s;
        s.instance.device.value=result;
        std::atomic_bool closed{true};
        assert(!s.AcquireNextImage([&]{return closed.load();}));
        closed=false;
        bool ok=false;
        GpuFault::Guard("acquire",[&]{ok=s.AcquireNextImage([&]{return closed.load();});});
        assert(ok==(result==eSuccess || result==eSuboptimalKHR));
        assert(s.needs_recreation==(result==eErrorSurfaceLostKHR || result==eErrorOutOfDateKHR));
        assert(s.reuse_surface==(result==eErrorOutOfDateKHR));
        assert(GpuFault::Failed()==(result==eErrorDeviceLost));
    }
    GpuFault::reason=GpuFault::Reason::None;
    std::cout<<"Acquire success, suboptimal image, outdated, surface loss, device loss and closing OK\n";
}
namespace fmt {
template<class... T> std::string format(const char* message, T...) { return message; }
}
void pick_device(unsigned physical_device_index, const std::vector<int>& physical_devices) {
"""
code += part("vk_instance.cpp", "    if (physical_device_index >=", "    physical_device = physical_devices")
code += r"""
}
struct InitProbe {
    bool device_ok = true;
    int releases = 0;
    int* image_memory = nullptr;
    int allocator = 0;
    bool CreateDevice() {
        if (!device_ok) return false;
        allocator = 1;
        image_memory = new int{};
        return true;
    }
    void CreateFormatTable() {}
    void CollectToolingInfo() {}
    void CreateCustomFormatTable() {}
    void CreateAttribTable() { throw GpuFault::InitializationError("unsupported"); }
    void vmaDestroyAllocator(int id) { assert(id == 1); ++releases; }
    void init() {
"""
code += part("vk_instance.cpp", "    try {\n        if (!CreateDevice())", "\n}\n\nInstance::~Instance()")
code += r"""
    }
};
int main(){
    pipeline_test();
    using GpuFault::Guard, GpuFault::Reason, GpuFault::reason;
    Guard("no device",[]{pick_device(0,{});});
    assert(reason == Reason::Initialization);
    reason = Reason::None;
    Guard("stale index",[]{pick_device(1,{0});});
    assert(reason == Reason::Initialization);
    reason = Reason::None;
    Guard("valid device",[]{pick_device(0,{0});});
    assert(reason == Reason::None);
    InitProbe probe;
    probe.device_ok = false;
    Guard("create device",[&]{probe.init();});
    assert(reason == Reason::Initialization && !probe.releases);
    reason = Reason::None;
    probe.device_ok = true;
    Guard("cleanup",[&]{probe.init();});
    assert(reason == Reason::Initialization && probe.releases == 1);
    reason = Reason::None;
    std::cout<<"Empty devices, stale index, valid device, failed creation and late cleanup OK\n";
    acquire_test();
    using namespace GpuFault;
    std::condition_variable cv;
    std::mutex m;
    bool ready=false;
    std::thread normal([&]{
        std::this_thread::sleep_for(230ms);
        std::lock_guard guard(m); ready=true; cv.notify_all();
    });
    {std::unique_lock lock(m);assert(Wait(cv,lock,[&]{return ready;}));}
    normal.join();
    assert(!Failed());
    auto start=std::chrono::steady_clock::now();
    std::thread failure([]{
        std::this_thread::sleep_for(20ms);
        Driver("submit",-4);
        Driver("secondary",-2);
    });
    unsigned tick=0;
    {std::unique_lock lock(m);assert(!Wait(cv,lock,[&]{return tick!=0;}));}
    failure.join();
    assert(!tick && reason==Reason::Device && std::chrono::steady_clock::now()-start<2s);
    Guard("cancel",[]{Check();assert(false);});
    reason=Reason::None;
    struct VkCategory final : std::error_category {
        const char* name() const noexcept override { return "vk::Result"; }
        std::string message(int) const override { return "test Vulkan"; }
    } vk_category;
    Guard("driver",[&]{throw std::system_error(-2,vk_category);});
    assert(reason==Reason::Capacity);
    reason=Reason::None;
    Guard("file",[]{throw std::system_error(-2,std::generic_category());});
    assert(reason==Reason::HostSystem);
    reason=Reason::None;
    Guard("allocation",[]{throw std::bad_alloc{};});
    assert(reason==Reason::HostMemory);
    reason=Reason::None;
    Guard("driver init",[]{throw InitializationError("unsupported");});
    assert(reason==Reason::Initialization);
    reason=Reason::None;
    Guard("host",[]{throw std::runtime_error("other");});
    assert(reason==Reason::Runtime);
    reason=Reason::None;
    std::cout<<"Stability2 host, Vulkan, allocation and runtime errors classified OK\n";
    Driver("other",-42); assert(reason==Reason::Driver);
    reason=Reason::None;
    std::cout<<"Wait timeout, unnotified device loss, first error and cancellation OK\n";
    bool done=false;
    assert(check_stage(1,false,done) && !Failed());
    assert(!check_stage(0,false,done) && done && reason==Reason::Driver);
    reason=Reason::None; done=false;
    assert(!check_stage(0,true,done) && !done && reason==Reason::Driver);
    reason=Reason::None;
    std::cout<<"Missing module signals the waiting draw, optimizer leaves publication alone OK\n";
    CommandChunk chunk;
    auto held=std::make_shared<int>(0);
    auto ok=[held](vk::CommandBuffer){++*held;};
    auto bad=[held](vk::CommandBuffer){Driver("worker",-4); Check();};
    auto later=[held](vk::CommandBuffer){assert(false);};
    assert(chunk.Record(ok) && chunk.Record(bad) && chunk.Record(later));
    chunk.MarkSubmit();
    Guard("commands",[&]{chunk.ExecuteAll({});});
    assert(reason==Reason::Device && *held==1 && held.use_count()==3);
    chunk.Discard();chunk.Discard();
    assert(chunk.Empty() && !chunk.HasSubmit() && held.use_count()==1);
    reason=Reason::None;
    auto again=[held](vk::CommandBuffer){++*held;};
    assert(chunk.Record(again));chunk.ExecuteAll({});
    assert(*held==2 && held.use_count()==1 && chunk.Empty());
    std::cout<<"Interrupted command, pending capture cleanup and reuse OK\n";
    for(bool coherent : {true, false}) {
        StreamBuffer ring;
        ring.is_coherent=coherent;
        ring.stream_buffer_size=8192;
        ring.offset=1024;
        assert(!ring.BeginDraw(8193) && ring.offset==1024);
        assert(ring.BeginDraw(ResourcePoolPolicy::DrawBytes(6000,768,true,0,256,64)));
        assert(ring.bound==8192);
        auto [vertices,start,wrapped]=ring.Map(6000,16);
        assert(start==0 && wrapped);
        std::fill_n(vertices,6000,0x5a);
        ring.Commit(6000);
        ring.offset+=6000; // Commit extraction ends just before the driver call.
        auto [fixed,at,again]=ring.Map(256,0);
        assert(!again && at==6000);
        std::fill_n(fixed,16,0x30);
        ring.Commit(16);
        ring.offset+=16;
        auto [indices,end,lap]=ring.Map(1536,2);
        assert(!lap && end==6016);
        std::fill_n(indices,1536,0x40);
        assert(std::all_of(vertices,vertices+6000,[](u8 b){return b==0x5a;}));
    }
    std::cout<<"Vertex, fixed and index reservations stay on one lap OK\n";
    StreamBuffer b;
    b.Map(64,1);b.Commit(64);
    Guard("map",[&]{b.Map(65,1);assert(false);});
    assert(reason==Reason::Capacity);
    reason=Reason::None;
    b.is_coherent=false;b.Map(17,1);assert(b.bound==32);
    Guard("commit",[&]{b.Commit(33);assert(false);});
    assert(reason==Reason::Capacity);
    reason=Reason::None;
    b.type=BufferType::Upload;b.offset=1;
    b.Map(5,24);assert(b.offset==48 && b.bound==64 && b.mapped_size==16);b.Commit(5);
    b.type=BufferType::Download;b.Map(85,1); assert(b.bound==96);b.Commit(85);
    assert(b.stream_buffer_size==96);
    b.is_coherent=true;
    b.Map(85,1);assert(b.bound==85);
    std::cout<<"Noncoherent atom padding, compound alignment and coherent path OK\n";
    b.prior_download=std::make_unique<StreamBuffer>();
    auto* pending=b.prior_download.get();
    pending->pending_downloads.push_back({0,16});
    pending->prior_download=std::make_unique<StreamBuffer>();
    b.Map(1,1);
    assert(b.prior_download.get()==pending && !pending->prior_download);
    b.AbandonDownload(0,pending->mapped);
    assert(!b.prior_download);
    std::cout<<"Retired mapping held while pending and released on abandonment OK\n";
    b.stream_buffer_size=UINT32_MAX;b.offset=UINT32_MAX-1;
    assert(std::get<2>(b.Map(17,1)) && b.offset==0 && b.bound==17);
    b.offset=UINT32_MAX-1;
    assert(std::get<2>(b.Map(1,16)) && b.offset==0);
    for(unsigned n=3;n<=3000;n+=3)draw_test(n);
    std::cout<<"Capacity, commit, alignment, transfer growth dispatch, 32-bit wrap and 1000 triangle list sizes OK\n";
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf8")
