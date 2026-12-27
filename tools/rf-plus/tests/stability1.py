"""Extract the Android native entry points. Use in-memory files and a mock uninstall backend."""
from pathlib import Path
import sys

src = Path(__file__).resolve().parents[3] / 'src'
source = (src / 'android/app/src/main/jni/native.cpp').read_text(encoding='utf8')
storage = (src / 'common/app_storage.h').read_text(encoding='utf8')
prefix = 'Java_org_citra_citra_1emu_NativeLibrary_'

def method(name):
    start = source.index("jboolean " + prefix + name + "(")
    return source[start:source.index("\n}", start)+2].replace(prefix, '') + "\n"

test = r'''
#include <cassert>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#define FMT_HEADER_ONLY
#include <fmt/format.h>
using u64 = uint64_t;
using jlong = int64_t;
using jint = int;
using jobject = void*;
using JNIEnv = void;
using jboolean = bool;
#define JNI_FALSE false
#define LOG_ERROR(...)
#define DIR_SEP "/"
std::mutex title_gate, publication_gate;
std::atomic_uint game_requests{};
std::string cia_journal = "txn";
bool cia_recovery_needed{}, unresolved{};
int removals{};
namespace Service::FS { enum class MediaType { SDMC }; }
namespace Service::AM {
struct InstallTransaction {
    static bool Pending(std::string) {return unresolved;}
};
struct Result { bool IsError() const {return false;} };
Result UninstallProgram(Service::FS::MediaType, u64) {++removals; return {};}
}
namespace FileUtil {
enum class UserPath { ShaderDir, CacheDir, ConfigDir };
std::set<std::string> files;
std::string fault;
bool Delete(const std::string& path) {
    if(path==fault) return false;
    files.erase(path);
    return true;
}
bool Exists(const std::string& path) {return path.ends_with("/pipeline");}
std::string GetUserPath(UserPath) {return {};}
template<class F> bool ForeachDirectoryEntry(void*, const std::string& dir, F callback) {
    const auto snapshot=files;
    for (const auto& path:snapshot)
        if(path.starts_with(dir+"/")) callback(nullptr,dir,path.substr(dir.size()+1));
    return true;
}
}
''' + storage[storage.index('namespace AppStorage {'):] + method('uninstallTitle') + method('deleteVulkanShaderCache') + r'''
int main(){
    const auto uninstall=[] {return uninstallTitle(nullptr,nullptr,1,0);};
    const auto clear=[] {return deleteVulkanShaderCache(nullptr,nullptr,1);};
    const std::string stem="vulkan/transferable/0000000000000001_";
    const std::set<std::string> others={"vulkan/transferable/0000000000000002_vs.vkch",
        "vulkan/pipeline/0000000000000002-legacy.bin",stem+"other.vkch"};
    auto& files=FileUtil::files;
    files=others;
    for(auto type:{"vs","gs","fs","pl"})
        for(auto ext:{".vkch",".vkch.bad",".vkch.bak","_temp.vkch"}) files.insert(stem+type+ext);
    files.insert("vulkan/pipeline/0000000000000001-key.bin");
    const auto before=files;
    {
        std::unique_lock active(title_gate);
        std::thread second([&] {assert(!uninstall() && !clear());});
        second.join();
    }
    ++game_requests;
    assert(!uninstall() && !clear());
    --game_requests;
    unresolved=true; assert(!uninstall()); unresolved=false;
    cia_recovery_needed=true; assert(!uninstall()); cia_recovery_needed=false;
    assert(!removals && files==before && uninstall() && removals==1);
    FileUtil::fault=stem+"vs.vkch.bak";
    assert(!clear() && files.contains(stem+"vs.vkch"));
    FileUtil::fault.clear();
    assert(clear() && clear() && files==others);
    AppStorage::profile = "solo";
    assert(AppStorage::ConfigDir()=="solo/" && AppStorage::JitDir()=="jit.solo/");
    files=before;
    files.insert("vulkan.solo/transferable/0000000000000001_vs.vkch");
    files.insert("vulkan.solo/pipeline/0000000000000001-key.bin");
    assert(clear() && files==before);
    fmt::print("PASS title lock, pending recovery, reset sidecars, partial failure and other titles intact\n");
}
'''
Path(sys.argv[1]).write_text(test,encoding='utf8')
