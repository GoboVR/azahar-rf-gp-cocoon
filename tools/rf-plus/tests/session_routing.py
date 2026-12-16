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
bool HandleCoreError(LaunchControl::Ticket, R, const std::string&) {shown=true; return false;}
#define LOG_ERROR(...)
"""
code += part("static void WakeStoppedLaunch()", "\n}\n") + "\n}\n"
code += part("void Java_org_citra_citra_1emu_NativeLibrary_stopEmulation(",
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
    bool SaveFailed() const {return saves && result == R::ErrorSavestate;}
    bool HasPendingSave() const {return saves && *saves == 0;}
    R RunLoop() {
        if (HasPendingSave()) ++*saves;
        if (interrupt) stop(ticket);
        return result;
    }
    const std::string& GetStatusDetails() {return details;}
};
void ApplyQueuedSettings(Sim& s){s.ApplySettings();}
R run(Sim system, int& diagnostic) {
    const auto ticket = system.ticket;
"""
code += part("    while (!stop_run || system.HasPendingSave()) {", "        } else {\n            // Ensure no audio")
code += r"""
        }
    }
    return R::Success;
}
int main() {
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
    pause_emulation = true;
    run({id,false,R::Success,"",&saves},clean);
    assert(saves == 1 && !shown && clean == 0);
    for (auto detail : {"disk full", "replace failed", "async timeout"}) {
        int attempted=0, notice=0;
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
