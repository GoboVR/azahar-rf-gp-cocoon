"""Build a C++20 host probe from GP code using synthetic data and an in-memory file."""
from pathlib import Path
import sys

core = Path(__file__).resolve().parents[3] / "src/core"
seed = (core / "file_sys/seed_db.cpp").read_text(encoding="utf8")
seed_h = (core / "file_sys/seed_db.h").read_text(encoding="utf8")
keys = (core / "hw/aes/key.cpp").read_text(encoding="utf8")
aes_h = (core / "hw/aes/key.h").read_text(encoding="utf8")
math = (core / "hw/aes/arithmetic128.cpp").read_text(encoding="utf8")
ticket = (core / "file_sys/ticket.cpp").read_text(encoding="utf8")
am = (core / "hle/service/am/am.cpp").read_text(encoding="utf8")
assert "SelectCommonKeyIndex" not in ticket
assert am.index("CheckLocalEncryption(*in_file") < am.index("batch.Begin(")
for path in ("file_sys/ncch_container.cpp", "hle/service/am/am.cpp"):
    source = (core / path).read_text(encoding="utf8")
    assert "DeriveNCCHKeys(" in source and "SetKeyY(KeySlotID::NCCH" not in source

out = r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
using u8=uint8_t;
using u32=uint32_t;
using u64=uint64_t;
using u64_le=u64;
#define LOG_ERROR(...) ((void)0)
#define LOG_WARNING(...) ((void)0)
namespace fmt { std::string format(const char*, int) { return "memory"; } }
namespace FileUtil {
enum class UserPath { SysDataDir };
int GetUserPath(UserPath) { return 0; }
std::vector<u8> bytes;
bool present=false, readable=true;
int writes=0;
bool Exists(const std::string&) {return present;}
bool CreateFullPath(const std::string&) {++writes; return false;}
struct IOFile {
    size_t pos=0;
    IOFile(const std::string&,const char* mode) {if (*mode=='w') ++writes;}
    bool IsOpen() const {return readable;}
    size_t ReadBytes(void* buf,size_t n) {
        if (pos>=bytes.size()) return 0;
        n=std::min(n,bytes.size()-pos);
        std::memcpy(buf,bytes.data()+pos,n); pos+=n;return n;
    }
    size_t WriteBytes(const void*,size_t n) {++writes;return n;}
};
}
'''
out += seed_h[seed_h.index("namespace FileSys"):]
out += seed[seed.index("namespace FileSys"):seed.index("static std::array<u8, 16> hexToBin")]
out += r'''
static void initSeeds(std::unordered_map<u64_le,Seed>& seeds) {
    seeds[7] = Seed{7,{42},{}};
}
}
namespace HW::RSA { void InitSlots() {} }
namespace HW::ECC { void InitSlots() {} }
'''
out += math[math.index("namespace HW::AES"):].replace("namespace HW::AES {", """
namespace HW::AES {
using AESKey = std::array<u8,16>;
""")
out += "\nnamespace HW::AES {\n"
out += aes_h[aes_h.index("enum KeySlotID"):aes_h.index("enum DlpNfcKeyY")]
out += keys[keys.index("AESKey generator_constant;"):keys.index("AESKey HexToKey")]
out += aes_h[aes_h.index("constexpr std::size_t MaxCommonKeySlot"):aes_h.index("constexpr std::size_t NumDlpNfcKeyYs")]
out += keys[keys.index("struct KeySlot {"):keys.index("std::array<std::optional<AESKey>, NumDlpNfcKeyYs>")]
out += r'''
KeySlot movable_key,movable_cmac;
std::atomic<int> loads{0};
std::atomic_bool started{false},ready{false};
void LoadPresetKeys() {
    ++loads;started=true;
    while(!ready) std::this_thread::yield();
    for(auto slot:{NCCHSecure1,NCCHSecure2,NCCHSecure3,NCCHSecure4}) {
        AESKey x{};x.fill(static_cast<u8>(slot));key_slots.at(slot).SetKeyX(x);
    }
}
'''
out += "void InitKeys(bool force = false);\n"
out += keys[keys.index("void InitKeys(bool force)"):keys.index("void SetKeyX(std::size_t slot_id")]
out += keys[keys.index("std::optional<AESKey> GetTicketCommonKey"):keys.index("void SelectDlpNfcKeyYIndex")]
out += r'''
}
struct Ticket {
    struct {u8 common_key_index;} ticket_body;
    bool HasCommonKey() const;
};
'''
out += ticket[ticket.index("bool Ticket::HasCommonKey"):ticket.index("std::optional<std::array<u8, 16>> Ticket::GetTitleKey")]
out += r'''
struct NCCH_Header {u32 magic; bool no_crypto;};
namespace CryptoPP { struct AES {static constexpr std::size_t BLOCKSIZE=16;}; }
struct ProbeCipher {
    void ProcessData(u8* dst,const u8* src,size_t n) {
        assert(n && n%16==0);
        std::memcpy(dst,src,n);
    }
};
'''
out += am[am.index("struct InstallBlockRemainder"):am.index("class CIAFile::DecryptionState")]
out += r'''
void check_blocks(){
    ProbeCipher cipher;
    InstallBlockRemainder pending;
    std::vector<u8> source(320),output,result;
    for(size_t i=0;i<source.size();++i)source[i]=u8(i*33+1);
    for(size_t step=1;step<=source.size();++step){
        result.clear();
        for(size_t at=0;at<source.size();at+=step){
            auto n=std::min(step,source.size()-at);
            assert(pending.Process(cipher,source.data()+at,n,at+n==source.size(),output));
            result.insert(result.end(),output.begin(),output.end());
        }
        assert(!pending.used && result==source);
    }
    for(size_t i=1;i<16;++i){
        InstallBlockRemainder partial;
        assert(partial.Process(cipher,source.data(),i,false,output) && output.empty());
        assert(!partial.Process(cipher,source.data()+i,16,true,output));
    }
    std::cout<<"320 chunk sizes and 15 incomplete encrypted tails OK\n";
}
namespace FileUtil {
constexpr u32 MakeMagic(char,char,char,char) {return 1234;}
struct IOFileBase {
    u64 total=4096,fail_at=0;
    std::unordered_map<u64,NCCH_Header> contents;
    std::vector<u64> reads;
    u64 GetSize() const {return total;}
    size_t ReadAtBytes(NCCH_Header* h,size_t n,u64 offset) {
        reads.push_back(offset);
        *h=contents.at(offset);
        return offset==fail_at?n-1:n;
    }
};
}
namespace FileSys {
enum TMDContentTypeFlag {Encrypted=1};
struct CIAContainer {
    Ticket ticket{};
    std::vector<u64> sizes;
    size_t encrypted_index=1;
    unsigned GetContentTypeByIndex(size_t i) const {return i==encrypted_index?1:0;}
    u64 GetContentOffset() const {return 128;}
    u64 GetContentSize(size_t i) const {return sizes.at(i);}
    const CIAContainer& GetTitleMetadata() const {return *this;}
    size_t GetContentCount() const {return sizes.size();}
    const Ticket& GetTicket() const {return ticket;}
};
}
enum class InstallStatus {Success,ErrorInvalid,ErrorEncrypted,ErrorAborted};
struct InstallControl {
    std::function<bool(u64,u64)> progress;
    std::function<void(const char*)> error;
};
'''
out += am[am.index("static InstallStatus CheckLocalEncryption"):am.index("InstallStatus InstallCIA(")]
out += r'''
int main() {
    check_blocks();
    using namespace FileSys;
    using namespace FileUtil;
    assert(GetSeed(7).value()[0]==42 && !GetSeed(99) && writes==0);
    assert(GetSeedCount()==1 && writes==0);
    present=true; readable=false;
    assert(GetSeedCount()==1 && writes==0);
    assert(GetSeed(7).value()[0]==42 && !GetSeed(99) && writes==0);
    readable=true;
    std::vector<u8> data(80);
    data[0]=2;data[16]=7;data[24]=91;data[48]=8;data[56]=82;
    for(size_t i=0;i<data.size();++i){
        bytes.assign(data.begin(),data.begin()+i);
        SeedDB db;
        assert(!db.Load() && db.seeds.empty());
        assert(GetSeedCount()==1);
        assert(GetSeed(7).value()[0]==42 && !GetSeed(8));
        assert(!AddSeed(Seed{99,{8},{}}) && !DeleteSeed(7));
        assert(writes==0);
    }
    bytes=data;
    assert(GetSeed(7).value()[0]==91 && GetSeed(8).value()[0]==82);
    assert(GetSeedCount()==2);
    bytes[0]=3; bytes.resize(112);bytes[80]=8;bytes[88]=12;
    assert(GetSeedCount()==2 && GetSeed(8).value()[0]==82 && !writes);
    bytes[0]=0;bytes.resize(16);
    assert(GetSeedCount()==1 && !writes);
    assert(GetSeed(7).value()[0]==42 && !GetSeed(8));
    std::fill_n(bytes.begin(),4,255);
    assert(GetSeed(7).value()[0]==42 && !GetSeed(8) && !writes);
    std::cout<<"80 truncations, missing/unreadable/empty/invalid, user precedence and no writes OK\n";
    using namespace HW::AES;
    auto a=std::async(std::launch::async,[]{InitKeys(false);});
    while(!started)std::this_thread::yield();
    auto b=std::async(std::launch::async,[]{InitKeys(false);});
    assert(b.wait_for(std::chrono::milliseconds(50))==std::future_status::timeout);
    ready=true; a.get();b.get();assert(loads==1);
    auto& shared=key_slots[TicketCommonKey];
    assert(!GetTicketCommonKey(0));
    shared.SetKeyX(AESKey{1});
    assert(!GetTicketCommonKey(0));
    std::array<AESKey,MaxCommonKeySlot> expected{};
    for(unsigned i=0;i<MaxCommonKeySlot;++i){
        AESKey y{};y.fill(i+3);common_key_y_slots[i]=y;
        auto ref=shared;ref.SetKeyY(y);expected[i]=ref.normal.value();
    }
    for(unsigned i=MaxCommonKeySlot;i<=255;++i)assert(!GetTicketCommonKey(i));
    CIAContainer cia{{{255}}, {0,64,0,2,128,64}};
    IOFileBase file;
    std::string error;
    InstallControl control{[](u64,u64){return true;},[&](const char* s){error=s;}};
    bool encrypted=true;
    auto check=[&]{return CheckLocalEncryption(file,cia,control,encrypted);};
    assert(check()==InstallStatus::ErrorEncrypted && file.reads.empty());
    cia.ticket.ticket_body.common_key_index=5;
    assert(check()==InstallStatus::Success && file.reads.empty());
    cia.encrypted_index=3;
    assert(check()==InstallStatus::ErrorInvalid && file.reads.empty());
    cia.encrypted_index=1;
    cia.ticket.ticket_body.common_key_index=255; // unused for plaintext CIA
    encrypted=false;
    file.contents={{128,{1234,true}},{194,{1234,false}},{322,{0,false}}};
    assert(check()==InstallStatus::Success && encrypted);
    assert((file.reads==std::vector<u64>{128,194}));
    file.reads.clear();file.contents[194].no_crypto=true;encrypted=false;
    assert(check()==InstallStatus::Success && !encrypted && file.reads.size()==3);
    file.fail_at=194;
    assert(check()==InstallStatus::ErrorAborted && error=="source_read");
    file.fail_at=0;file.total=195;
    assert(check()==InstallStatus::ErrorInvalid);
    file.total=4096;file.contents[128].no_crypto=false;file.reads.clear();
    assert(check()==InstallStatus::Success && encrypted && file.reads.size()==1);
    std::cout<<"Distinct seed counts, ticket range, mixed/absent/tiny/plain contents and failed reads OK\n";
    const std::array<u8,4> methods{0,1,10,11};
    const std::array<KeySlotID,4> slots{NCCHSecure1,NCCHSecure2,NCCHSecure3,NCCHSecure4};
    std::vector<std::thread> jobs;
    for(int i=0;i<8;++i)jobs.emplace_back([&,i]{
        for(int n=0;n<2000;++n){
            const int j=n%4;
            const auto index=(n+i)%MaxCommonKeySlot;
            assert(GetTicketCommonKey(index)==expected[index]);
            AESKey p{},s{},u{},v{};p.fill(i+1);s.fill((i+n)%251);
            auto ref=key_slots[NCCHSecure1];ref.SetKeyY(p);
            auto ref2=key_slots[slots[j]];ref2.SetKeyY(s);
            assert(DeriveNCCHKeys(methods[j],p,s,u,v));
            assert(u==ref.normal.value() && v==ref2.normal.value());
        }
    });
    for(auto& t:jobs)t.join();
    assert(!shared.y && !shared.normal);
    std::cout<<"16000 parallel ticket lookups, shared slot untouched OK\n";
    for(auto slot:slots)assert(!key_slots[slot].y && !key_slots[slot].normal);
    AESKey p{},s{},u{},v{};
    assert(!DeriveNCCHKeys(127,p,s,u,v));
    key_slots[NCCHSecure2].Clear();
    assert(!DeriveNCCHKeys(1,p,s,u,v));
    key_slots[NCCHSecure1].Clear();
    assert(!DeriveNCCHKeys(11,p,s,u,v));
    std::cout<<"Initialization blocking, 16000 parallel requests vs sequential slots, invalid method and missing inputs OK\n";
}
'''
Path(sys.argv[1]).write_text(out, encoding="utf8")
