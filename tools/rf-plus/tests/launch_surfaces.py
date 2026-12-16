"""Extract the Android startup callback path for a C++20 host regression test."""
from pathlib import Path
import sys

jni = Path(__file__).resolve().parents[3] / "src/android/app/src/main/jni"
native = (jni / "native.cpp").read_text(encoding="utf8")


def part(start, end):
    offset = native.index(start)
    return native[offset:native.index(end, offset)]


code = "\n".join((jni / name).read_text(encoding="utf8").replace("#pragma once", "")
                 for name in ("launch_control.h", "launch_surfaces.h"))
code += r"""
#include <cassert>
#include <iostream>
#include <future>
#include <thread>
#include <functional>
#include <optional>
namespace AndroidSession {
bool Stopped();
bool PresentationInterrupted();
void RequestSettingsUpdate(bool);
bool BeginSecondaryCreation();
void EndSecondaryCreation();
}
std::optional<bool> pending_portrait;
bool creating_secondary{};
std::atomic_bool settings_requested{}, apply_services{};

using namespace std::chrono_literals;
struct ANativeWindow {
    int refs{};
    int changes{};
};
using JNIEnv = void;
using jobject = ANativeWindow*;
using jboolean = bool;
auto* ANativeWindow_fromSurface(JNIEnv*, jobject w) { ++w->refs; return w; }
void ANativeWindow_release(ANativeWindow* w) { assert(w->refs > 0); --w->refs; }
#define LOG_WARNING(...)
struct EmuWindow_Android {
    ANativeWindow* active{};
    bool visible{};
    std::function<void()> during_apply;
    bool OnSurfaceChanged(ANativeWindow* w) {
        assert(!active || active->refs > 0);
        assert(!w || w->refs > 0);
        if (during_apply) std::exchange(during_apply, {})();
        active = w;
        if (w) ++w->changes;
        return true;
    }
    void SetVisible(bool shown) { visible = shown; }
};
namespace Core {
struct System {
    static System& GetInstance() {static System system; return system;}
    bool powered = true;
    int layouts{};
    bool IsPoweredOn() const {return powered;}
    void UpdateCurrentFramebufferLayout(bool) {assert(powered); ++layouts;}
    auto& GPU() {return *this;}
    auto& Renderer() {return *this;}
    int notifications[2]{};
    void NotifySurfaceChanged(bool second) { ++notifications[second]; }
};
}
LaunchControl launches;
auto& stop_run = launches.stopped;
struct LaunchCancelled {};
std::recursive_mutex surface_mutex;
std::mutex touch_mutex;
std::condition_variable_any surface_cv;
auto window = std::make_unique<EmuWindow_Android>();
auto secondary_window = std::make_unique<EmuWindow_Android>();
"""
code += part("using Surfaces =", "enum class CompressionStatus")
code += part("static void ApplySurfaces(", "static void TryShutdown()")
code += part("static void ReplaceSurface(", "jint JNICALL Java_org_citra_citra_1emu_NativeLibrary_initializeGpuDriver")
code += r"""
int main() {
    ANativeWindow a, b, c, d, e;
    auto ticket = launches.Interrupt();
    auto show = [](bool yes) {
        Java_org_citra_citra_1emu_NativeLibrary_secondaryDisplayShown(nullptr, nullptr, yes);
    };
    ReplaceSurface(nullptr, &a, false);
    ReplaceSurface(nullptr, &b, true);
    attached = surfaces.Take();
    window->active = &a;
    secondary_window->active = &b;
    auto& notices = Core::System::GetInstance().notifications;
    // Simulate a worker stalled in services, with the UI replacing both windows.
    std::promise<void> started;
    auto loading = std::async(std::launch::async, [&] {
        started.set_value();
        std::this_thread::sleep_for(5500ms);
        RefreshLaunchSurfaces(ticket, false);
    });
    started.get_future().wait();
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000; ++i) {
        ReplaceSurface(nullptr, &c, false);
        ReplaceSurface(nullptr, &d, true);
        show(false);
    }
    assert(loading.wait_for(0s) == std::future_status::timeout);
    assert(a.refs == 1 && b.refs == 1 && c.refs == 1 && d.refs == 1);
    assert(!c.changes && !d.changes);
    auto elapsed = std::chrono::steady_clock::now() - begin;
    assert(elapsed < 1s);
    loading.get();
    assert(!a.refs && !b.refs && c.changes == 1 && d.changes == 1);
    assert(!notices[0] && !notices[1] && !secondary_window->visible);
    // Release during renderer creation and replace once more during publication.
    ReplaceSurface(nullptr, nullptr, true);
    ReplaceSurface(nullptr, &a, false);
    window->during_apply = [&] {
        auto ui = std::async(std::launch::async, [&] { ReplaceSurface(nullptr, &e, false); });
        assert(ui.wait_for(1s) == std::future_status::ready);
        ui.get();
    };
    RefreshLaunchSurfaces(ticket, true);
    assert(!surfaces.detached && window->active == &e && !a.refs && !d.refs);
    assert(notices[0] == 2 && !notices[1] && !secondary_window->visible);
    show(true);
    assert(!secondary_window->visible);
    ReplaceSurface(nullptr, &b, true);
    assert(secondary_window->visible && notices[1] == 1);
    ReplaceSurface(nullptr, &e, false);
    assert(e.changes == 2 && e.refs == 1);
    auto& core = Core::System::GetInstance();
    DetachWindows();
    core.powered = false;
    ReplaceSurface(nullptr, &c, false);
    ReplaceSurface(nullptr, &d, true);
    pending_portrait = false;
    PublishWindowChanges();
    assert(e.refs && b.refs && !core.layouts);
    assert(notices[0] == 3 && notices[1] == 1);
    core.powered = true;
    RefreshLaunchSurfaces(ticket, true);
    assert(notices[0] == 4 && notices[1] == 2 && core.layouts == 1);
    assert(window->active == &c && secondary_window->active == &d && !e.refs && !b.refs);
    assert(AndroidSession::BeginSecondaryCreation());
    auto churn = std::async(std::launch::async, [&] {
        ReplaceSurface(nullptr, nullptr, true);
        ReplaceSurface(nullptr, &b, true);
        ReplaceSurface(nullptr, &a, false);
    });
    assert(churn.wait_for(1s) == std::future_status::ready);
    churn.get();
    assert(c.refs && d.refs && secondary_window->active == &d);
    AndroidSession::EndSecondaryCreation();
    assert(notices[0] == 5 && notices[1] == 3 && !c.refs && !d.refs);
    assert(window->active == &a && secondary_window->active == &b);
    assert(AndroidSession::BeginSecondaryCreation());
    ReplaceSurface(nullptr, nullptr, true);
    AndroidSession::EndSecondaryCreation();
    assert(!secondary_window->visible && !b.refs && !AndroidSession::BeginSecondaryCreation());
    // Stop a launch waiting for its main surface. Never publish or activate it.
    surfaces.detached = true;
    ReplaceSurface(nullptr, nullptr, false);
    ReplaceSurface(nullptr, nullptr, true);
    auto wait = std::async(std::launch::async, [&] {
        try { RefreshLaunchSurfaces(ticket, true); }
        catch (const LaunchCancelled&) { return true; }
        return false;
    });
    assert(wait.wait_for(30ms) == std::future_status::timeout);
    assert(launches.Cancel(ticket));
    surface_cv.notify_all();
    assert(wait.wait_for(1s) == std::future_status::ready && wait.get());
    assert(surfaces.detached && !launches.Activate(ticket));
    attached = {};
    assert(!a.refs && !b.refs && !c.refs && !d.refs && !e.refs);
    std::cout << "5500 ms stalled worker, 3000 mock UI events in "
              << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
              << " us; reference, replacement, late publication and cancellation checks passed\n";
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf8")
