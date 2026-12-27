"""Generate state.cpp and wait.cpp in the given test directory for host compilation."""
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[3]
c = root / "src/core"
v = root / "src/video_core/renderer_vulkan"
test = Path(__file__).resolve().parent
o = Path(sys.argv[1])
o.mkdir(parents=True, exist_ok=True)


def read(path):
    return path.read_text(encoding="utf8")


def save(path, text):
    path.write_text(text, encoding="utf8")


def part(txt, start, end):
    i = txt.index(start)
    return txt[i:txt.index(end, i)]


src=read(c/'core.cpp')
cpp=r"""
#include <atomic>
#include <chrono>
#include <optional>
#include <mutex>
#include <iostream>
#include <cassert>
#include <string>
#include "common/scope_exit.h"
#define LOG_WARNING(...)
#define LOG_INFO(...)
#define LOG_ERROR(...)
using u32=unsigned;
using u64=unsigned long long;
namespace Settings {
struct { struct { bool GetValue() { return false; } } is_new_3ds; } values;
}
struct System {
    std::atomic_bool has_pending_signal{};
    bool save_requested_paused=false;
    struct State {
        bool game_booted{}, is_new_3ds{};
        int memory_mode{}, has_external_code_patch{}, has_external_exheader{}, extra_bss_size{};
        int base_code_hash{}, patched_code_hash{}, mod_name{};
    } state_context, snap;
    int GetCurrentMemoryMode() { return 0; }
    struct {
        void FinishPendingFrame() {}
        bool IsBoundaryPending() { return false; }
        void ProcessBoundary() {}
        bool IsStopRequested() { return false; }
    } run_ahead;
    void PassTimeWithoutGame() {}
    enum class Signal {None, Load, Save, Reset, Shutdown};
    enum class SaveStateStatus {NONE, LOADING, SAVING};
    enum class ResultStatus {Success, ShutdownRequested, ErrorSavestate};
    std::mutex signal_mutex;
    Signal current_signal=Signal::None,after_save=Signal::None;
    u32 signal_param=0,save_state_slot=0;
    u64 expected_save_state=0, state_generation=1;
    std::string m_chainloadpath;
    std::optional<int> m_mem_mode;
    SaveStateStatus save_state_request_status=SaveStateStatus::NONE, save_state_status=SaveStateStatus::NONE;
    std::chrono::steady_clock::time_point save_state_request_time;
    bool save_failed=false, changing_title=false;
    int writes=0;
    std::string status_details;
    struct {bool DoingInitialSetup(){return false;}} *app_loader=nullptr;
    struct Kernel{bool pending=true;Kernel* get(){return this;} Kernel* operator->(){return this;}
         bool AreAsyncOperationsPending(){return pending;}}kernel;
    struct {void WaitOnce(){}}frame_limiter;
    void SaveState(u32,u64){++writes;}
    bool ValidStateRequest(u32 slot, bool save){return slot==0 && save;}
    void Reset(){
        {
"""+part(src[src.index('void System::Shutdown('):],'            std::scoped_lock lock{signal_mutex};','        }\n        lle_modules.clear();')+"""
        }
        // Model successful publication after shutdown releases the signal lock.
"""+part(src,'        ++state_generation;', '    }\n    return status;')+"""
    }
"""+part(src,'bool System::SendSignal(', 'System::ResultStatus System::SingleStep').replace('bool System::','bool ').replace('u64 generation,', 'u64 generation=0,',1).replace('bool paused_save)', 'bool paused_save=false)',1)+"""
    ResultStatus step() {
        bool paused_save=false;
        ResultStatus status=ResultStatus::Success;
        save_failed=false;
"""+part(src,'    Signal signal{Signal::None};','    if (save_state_request_status == SaveStateStatus::LOADING')+part(src,'    } else if (save_state_request_status == SaveStateStatus::SAVING','    // All cores should have executed').replace('    } else if','    if',1)+r"""
        return ResultStatus::Success;
    }
};
int main() {
    using S=System::Signal;
    for (auto action:{S::None,S::Shutdown,S::Reset}) {
        System g;
        assert(g.SendSignal(S::Save,0,0));
        g.step();
        assert(g.HasPendingSave());
        if(action!=S::None)assert(g.SendSignal(action,0,0));
        g.kernel.pending=false;
        auto result=g.step();
        assert(g.writes==1 && !g.HasPendingSave() && !g.save_failed);
        assert(g.current_signal==action);
        auto follow=g.step();
        assert((follow==System::ResultStatus::ShutdownRequested)==(action==S::Shutdown));
        if(action!=S::None){
            assert(!g.SendSignal(S::Save,0,0,1));
            if (action==S::Reset) {
                assert(!g.changing_title && g.state_generation==2);
                assert(g.SendSignal(S::Save,0,0,2));
            } else {
                assert(g.changing_title && !g.SendSignal(S::Save,0,0));
            }
            for(bool timeout:{false,true}) {
                System h;
                assert(h.SendSignal(S::Save,0,0) && h.SendSignal(action,0,0));
                h.step();
                assert(h.HasPendingSave() && h.current_signal==action);
                h.kernel.pending=timeout;
                h.save_state_request_time-=std::chrono::seconds(6);
                auto done=h.step();
                assert((done==System::ResultStatus::ErrorSavestate)==timeout);
                assert(h.writes==!timeout && h.save_failed==timeout && !h.HasPendingSave());
                assert(h.current_signal==action);
            }
        }
        std::cout<<"action="<<(action==S::None?"control":action==S::Shutdown?"shutdown":"reset")
                 <<" writes="<<g.writes<<" pending="<<g.HasPendingSave()<<" failed="<<g.save_failed<<"\n";
    }
}
"""
save(o/'state.cpp',cpp)
subprocess.run([sys.executable,str(test/'session_waits.py'),str(o/'waitbase.cpp')],check=True)
w=read(o/'waitbase.cpp')
s=read(c/'hle/service/soc/soc_u.cpp')
vp=read(v/'vk_present_window.cpp')
holder='using u32=unsigned;\n'+part(read(c/'hle/service/soc/soc_u.h'),'struct SocketHolder {','private:')+'};\nint closed=0; int closesocket(SocketHolder::SOCKET fd){assert(fd==7);++closed;return 0;}\n'+part(s,'SocketHolder::Activity::~Activity()', 'static int SetNativeBlocking(')
w=w[:w.index('struct FontAtlasCache')].replace('struct SocketHolder {static constexpr int LostSocket=-1;};',holder).replace('bool IsCancelled(){','bool IsCancelled() const {').replace('constexpr int POLLOUT','constexpr int POLLIN=1,POLLOUT').replace('f->events==POLLOUT','(f->events==POLLOUT||f->events==POLLIN)')
w+=part(s,'static bool ReadCancelled(', '// POSIX allows').replace('SOC_U::','').replace('Kernel::HLERequestContext','Request')+r"""
int flips=0;
int SetNativeBlocking(SocketHolder::SOCKET,bool){++flips;return 0;}
"""+part(s,'template <class Read>\nauto SOC_U::ReadSocket(', 'void SOC_U::Accept(').replace('SOC_U::','').replace('Kernel::HLERequestContext','Request')+r"""
#include <vector>
constexpr int POLLNVAL=32;
struct Batch {
    int ret=0; u32 nfds=2;
    std::vector<std::shared_ptr<SocketHolder::Activity>> activities;
    struct Item {int revents=0;};
    Item platform_pollfd[2]{};
"""+part(s,'        void MarkClosed() {','    };')+r"""
};
#include <queue>
struct Waiter : Presentation {
    std::mutex free_mutex,queue_mutex;
    std::condition_variable free_cv;
    std::queue<int> free_queue;
    bool surface_lost=false;
    bool late_in_use[1]{true};
    int next_late_frame=0;
    void wait(int kind) {
        if(kind==0) {
"""+part(vp,'    // Wait for free presentation frames','    // Take the frame').replace('return nullptr;', 'return;')+r"""
        }else if(kind==1){
            std::unique_lock lock{queue_mutex};
"""+part(vp,'            if (!GpuFault::Wait(free_cv, lock, [this] { return !late_in_use','            if (Interrupted() || late_in_use[next_late_frame])')+r"""
        }else{
            std::unique_lock lock{queue_mutex};
"""+part(vp[vp.index('void PresentWindow::BindLate'):],'        if (!GpuFault::Wait(free_cv, lock, [this] { return !free_queue.empty() || surface_lost || Interrupted();', '        if (late_waits)')+r"""
        }
    }
    void release(){
        std::scoped_lock lock{queue_mutex,free_mutex};free_queue.push(1);closing=true;free_cv.notify_all();
    }
};
int main(){
    for(int i=0;i<3;++i) {
        AndroidSession::stop=false;
        Waiter hidden;
        hidden.is_main_window=false;
        hidden.emu_window.visible=false;
        hidden.wait(i);
        Waiter x;
        auto work=std::async(std::launch::async,[&]{x.wait(i);});
        assert(work.wait_for(20ms)==std::future_status::timeout);
        AndroidSession::stop=true;
        std::cout<<(i==0?"sync/free":i==1?"async/late":"async/bind")<<" still waiting 350ms after stop="<<(work.wait_for(350ms)==std::future_status::timeout)<<"\n";
        assert(work.wait_for(0ms)==std::future_status::ready);
        x.release();
        work.get();
    }
    Request req; SocketHolder holder{.socket_fd=7};
    AndroidSession::stop=false;
    int error=0;
    assert(ReadSocket(SocketHolder{},req,true,error,[]{assert(false);return 0;},false)==-1);
    assert(error==EBADF && !flips);
    assert(ReadSocket(holder,req,false,error,[]{return 4;},true)==4 && !flips);
    assert(ReadSocket(holder,req,false,error,[]{return 4;},false)==4 && flips==2);
    AndroidSession::stop=false;
    auto work=std::async(std::launch::async,[&]{return WaitForRead(holder,req);});
    assert(work.wait_for(20ms)==std::future_status::timeout);
    AndroidSession::stop=true;
    std::cout<<"WaitForRead still waiting 350ms after stop="<<(work.wait_for(350ms)==std::future_status::timeout)<<"\n";
    assert(work.wait_for(0ms)==std::future_status::ready);
    AndroidSession::stop=false;
    {
        SocketHolder live=holder;
        Batch batch;
        batch.activities={live.activity,live.activity};
        batch.platform_pollfd[1].revents=1;
        batch.ret=1;
        auto read=std::async(std::launch::async,[&]{return WaitForRead(live,req);});
        assert(read.wait_for(20ms)==std::future_status::timeout);
        assert(CloseSocket(holder)==0 && closed==0);
        holder=SocketHolder{.socket_fd=7};
        assert(read.wait_for(350ms)==std::future_status::ready && !read.get());
        assert(!holder.activity->closed && closed==0);
        batch.MarkClosed();
        batch.MarkClosed();
        assert(batch.ret==2 && batch.platform_pollfd[0].revents==POLLNVAL);
        assert(batch.platform_pollfd[1].revents==POLLNVAL);
    }
    assert(closed==1);
    assert(!work.get());
    req.cancelled=true;
    assert(!WaitForRead(holder,req));
    std::cout<<"PASS invalid descriptor, read modes, deferred close, poll and cancellation\n";
}
"""
save(o/'wait.cpp',w)
