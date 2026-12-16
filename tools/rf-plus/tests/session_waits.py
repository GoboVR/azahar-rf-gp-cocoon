"""Compile Android wait predicates and optional font allocation guards with host fakes."""
from pathlib import Path
import sys

src = Path(__file__).resolve().parents[3] / "src"
vk = src / "video_core/renderer_vulkan"
soc = (src / "core/hle/service/soc/soc_u.cpp").read_text("utf8")
kernel = (src / "core/hle/kernel/kernel.h").read_text("utf8")
present = (vk / "vk_present_window.cpp").read_text("utf8")
raster = (vk / "vk_rasterizer.cpp").read_text("utf8")
font = (vk / "vk_font_atlas.cpp").read_text("utf8")
fault = (src / "common/gpu_fault.h").read_text("utf8")


def part(text, start, end):
    pos = text.index(start)
    return text[pos:text.index(end, pos)]


code = r"""
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include "video_core/heuristics/font_atlas_policy.h"
using namespace std::chrono_literals;
#define ANDROID
#define ERRNO(x) x
#define GET_ERRNO EINTR
#define SOCKET_ERROR_VALUE -1
namespace AndroidSession {
std::atomic_bool stop{};
bool Stopped() { return stop; }
bool PresentationInterrupted() { return stop; }
}
namespace GpuFault {
struct Cancelled {};
bool Failed() {return false;}
"""
code += part(fault, "template <typename CV, typename Lock, typename Predicate>", "} // namespace GpuFault")
code += r"""
}
struct Presentation {
    std::mutex recreate_surface_mutex;
    std::condition_variable recreate_surface_cv;
    int surface=1, next_surface=1;
    bool closing=false, is_main_window=true;
    struct {bool visible=true; bool IsVisible() const {return visible;}} emu_window;
"""
code += part(present, "bool PresentWindow::Interrupted()", "Frame* PresentWindow::GetRenderFrame").replace("PresentWindow::", "")
code += r"""
    struct {bool CanReuseSurface(){return false;}} swapchain;
    void wait(bool new_surface) {
"""
code += part(present[present.index("void PresentWindow::CopyToSwapchain"):],
             "        if (new_surface) {", "#endif")
code += r"""
    }
};
struct Counters {
    std::atomic<int> pending_async_operations{}, pending_memory_operations{};
"""
code += part(kernel,"    void ReportAsyncState(", "    void UpdateCPUAndMemoryState(")
code += r"""
};
struct SocketHolder {static constexpr int LostSocket=-1;};
struct Activity {std::atomic_bool closed{};};
struct Status {std::mutex mutex; int error{};};
struct Data {
    int fd=7, connect_error=0, ret=-1;
    std::shared_ptr<Activity> activity=std::make_shared<Activity>();
    std::shared_ptr<Status> status=std::make_shared<Status>();
};
struct pollfd {int fd, events;};
constexpr int POLLOUT=4,SOL_SOCKET=0,SO_ERROR=1;
using socklen_t = int;
std::atomic_int polls{};
int outcome=0;
int poll(pollfd* f,int n,int timeout) {
    assert(f->fd==7 && f->events==POLLOUT && n==1 && timeout==100);
    ++polls;
    if (!outcome) std::this_thread::sleep_for(100ms);
    return outcome!=0;
}
int getsockopt(int,int,int,char* p,int*) {
    *reinterpret_cast<int*>(p)=outcome==1?0:outcome;
    return 0;
}
struct Request {std::atomic_bool cancelled{};bool IsCancelled(){return cancelled;}};
int connect_wait(Request& ctx,Data* async_data) {
"""
code += part(soc[soc.index("void SOC_U::Connect("):],
             "            if (async_data->fd == SocketHolder::LostSocket)", "        },\n")
code += r"""
}
struct FontAtlasCache {
    static inline int attempts=0;
    FontAtlasCache() {if (++attempts == 1) throw std::bad_alloc{};}
    void Inspect(int) {throw std::bad_alloc{};}
    bool NeedsInspection() {return true;}
    bool BackgroundInspection() {return false;}
    int Lookup(int,int,int){return 1;}
};
struct RasterizerVulkan {
    bool fonts_disabled{};
    std::atomic_bool font_scan_pending{}, font_refresh{};
    std::unique_ptr<FontAtlasCache> fonts;
    int memory{},surface{},frame_count{},redrawn{};
    void InspectFontTables();
    void draw() {
        if (fonts_disabled) return;
"""
code += part(raster, "                try {\n                    if (!fonts)", "\n            }\n#endif")
code += "\n    }\n};\n" + part(raster, "void RasterizerVulkan::InspectFontTables()", "#endif")
code += r"""
bool deferred=false;
void reserve() {
    struct { void ReserveFontRetirement(size_t) {throw std::bad_alloc{};} } runtime;
    struct { size_t size() {return 4;} } images;
    struct { void Defer(int){deferred=true;} } policy;
    int frame=1;
"""
code += part(font, "    try {\n        // Include both", "    auto image = Surface::TryCreateFontMask")
code += r"""
    assert(false);
}
int main() {
    Presentation hidden;
    hidden.is_main_window=false;
    hidden.emu_window.visible=false;
    assert(hidden.Interrupted());
    hidden.wait(true);
    assert(hidden.surface==1);
    Presentation p;
    auto wait=std::async(std::launch::async,[&]{p.wait(true);});
    assert(wait.wait_for(20ms)==std::future_status::timeout);
    AndroidSession::stop=true;
    assert(wait.wait_for(1s)==std::future_status::ready);
    wait.get();
    AndroidSession::stop=false;
    Counters kernel;
    kernel.ReportAsyncState(true,false);
    assert(kernel.AreAsyncOperationsPending() && !kernel.AreAsyncMemoryOperationsPending());
    kernel.ReportAsyncState(true);
    assert(kernel.AreAsyncMemoryOperationsPending());
    kernel.ReportAsyncState(false);
    assert(!kernel.AreAsyncMemoryOperationsPending() && kernel.AreAsyncOperationsPending());
    kernel.ReportAsyncState(false,false);
    assert(!kernel.AreAsyncOperationsPending());
    for (bool stop : {false,true}) {
        Request ctx;
        Data data;
        polls=0;
        auto work=std::async(std::launch::async,[&]{return connect_wait(ctx,&data);});
        assert(work.wait_for(20ms)==std::future_status::timeout);
        if (stop) AndroidSession::stop=true;
        else ctx.cancelled=true;
        assert(work.wait_for(1s)==std::future_status::ready);
        work.get();
        assert(data.ret==-1 && data.connect_error==EINTR);
        AndroidSession::stop=false;
    }
    for (int result : {1,42}) {
        outcome=result;
        Data data;
        Request ctx;
        connect_wait(ctx,&data);
        assert(data.ret==(result==1?0:-1) && data.connect_error==(result==1?0:42));
    }
    outcome=1;
    Data raced;
    raced.status->error=42;
    Request user;
    connect_wait(user,&raced);
    assert(raced.ret==-1 && raced.connect_error==42);
    RasterizerVulkan init,scan;
    init.draw();
    init.draw();
    assert(init.fonts_disabled && !init.redrawn && FontAtlasCache::attempts==1);
    scan.draw();
    assert(scan.font_scan_pending && scan.redrawn);
    scan.InspectFontTables();
    assert(scan.fonts_disabled && !scan.font_scan_pending && scan.fonts);
    reserve();
    assert(deferred);
    std::cout<<"PASS surface cancellation, guest memory exclusion, connect cancellation/restart, font cache/scan/retirement OOM\n";
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf8")
