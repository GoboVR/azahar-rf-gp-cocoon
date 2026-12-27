# Licensed under GPLv3 or any later version
"""Generate a standalone desktop test with the production stream decoder and state I/O."""
from pathlib import Path
import sys

src = Path(__file__).resolve().parents[3] / "src"
header = (src / "common/zstd_compression.h").read_text(encoding="utf8")
stream = (src / "common/zstd_compression.cpp").read_text(encoding="utf8")
operations = (src / "core/savestate_io.h").read_text(encoding="utf8")
core = (src / "core/core.cpp").read_text(encoding="utf8")

code = r"""
#include <zstd.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
#include <unordered_set>
using u8 = unsigned char;
using u32 = unsigned;
using u64 = std::uint64_t;
using Bytes = std::vector<u8>;
#define LOG_WARNING(...)
#define LOG_ERROR(...)
namespace Common::Compression {
"""
code += header[header.index("struct CompressedState"):header.index("/**", header.index("struct CompressedState"))]
code += stream[stream.index("CompressedState CompressState"):stream.index("std::size_t GetDecompressedSize")]
code += header[header.index("class ZstdIStreamBuf final"):].split("} // namespace Common::Compression")[0]
code += stream[stream.index("struct ZstdIStreamBuf::Impl"):].split("} // namespace Common::Compression")[0]
code += r"""
}
namespace FileUtil {
const std::string slot = "000000000000002A.01.cst";
const std::string tmp = slot + ".gp-tmp", bak = slot + ".gp-bak";
std::map<std::string, Bytes> disk;
std::string fault;
bool atomic;
int probes=0, listings=0;
std::size_t bytes_read=0;
enum class UserPath {StatesDir};
std::string GetUserPath(UserPath){return "";}
std::string GetFilename(const std::string& p){return p;}
template <typename Callback>
bool ForeachDirectoryEntry(void*, const std::string& dir, Callback call) {
    ++listings;
    if (fault=="enumerate") return false;
    std::uint64_t count=0;
    for(const auto& [name,_]:disk) if (!call(&count,dir,name)) return false;
    return true;
}
struct Exit {};
bool Exists(const std::string& p) { ++probes; return disk.count(p) != 0; }
bool Delete(const std::string& p) {
    assert(p != slot);
    if (fault == "delete-failure") return false;
    if (fault == "delete-noop") return true;
    if (p == bak && fault == "cleanup") return false;
    return disk.erase(p) != 0;
}
bool Rename(const std::string& from, const std::string& to) {
    if (!Exists(from) || (!atomic && Exists(to))) return false;
    if ((to == bak && fault == "backup") ||
        (from == tmp && (fault == "promote" || fault == "rollback")) ||
        ((from == bak || from == slot+".gp-prev") && fault == "rollback")) return false;
    disk[to] = disk.at(from);
    disk.erase(from);
    if (to == slot && from == tmp && fault == "bad-target") disk[to].back() ^= 1;
    if ((to == bak && fault == "exit-backup") ||
        (from == tmp && fault == "exit-promote")) throw Exit{};
    return true;
}
bool CanAtomicRename() { return atomic; }
bool SyncDirectory(const std::string&) { return true; }
std::string GetParentPath(const std::string&) { return "."; }
struct IOFile {
    std::string p;
    std::size_t pos{};
    bool good;
    IOFile(std::string path, const char* mode) : p(path), good(Exists(path)) {
        if (mode[0]=='w') {
            assert(p == tmp);
            good = fault != "open";
            if (good) disk[p].clear();
        }
    }
    operator bool() const { return good; }
    bool IsGood() const { return good; }
    bool Sync() { return fault != "sync"; }
    bool Close() { return fault != "close"; }
    bool Seek(std::size_t n, int origin) {
        assert(origin == SEEK_SET);
        pos = n;
        return fault != "seek";
    }
    std::size_t Tell() const { return pos; }
    std::size_t GetSize() const { return disk.at(p).size(); }
    std::size_t WriteBytes(const u8* data, std::size_t n) {
        if (fault == "short" && pos != 0) --n;
        disk[p].insert(disk[p].end(), data, data+n);
        if (fault == "corrupt") disk[p].back() ^= 1;
        if (fault == "exit-stage" && pos != 0) throw Exit{};
        pos += n;
        return n;
    }
    std::size_t ReadBytes(void* data, std::size_t n) {
        if (fault == "read" || (fault == "verify-target" && p == slot)) {
            good = false;
            return 0;
        }
        n = std::min(n, GetSize()-pos);
        if (n) std::memcpy(data, disk.at(p).data()+pos, n);
        bytes_read+=n;
        pos += n;
        return n;
    }
};
}
"""
code += operations[operations.index("namespace Core::StateIO {"):]
code += r"""
using namespace FileUtil;
using namespace Core::StateIO;
Bytes pack(const Bytes& raw, bool checksum) {
    Bytes out(ZSTD_compressBound(raw.size()));
    auto ctx=ZSTD_createCCtx();
    assert(ctx);
    ZSTD_CCtx_setParameter(ctx,ZSTD_c_checksumFlag,checksum);
    auto n=ZSTD_compress2(ctx,out.data(),out.size(),raw.data(),raw.size());
    assert(!ZSTD_isError(n));
    out.resize(n);
    ZSTD_freeCCtx(ctx);
    return out;
}
Bytes header(256, 0);
Bytes fileWith(const Bytes& data) {
    Bytes file = header;
    file.insert(file.end(),data.begin(),data.end());
    return file;
}
void verify(const std::string& path) {
    IOFile f(path,"rb");
    Bytes prefix(header.size());
    if (f.ReadBytes(prefix.data(),prefix.size())!=prefix.size()) {
        throw std::runtime_error("header short read");
    }
    auto payload=Preflight(f,header.size());
    assert(f.Tell()==(payload.empty()?header.size():f.GetSize()));
}
int main(){
    std::mt19937 rng(47);
    int controls=0, rejects=0, writes=0;
    for (bool checksum : {false,true}) {
        for (int size : {1024,131071,131072,131073,262144,2097243,9437184}) {
            Bytes raw(size);
            for(auto& b:raw) b=rng();
            const auto data=pack(raw,checksum);
            if (checksum) {
                const auto compressed=Common::Compression::CompressState(raw);
                assert(compressed.size==data.size() &&
                       std::memcmp(compressed.data.get(),data.data(),data.size())==0);
            }
            disk[slot]=fileWith(data);
            verify(slot);
            IOFile f(slot,"rb");
            f.Seek(header.size(),SEEK_SET);
            bytes_read=0;
            PayloadInfo info;
            auto cached=Preflight(f,header.size(),&info);
            assert(info.size==disk[slot].size());
            assert(std::equal(info.tail.begin(),info.tail.end(),data.end()-4));
            assert(cached.empty()==(data.size()>8*1024*1024));
            auto reader=OpenPayload(f,cached);
            reader.RequireSingleFrame();
            Bytes decoded(size);
            assert(reader.sgetn(reinterpret_cast<char*>(decoded.data()),size)==size);
            assert(reader.sgetc()==std::char_traits<char>::eof() && decoded==raw);
            assert(bytes_read==data.size()*(cached.empty()?2:1));
            ++controls;
            for (auto test : {"middle","trailer","checksum","seek","read","magic","extra-frame","tail-byte"}) {
                fault=test;
                if (fault=="checksum" && !checksum) continue;
                auto bad=data;
                if (fault=="middle") bad.resize(bad.size()/2);
                if (fault=="trailer") bad.pop_back();
                if (fault=="checksum") bad.back()^=1;
                if (fault=="magic") bad[0]^=1;
                if (fault=="extra-frame") {
                    auto extra=pack(Bytes(29,3),true);
                    bad.insert(bad.end(),extra.begin(),extra.end());
                }
                if (fault=="tail-byte") bad.push_back(0);
                disk[slot]=fileWith(bad);
                if (fault=="seek" && data.size()<=8*1024*1024) {
                    // A cached restore never asks the provider for a second seek.
                    verify(slot);
                    fault.clear();
                    continue;
                }
                try {
                    verify(slot);
                    std::cerr<<"unexpected pass "<<size<<" "<<fault<<"\n";
                    assert(false);
                }
                catch(const std::runtime_error&) { ++rejects; }
                fault.clear();
            }
        }
    }
    auto old=fileWith(pack(Bytes(50000,3),false));
    auto data=pack(Bytes(260000,5),true);
    auto fresh=fileWith(data);
    for (bool useAtomic : {false,true}) {
        atomic=useAtomic;
        for (auto test : {"ok","open","short","sync","close","corrupt","read","promote",
                          "exit-stage","exit-promote","backup","exit-backup","rollback",
                          "cleanup","verify-target","bad-target"}) {
            fault=test;
            if (atomic && (fault=="backup" || fault=="exit-backup" || fault=="rollback" ||
                           fault=="cleanup" || fault=="verify-target" || fault=="bad-target")) continue;
            disk={{slot,old},{"unrelated",old}};
            bool done=false;
            try { Commit(slot,header,data,[]{return Exists(slot);}); done=true; }
            catch(const Exit&) {}
            catch(const std::runtime_error&) {}
            assert(done==(fault=="ok" || fault=="cleanup"));
            assert(disk.at("unrelated")==old);
            auto expected=(done || fault=="exit-promote") ? fresh : old;
            auto live=Exists(slot)?slot:bak;
            assert(disk.at(live)==expected);
            fault.clear();
            verify(live);
            const bool retained=Exists(bak);
            Commit(slot,header,data,[]{return Exists(slot);});
            assert(disk.at(slot)==fresh && !Exists(tmp));
            assert(Exists(bak)==retained && (!retained || disk.at(bak)==old));
            ++writes;
        }
        fault.clear();
        disk.clear();
        Commit(slot,header,data,[]{return Exists(slot);});
        assert(disk.at(slot)==fresh);
        ++writes;
    }
    const auto prev=slot+".gp-prev";
    for (bool useAtomic : {false,true}) {
        atomic=useAtomic;
        for (auto test : {"open","short","sync","close","corrupt","read","promote","ok"}) {
            disk={{slot,fileWith(pack(Bytes{0},true))},{bak,old}};
            fault=test;
            bool saved=false;
            try { Commit(slot,header,data,[]{return Exists(slot);}); saved=true; } catch(const std::runtime_error&) {}
            assert(saved==(fault=="ok"));
            assert(disk.at(bak)==old);
            ++writes;
        }
    }
    atomic=false;
    fault.clear();
    disk={{slot,fresh},{bak,old},{prev,old}};
    try { Commit(slot,header,data,[]{return Exists(slot);}); assert(false); } catch(const std::runtime_error&) {}
    assert(disk.at(bak)==old && disk.at(prev)==old && disk.at(slot)==fresh);
    ++writes;
    disk={{slot,fresh},{bak,old}};
    fault="rollback";
    try { Commit(slot,header,data,[]{return Exists(slot);}); assert(false); } catch(const std::runtime_error&) {}
    assert(disk.at(bak)==old && disk.at(prev)==fresh && !Exists(slot));
    ++writes;
    fault.clear();
    std::cout<<controls<<" payload round trips, "<<rejects<<" preflight rejections, "
             <<writes<<" commit/restart cases, unresolved backup preserved\n";
"""
code += r"""
    struct System {
        enum class Signal {None, Load, Save, Shutdown, Reset};
        enum class SaveStateStatus {NONE, LOADING, SAVING};

        std::mutex signal_mutex;
        std::atomic_bool has_pending_signal{};
        bool save_requested_paused{};
        Signal current_signal=Signal::None,after_save=Signal::None;
        bool changing_title=false;
        u32 signal_param=0;
        u64 expected_save_state=0, state_generation=2;
        SaveStateStatus save_state_request_status=SaveStateStatus::NONE;
"""
signals = core[core.index("bool System::SendSignal("):core.index("bool System::HasPendingSave(")]
signals = signals.replace("bool paused_save)", "bool paused_save=false)", 1)
code += signals.replace("bool System::", "bool ").replace(
    "u64 expected_state, u64 generation", "u64 expected_state=0, u64 generation=0", 1)
code += r"""
    // Stop can clear the UI pause before RunLoop claims a queued save. With pending
    // IPC, test the actual claim and early error path before any guest instruction.
    void CheckBusySave(bool paused_save, bool expect_error) {
        enum class ResultStatus {Success, ErrorSavestate, Stepped};
        std::string status_details;
        bool save_failed = false;
        const auto save_state_request_time = std::chrono::steady_clock::now();
        const auto step = [&] {
"""
code += core[core.index("    Signal signal{Signal::None};"):core.index("    switch (signal) {")]
code += "    if (false) {\n" + core[core.index("    } else if (save_state_request_status != SaveStateStatus::NONE &&"):core.index("    if (run_ahead.IsBoundaryPending())")]
code += r"""
            return ResultStatus::Stepped;
        };
        assert(step() == (expect_error ? ResultStatus::ErrorSavestate : ResultStatus::Stepped));
        assert(save_failed == expect_error);
        if (expect_error) {
            assert(status_details == "SaveFix4:paused_busy");
            assert(save_state_request_status == SaveStateStatus::NONE);
        }
        save_state_request_status = SaveStateStatus::NONE;
    }
"""
code += r"""
    } system;
    using Signal = System::Signal;
    bool pause_emulation = false, state_requests_ready = false, stop_run = false;
    std::mutex paused_mutex;
    std::condition_variable running_cv;
    auto request = [&](Signal signal, u32 slot, u64 expected, u64 generation=2, bool manual_pause=false) {
"""
native = (src / "android/app/src/main/jni/native.cpp").read_text(encoding="utf8")
assert native.index("system.SendSignal(Core::System::Signal::Load,") < native.index("state_requests_ready = true;")
gate = native.split("static bool RequestState(", 1)[1].split("{", 1)[1].split("\n}", 1)[0]
code += gate.replace("Core::System::GetInstance()", "system").replace("Core::System::Signal", "Signal")
code += r"""
    };
    auto save = [&](u32 slot, u64 expected, u64 generation=2) {
        return request(Signal::Save,slot,expected,generation);
    };
    assert(!request(Signal::Load,0,0));
    assert(!save(0,0)); // Shader cache loading
    assert(system.SendSignal(Signal::Load,0));
    state_requests_ready = true;
    assert(!save(0,0) && system.current_signal == Signal::Load);
    system.current_signal = Signal::None;
    pause_emulation = true;
    assert(!request(Signal::Load,0,0));
    assert(!save(0,0)); // background pause
    assert(!request(Signal::Load,0,0,2,true));
    assert(!request(Signal::Save,1,1,1,true)); // stale session
    assert(request(Signal::Save,1,1,2,true));
    assert(!system.SendSignal(Signal::Save,2));
    pause_emulation = false;
    stop_run = true;
    system.CheckBusySave(pause_emulation, true);
    assert(!request(Signal::Load,0,0));
    assert(!save(0,0));
    stop_run = false;
    assert(!save(0,0,1)); // Request queued for the previous game.
    assert(!system.SendSignal(Signal::Load,0,0,1));
    assert(save(0,0));
    system.CheckBusySave(pause_emulation, false);
    std::cout<<"Startup load reservation, paused and stopped save gates passed\n";
    assert(system.SendSignal(Signal::Load,1));
    assert(!system.SendSignal(Signal::Load,2) && system.signal_param==1);
    assert(!system.SendSignal(Signal::Save,2));
    system.current_signal=Signal::None;
    system.save_state_request_status=System::SaveStateStatus::LOADING;
    assert(!system.SendSignal(Signal::Save,0) && !system.SendSignal(Signal::Load,3));
    system.save_state_request_status=System::SaveStateStatus::NONE;
    for (u32 invalid : {12u,255u,268u,524u,768u,0xffffffffu}) {
        assert(!system.SendSignal(Signal::Load,invalid));
        assert(!system.SendSignal(Signal::Save,invalid));
    }
    for (u32 readonly : {11u,256u,267u,512u,523u}) {
        assert(!system.SendSignal(Signal::Save,readonly));
        assert(system.SendSignal(Signal::Load,readonly));
        system.current_signal=Signal::None;
    }
    assert(system.SendSignal(Signal::Load,0,789) && system.expected_save_state==789);
    assert(!system.SendSignal(Signal::Save,0,123) && system.expected_save_state==789);
    system.current_signal=Signal::None;
    assert(system.SendSignal(Signal::Load,0) && system.expected_save_state==0);
    system.current_signal=Signal::None;
    assert(system.SendSignal(Signal::Save,0,123));
    assert(!system.SendSignal(Signal::Save,1,456) && system.expected_save_state==123);
    std::cout<<"Pending and active save/load exclusion, slot bounds, quicksave passed\n";
}
"""
# Exercise the actual version policy, using a fixed native revision and a test path.
savestate = (src / "core/savestate.cpp").read_text(encoding="utf8")
policy = (src / "core/heuristics/savestate_compatibility_policy.h").read_text(encoding="utf8")
code = policy.replace("#pragma once", "") + code
types = (src / "core/savestate.h").read_text(encoding="utf8")
test = r"""
using u64 = std::uint64_t;
using u64_le = u64;
using u16 = std::uint16_t;
using u16_le = u16;
using u32_le = u32;
"""
external = (src / "common/external_content.h").read_text(encoding="utf8")
paths = (src / "common/file_util.cpp").read_text(encoding="utf8")
test += external[external.index("namespace FileUtil {"):]
test += "\nnamespace FileUtil {\n"
test += paths[paths.index("static std::array<ExternalContent"):paths.index("void SetCurrentRomPath(")]
test += "}\n"
test += r"""
namespace Common {
constexpr std::string_view g_build_version{"0"};
constexpr std::string_view g_scm_rev{"b36570a5ad88ab60a60714a3f1634e0df85a6371"};
}
namespace GpuFault {
struct Cancelled {};
bool failed=false;
void Check(){if(failed)throw Cancelled{};}
}
namespace Core {
struct System {
    static System& GetInstance() { static System system; return system; }
    unsigned snapshots{};
    SaveStateCompatibilityPolicy::RuntimeContext StateRuntimeContext(u64) {
        ++snapshots;
        return {};
    }
};
"""
test += types[types.index("struct SaveStateInfo"):types.index(";", types.index("std::vector<SaveStateInfo> ListSaveStates")) + 1] + "\n"
test += savestate[savestate.index("#pragma pack(push"):savestate.index("static void FillAzrfMeta")]
test += savestate[savestate.index("static bool HasAzrfMeta"):savestate.index("static CSTHeader MakeStateHeader(")]
test += r"""
void CheckListing() {
    using namespace FileUtil;
    disk.clear();
    probes=listings=0;
    for(int i=0;i<5000;++i)disk[std::to_string(i)+".00.cst"]={};
    assert(ListSaveStates(42,0,true).empty() && probes==36 && listings==0);
    assert(System::GetInstance().snapshots == 1);
    probes=0;
    assert(ListSaveStates(42,0,true,true).empty() && probes==3 && listings==0);
    CSTHeader h{};
    h.filetype=header_magic_bytes;
    h.program_id=42;
    Bytes buf(sizeof(h));
    std::memcpy(buf.data(),&h,sizeof(h));
    const auto compressed=pack(Bytes(512,4),false);
    buf.insert(buf.end(),compressed.begin(),compressed.end());
    assert(GetSaveStatePath(42,0,11)=="000000000000002A.11.cst");
    assert(GetSaveStatePath(42,123,267)=="000000000000002A.movie000000000000007B.11.cst.gp-bak");
    for (u32 id : {0u,10u,11u,12u,256u,257u,267u,512u,523u}) {
        disk[GetSaveStatePath(42,0,id)]=buf;
    }
    disk[GetSaveStatePath(42,0,1)]=Bytes(7,0);
    disk[GetSaveStatePath(42,0,2)+".gp-tmp"]=buf;
    disk[GetSaveStatePath(42,123,3)]=buf;
    disk[GetSaveStatePath(43,0,4)]=buf;
    for (bool fallback : {false,true}) {
        fault=fallback?"enumerate":"";
        auto entries=ListSaveStates(42,0,true);
        std::vector<u32> ids;
        for (const auto& e:entries) {
            if(e.unavailable) { assert(e.slot==1 && e.token==0); continue; }
            assert(e.token>1);
            ids.push_back(e.slot);
        }
        assert((ids==std::vector<u32>{0,10,11,256,257,267,512,523}));
        assert(ListSaveStates(42,0,false).size()==2);
        assert(ListSaveStates(42,123,true).size()==1);
        auto other=ListSaveStates(43,0,true);
        assert(other.size()==1 && other[0].unavailable && other[0].slot==4);
        assert(ListSaveStates(43,0,false).empty());
    }
    fault.clear();
    std::cout<<"Slot 11, independent backups, movie/title isolation, unreadable slot protected, 5000 files: 0 scans / 36 probes passed\n";
}
void CheckGuard() {
    using namespace FileUtil;
    CSTHeader h{};
    h.filetype=header_magic_bytes;
    h.program_id=42;
    Bytes head(sizeof(h));
    std::memcpy(head.data(),&h,sizeof(h));
    auto data=pack(Bytes(4096,4),true);
    auto a=head;
    a.insert(a.end(),data.begin(),data.end());
    auto b=a;
    b.back()^=1;
    assert(slot==GetSaveStatePath(42,0,1));
    // Use a different slot so the mock still rejects accidental deletion during save.
    for (u32 id : {0u, 2u, 11u, StateBackup | 2u, StatePrevious | 2u}) {
        const auto path=GetSaveStatePath(42,0,id);
        disk={{GetSaveStatePath(42,0,2),a},{GetSaveStatePath(42,0,StateBackup | 2u),a},
              {GetSaveStatePath(42,0,StatePrevious | 2u),a},{GetSaveStatePath(42,123,id),a}};
        disk[path]=a;
        const auto original=disk;
        const auto token=InspectSlot(StateDirectory{},42,0,id,{}).token;
        assert(token>1);
        for (u64 invalid : {u64{0},EmptySlot,token+1}) assert(!DeleteSaveState(42,0,id,invalid));
        assert(!DeleteSaveState(42,0,0x300 | (id & 255),token));
        assert(!DeleteSaveState(42,0,12,token));
        assert(!DeleteSaveState(43,0,id,token));
        for (auto error : {"read","delete-failure","delete-noop"}) {
            fault=error;
            assert(!DeleteSaveState(42,0,id,token) && disk==original);
        }
        fault.clear();
        disk[path]=b;
        assert(!DeleteSaveState(42,0,id,token) && disk.at(path)==b);
        disk[path]=a;
        assert(DeleteSaveState(42,0,id,token));
        auto remaining=original;
        remaining.erase(path);
        assert(disk==remaining && !DeleteSaveState(42,0,id,token));
        assert(DeleteSaveState(42,123,id,token));
    }
    std::cout<<"Explicit delete: live, quick, legacy, movie, recovery, stale token and storage failures passed\n";
    for (bool fs : {true,false}) {
        atomic=fs;
        fault.clear();
        disk={{slot,a},{bak,a}};
        auto snapshot=CheckSaveTarget(42,0,1,0);
        assert(snapshot>EmptySlot);
        fault="read";
        auto rows=ListSaveStates(42,0,true);
        assert(rows.size()==1 && rows.front().unavailable);
        try {CheckSaveTarget(42,0,1,0);assert(false);} catch(const std::runtime_error&){}
        fault.clear();
        auto save=[&](u64 snapshot) {
            const u64 title_id=42, movie_id=0;
            Commit(FileUtil::slot,head,data,[&,slot=1u]{
"""
start = savestate.index("const auto current = CheckSaveTarget(", savestate.index("StateIO::Commit("))
test += savestate[start:savestate.index("});", start)]
test += r"""
            });
        };
        // A decoder failure discovered after staging must not publish the new bytes.
        GpuFault::failed=true;
        for(bool exists : {true,false}){
            if(!exists)disk.erase(slot);
            const auto before=disk;
            try {save(exists?snapshot:EmptySlot);assert(false);} catch(const GpuFault::Cancelled&){}
            assert(disk==before && !Exists(tmp));
        }
        GpuFault::failed=false;
        disk[slot]=a;
        std::cout<<"GPU fault preserved empty slot, live slot and backup (atomic="<<fs<<")\n";
        // A stale empty menu or a change after serialization cannot replace the live file.
        try {save(EmptySlot);assert(false);} catch(const std::runtime_error&){}
        assert(disk.at(slot)==a && !Exists(tmp));
        disk[slot]=b;
        try {save(snapshot);assert(false);} catch(const std::runtime_error&){}
        assert(disk.at(slot)==b && disk.at(bak)==a && !Exists(tmp));
        disk.erase(slot);
        try {save(snapshot);assert(false);} catch(const std::runtime_error&){}
        assert(!Exists(slot) && !Exists(tmp));
        save(EmptySlot);
        assert(disk.at(slot)==a && disk.at(bak)==a);
        fault="verify-target";
        try {save(snapshot);assert(false);} catch(const std::runtime_error&){}
        assert(disk.at(slot)==a && disk.at(bak)==a && !Exists(tmp));
        fault.clear();
        save(snapshot);
        assert(disk.at(slot)==a && disk.at(bak)==a);
        disk[slot]=Bytes(7,0);
        try {CheckSaveTarget(42,0,1,0);assert(false);} catch(const std::runtime_error&){}
        disk[slot]=a;
        disk[slot][offsetof(CSTHeader,build_version)]='9';
        try {CheckSaveTarget(42,0,1,0);assert(false);} catch(const std::runtime_error&){}
    }
    CheckStateSize(1ULL<<30);
    try {CheckStateSize((1ULL<<30)+1);assert(false);} catch(const std::runtime_error&){}
    std::cout<<"Both filesystems: stale menu, transient read, changed/missing target, old backup, quicksave and 1 GiB bounds passed\n";
    disk.clear();
}
void CheckHeaders() {
    CSTHeader h{};
    assert(HasRequiredContent(h));
    h.azrf_meta.magic=azrf_meta_magic;
    assert(HasRequiredContent(h));
    h.azrf_meta.external_content={91,42};
    assert(!HasRequiredContent(h));
    FileUtil::SetExternalContent(FileUtil::ContentRole::Update,"fd://11",91);
    FileUtil::SetExternalContent(FileUtil::ContentRole::Dlc,"fd://12",41);
    assert(!HasRequiredContent(h));
    FileUtil::SetExternalContent(FileUtil::ContentRole::Dlc,"fd://15",42);
    assert(HasRequiredContent(h));
    FileUtil::external_content={};
    h={};
    SaveStateInfo info{};
    h.program_id=42;
    assert(!ValidateSaveState(h,info,42,0,{}));
    h.filetype=header_magic_bytes;
    assert(!ValidateSaveState(h,info,43,0,{}));
    assert(ValidateSaveState(h,info,42,0,{}) && info.status==SaveStateInfo::ValidationStatus::RevisionMismatch);
    h.build_version[0]='0';
    assert(ValidateSaveState(h,info,42,0,{}) && info.status==SaveStateInfo::ValidationStatus::RevisionMismatch);
    h.build_name.fill('x');
    h.build_version.fill('y');
    assert(ValidateSaveState(h,info,42,0,{}) && info.status==SaveStateInfo::ValidationStatus::BuildMismatch);
    assert(info.build_name.size()==20 && info.build_version.size()==20);
    for (int i=0;i<20;i++) h.revision[i]=std::stoi(std::string(Common::g_scm_rev.substr(2*i,2)),nullptr,16);
    assert(ValidateSaveState(h,info,42,0,{}) && info.status==SaveStateInfo::ValidationStatus::OK);
    std::cout<<"CST 256-byte header, legacy empty version, same revision, version mismatch, wrong title, bounded fields passed\n";
}
}
"""
test += "namespace Kernel { enum class MemoryMode : u8 {Prod=0,Dev1=2,Dev2,Dev3,Dev4,NewProd,NewDev1}; }\n"
test += core[core.index("static constexpr bool ValidMemoryLayout"):core.index("System::ResultStatus System::Load(")]
test += r"""
void CheckLayout() {
    for (int i=0; i<256; ++i) {
        auto mode=static_cast<Kernel::MemoryMode>(i);
        assert(ValidMemoryLayout(mode,false)==(i==0||(i>=2 && i<=5)));
        assert(ValidMemoryLayout(mode,true)==(i==6||i==7));
    }
    std::cout<<"Old/New 3DS memory layout classification: 512 combinations passed\n";
}
"""
# Extract the error branch of RunLoop so late failures cannot be treated as resumable.
test += r"""
void CheckRouting() {
    enum class SaveStateStatus {NONE,LOADING};
    enum class ResultStatus {ErrorCoreExceptionRaised,ErrorSavestate,ErrorSavestateUnrecoverable};
    bool state_load_incomplete=false;
    for (bool began : {false,true}) {
        SaveStateStatus save_state_status=began ? SaveStateStatus::LOADING : SaveStateStatus::NONE;
        bool is_powered_on=true;
        std::string status_details;
        std::runtime_error e("simulated error");
        auto result = [&]{
"""
test += core[core.index("            const bool started = save_state_status"):core.index("\n        }\n        frame_limiter.WaitOnce();",core.index("            const bool started = save_state_status"))]
test += r"""
        }();
        assert(save_state_status==SaveStateStatus::NONE);
        assert(is_powered_on!=began);
        assert(result==(began?ResultStatus::ErrorCoreExceptionRaised:ResultStatus::ErrorSavestate));
    }
    std::cout<<"Early rejection and non-resumable late error routing passed\n";
}
"""
code = code.replace("int main(){", "#include <fmt/ranges.h>\n" + test + "\nint main(){\n    using namespace Core; Core::CheckHeaders(); CheckRouting(); Core::CheckListing(); Core::CheckGuard(); CheckLayout();")
Path(sys.argv[1]).write_text(code, encoding="utf8")
