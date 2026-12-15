"""Generate a standalone C++20 test with the Android factory accessors and JNI event bodies."""
from pathlib import Path
import sys

jni = Path(__file__).resolve().parents[3] / 'src/android/app/src/main/jni'
manager = (jni / 'input_manager.cpp').read_text(encoding='utf8')
native = (jni / 'native.cpp').read_text(encoding='utf8')


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2] + '\n'


code = r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>

using jboolean = bool;
using jint = int;
using jfloat = float;
using jobject = void*;
using jstring = void*;
using JNIEnv = void;
constexpr bool JNI_FALSE = false;
std::atomic<bool> stop_run{false};

namespace Input {
struct ButtonDevice {};
struct AnalogDevice {};
struct MotionDevice {};
template<class T, class F> void RegisterFactory(const char*, F) {}
template<class T> void UnregisterFactory(const char*) {}
}

namespace InputManager {
struct ButtonFactory {
    std::atomic<int> presses{0};
    bool PressKey(int) { ++presses; return true; }
    bool ReleaseKey(int) { return true; }
    bool AnalogButtonEvent(int, float) { return true; }
};
struct AnalogFactory { bool MoveJoystick(int, float, float) { return true; } };
struct NDKMotionFactory {};
"""
code += manager[manager.index('static std::mutex factory_mutex;'):manager.index('// Button Handler')]
for signature in ['std::shared_ptr<ButtonFactory> ButtonHandler()',
                  'std::shared_ptr<AnalogFactory> AnalogHandler()',
                  'std::shared_ptr<NDKMotionFactory> NDKMotionHandler()',
                  'void Init()', 'void Shutdown()']:
    code += function(manager, signature)
code += '}\n'
for event in ['onGamePadEvent', 'onGamePadMoveEvent', 'onGamePadAxisEvent']:
    prefix = 'Java_org_citra_citra_1emu_NativeLibrary_'
    code += function(native, 'jboolean ' + prefix + event + '(').replace(prefix, '')

code += r"""
using namespace InputManager;

void checkEvents(bool expected) {
    assert(onGamePadEvent(nullptr,nullptr,nullptr,700,1) == expected);
    assert(onGamePadEvent(nullptr,nullptr,nullptr,700,0) == expected);
    assert(onGamePadMoveEvent(nullptr,nullptr,nullptr,713,1,1) == expected);
    assert(onGamePadAxisEvent(nullptr,nullptr,nullptr,17,1) == expected);
}

int main() {
    checkEvents(false);
    Init();
    checkEvents(true);
    stop_run = true;
    checkEvents(false);
    stop_run = false;
    auto inFlight = ButtonHandler();
    std::weak_ptr<ButtonFactory> old = inFlight;
    Shutdown();
    checkEvents(false);
    Init();
    assert(inFlight->PressKey(700) && ButtonHandler()->presses == 0);
    inFlight.reset();
    assert(old.expired());
    std::atomic<bool> done{false};
    std::atomic<int> calls{0};
    std::thread events([&] {
        while (!done) {
            onGamePadEvent(nullptr,nullptr,nullptr,700,1);
            onGamePadMoveEvent(nullptr,nullptr,nullptr,713,0,0);
            onGamePadAxisEvent(nullptr,nullptr,nullptr,17,0);
            auto motion = NDKMotionHandler();
            ++calls;
        }
    });
    while (calls == 0) std::this_thread::yield();
    for (int i = 0; i < 10000; ++i) {
        Shutdown();
        checkEvents(false);
        Init();
        checkEvents(true);
    }
    done = true;
    events.join();
    Shutdown();
    checkEvents(false);
    std::cout << "Input lifetime: 10000 shutdown/restart cycles, " << calls
              << " concurrent batches, stopped and stale callbacks OK\n";
}
"""
Path(sys.argv[1]).write_text(code, encoding='utf8')
