"""Generate a C++20 host regression test. Run with assertions enabled, -pthread on Linux."""
import sys
from pathlib import Path

src = Path(__file__).resolve().parents[3] / "src"
vk = src / "video_core/renderer_vulkan"


def extract(file, prefix, end="\n}"):
    source = (vk / file).read_text(encoding="utf8")
    start = source.index(prefix)
    return source[start:source.index(end, start) + len(end)] + "\n"


code = (src / "common/gpu_fault.h").read_text(encoding="utf8").replace(
    "#pragma once", "").replace('#include "common/logging/log.h"', '#define LOG_CRITICAL(...) ((void)0)')
code += r"""
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#define LOG_ERROR(...) ((void)0)
using u32 = unsigned int;
using namespace std::chrono_literals;
struct Worker {
    int done{};
    template<class F> void QueueWork(F f) { f(); ++done; }
};
namespace vk {
using ShaderModule = int;
using SystemError = std::system_error;
enum class Result {eErrorDeviceLost=-4, eErrorOutOfHostMemory=-1, eErrorOutOfDeviceMemory=-2};
struct ShaderModuleCreateInfo { size_t codeSize; const u32* pCode; };
int calls{};
struct Device {
    int failure{};
    int createShaderModule(ShaderModuleCreateInfo info) const {
        ++calls;
        assert(info.pCode && info.codeSize >= 20);
        if (failure) throw SystemError(failure, std::generic_category());
        return 42;
    }
};
}
namespace FileUtil {
std::map<std::string, std::string> files;
bool atomic{};
unsigned failures{}, attempts{};
bool CanAtomicRename() { return atomic; }
bool Exists(std::string name) {return files.contains(name);}
bool Delete(std::string name) {return files.erase(name) == 1;}
bool Rename(std::string from, std::string to) {
    if ((failures & (1u << attempts++)) || (!atomic && Exists(to)) || !Exists(from)) return false;
    files[to]=files.at(from);
    return Delete(from);
}
void setup(unsigned mask) {
    attempts=0;
    failures=mask;
    files={{"cache","old"},{"tmp","new"}};
}
}
"""
code += extract("vk_graphics_pipeline.h", "struct AsyncHandle {", "\n};")
for prefix in ("CompileSPV", "CompileRequiredSPV"):
    code += extract("vk_shader_util.cpp", "vk::ShaderModule " + prefix + "(")
for prefix in ("RecoverDriverFile", "PublishDriverFile"):
    code += extract("vk_pipeline_cache.cpp", "bool " + prefix + "(")
code += r"""
int main() {
    using namespace GpuFault;
    Worker queue;
    AsyncHandle handle;
    std::atomic_bool cancelled{};
    std::thread waiting([&] {
        try {handle.WaitDone();} catch (const Cancelled&) {cancelled=true;}
    });
    std::this_thread::sleep_for(130ms);
    assert(!cancelled && !Failed());
    QueueWork(queue,"test",[]{throw std::bad_alloc();});
    QueueWork(queue,"test",[]{throw std::logic_error("second");});
    for(int i=0;i<200 && !cancelled;++i) std::this_thread::sleep_for(10ms);
    assert(cancelled && !handle.IsDone() && queue.done==2 && reason==Reason::HostMemory);
    waiting.join();
    reason=Reason::None;
    QueueWork(queue,"test",[]{throw std::logic_error("first");});
    assert(reason==Reason::Runtime);
    reason=Reason::None;
    QueueWork(queue,"test",[&]{handle.MarkDone();});
    handle.WaitDone();
    assert(!Failed() && queue.done==4);
    u32 words[]={0x07230203u,0x10000,0,1,0};
    assert(!CompileSPV({},{}));
    assert(!CompileSPV({words,4},{}));
    words[0]=0;
    assert(!CompileSPV(words,{}));
    assert(!Failed() && vk::calls==0);
    QueueWork(queue,"test",[&]{CompileRequiredSPV(words,{});});
    assert(reason==Reason::Driver && vk::calls==0);
    reason=Reason::None;
    words[0]=0x07230203u;
    assert(CompileRequiredSPV(words,{})==42);
    assert(!CompileSPV(words,{-99}) && !Failed());
    for(int result : {-4,-1,-2}) {
        reason=Reason::None;
        QueueWork(queue,"test",[&]{CompileSPV(words,{result});});
        assert(reason==(result==-4 ? Reason::Device : Reason::Capacity));
    }
    using namespace FileUtil;
    for(bool mode : {true,false}) {
        FileUtil::atomic=mode;
        setup(0);
        assert(PublishDriverFile("cache","tmp") && files.at("cache")=="new" && files.size()==1);
        setup(1);
        assert(!PublishDriverFile("cache","tmp") && files.at("cache")=="old");
    }
    setup(2);
    assert(!PublishDriverFile("cache","tmp") && files.at("cache")=="old");
    setup(2|4);
    assert(!PublishDriverFile("cache","tmp") && files.at("cache.bak")=="old" && !Exists("cache"));
    assert(RecoverDriverFile("cache") && files.at("cache")=="old");
    std::puts("Stability3 OK: worker failures, cancellation, SPIR-V, device errors, cache rollback");
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf8")
