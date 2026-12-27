"""Extract the production JNI loop decisions and stop handler into a C++20 host probe."""
from pathlib import Path
import sys

jni = Path(__file__).resolve().parents[3] / "src/android/app/src/main/jni"
native = (jni / "native.cpp").read_text(encoding="utf8")


def part(start, end):
    offset = native.index(start)
    return native[offset:native.index(end, offset)]


code = (jni / "launch_control.h").read_text(encoding="utf8").replace("#pragma once", "")
code += r"""
#include <cassert>
#include <future>
#include <iostream>
#include <string>
using jlong = long long;
using JNIEnv = void;
using jobject = void*;
std::mutex paused_mutex;
std::atomic_bool settings_requested{};
std::atomic<bool> pause_emulation{false};
std::condition_variable running_cv;
std::condition_variable_any surface_cv;
LaunchControl launches;
auto& stop_run = launches.stopped;
namespace Core { struct System {enum class ResultStatus {Success, ShutdownRequested, ErrorSavestate, ErrorCoreExceptionRaised};}; }
using R = Core::System::ResultStatus;
namespace GpuFault { bool Failed() {return false;} }
namespace InputManager {
struct Input { void DisableSensors(){} void EnableSensors(){} };
Input* NDKMotionHandler() {return nullptr;}
}
bool shown;
namespace Common::Hitches { void NotePaused(bool) {} }
std::promise<void> sleeping;
std::promise<void> saved;
std::atomic_bool pending{};
std::string events;
void SetPlayTimeRunning(int, bool running) {
    events += running ? 'T' : 't';
    if (!running) sleeping.set_value();
}
struct Window { void PollEvents() { events += 'W'; } } test_window;
auto* window = &test_window;
bool HandleCoreError(LaunchControl::Ticket, R, const std::string&) {shown=true; return false;}
#define LOG_ERROR(...)
"""
code += part("static void WakeStoppedLaunch()", "\n}\n") + "\n}\n"
code += part("void Java_org_citra_citra_1emu_NativeLibrary_unPauseEmulation(",
             "jboolean Java_org_citra_citra_1emu_NativeLibrary_isRunning(")
code += r"""
auto start() {return Java_org_citra_citra_1emu_NativeLibrary_prepareLaunch(nullptr,nullptr);}
void stop(jlong id) {Java_org_citra_citra_1emu_NativeLibrary_stopEmulation(nullptr,nullptr,id);}
struct Sim {
    jlong ticket;
    bool interrupt;
    R result;
    std::string details;
    int* saves = nullptr;
    void ApplySettings() {}
    Sim& DSP() {return *this;}
    void SetOutputPaused(bool paused) {events += paused ? 'm' : 'M';}
    void StartPerfInterval() {events += 'R';}
    bool SaveFailed() const {return saves && result == R::ErrorSavestate;}
    bool HasPendingSave() const {return pending || (saves && *saves == 0);}
    R RunLoop(bool tight, bool paused) {
        assert(tight);
        events += paused ? 'S' : 'F';
        if (pending.exchange(false)) {
            assert(paused);
            saved.set_value();
            return R::Success;
        }
        if (HasPendingSave()) ++*saves;
        if (interrupt) stop(ticket);
        return result;
    }
    const std::string& GetStatusDetails() {return details;}
};
void ApplyQueuedSettings(Sim& s){s.ApplySettings();}
R run(Sim system, int& diagnostic) {
    const auto ticket = system.ticket;
    const int program_id = 1;
"""
code += part("    bool suspended = false;", "\n    return Core::System::ResultStatus::Success;")
code += r"""
    return R::Success;
}
int main() {
    for (bool cancel : {false, true}) {
        const auto ticket = start();
        Java_org_citra_citra_1emu_NativeLibrary_pauseEmulation(nullptr, nullptr);
        assert(launches.Activate(ticket));
        events.clear();
        sleeping = {};
        auto parked = sleeping.get_future();
        auto worker = std::async(std::launch::async, [=] {
            int diagnostic = 0;
            return run({ticket, true, R::Success, ""}, diagnostic);
        });
        assert(parked.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        saved = {};
        auto complete = saved.get_future();
        {
            std::lock_guard lock(paused_mutex);
            pending = true;
        }
        running_cv.notify_one();
        assert(complete.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        assert(pause_emulation);
        if (cancel) stop(ticket);
        else Java_org_citra_citra_1emu_NativeLibrary_unPauseEmulation(nullptr, nullptr);
        assert(worker.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        assert(worker.get() == R::Success);
        // Mute, stop timer. Only resume polls the window, restarts timing and produces a frame.
        assert(events == (cancel ? "mtS" : "mtSWTRMF"));
    }
    const auto a=start(), b=start();
    stop(a);
    assert(launches.Activate(b));
    stop(a);
    assert(!stop_run);
    stop(b);
    assert(stop_run);
    for (bool interrupt : {false,true}) {
        for (bool restore : {false,true}) {
            const auto id=start();
            assert(launches.Activate(id));
            shown=false;
            int diagnostic=0;
            run({id,interrupt,R::ErrorCoreExceptionRaised,restore?"SaveFix1:restore_failed":"fatal"},diagnostic);
            assert(diagnostic==(restore?1101:1102) && shown==!interrupt);
        }
    }
    const auto id=start();
    assert(launches.Activate(id));
    shown=false;
    int clean=0;
    run({id,true,R::Success,""},clean);
    assert(!shown && clean==0);
    int saves = 0;
    sleeping = {};
    pause_emulation = true;
    run({id,false,R::Success,"",&saves},clean);
    assert(saves == 1 && !shown && clean == 0);
    for (auto detail : {"disk full", "replace failed", "async timeout"}) {
        int attempted=0, notice=0;
        sleeping = {};
        const auto result=run({id,false,R::ErrorSavestate,detail,&attempted},notice);
        assert(result==R::ErrorSavestate && attempted==1 && !shown && notice==1103);
    }
    const auto loading=start();
    assert(launches.Activate(loading));
    pause_emulation=false;
    run({loading,true,R::ErrorSavestate,"load failed"},clean);
    assert(!shown && clean==0);
    std::cout<<"JNI delayed stop, restore/core failure concurrent with stop, ordinary cancellation OK\n";
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf8")
