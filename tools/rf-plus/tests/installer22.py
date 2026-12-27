"""Generate a C++20 host test for local import routing and staged readback.
Run python installer22.py test.cpp, then c++ -std=c++20 test.cpp -lcrypto -o test.
File wrappers are simulated. OpenSSL supplies the independent SHA-256 primitive.
"""
from pathlib import Path
import sys

am = Path(__file__).resolve().parents[3] / 'src/core/hle/service/am'
cpp = (am / 'am.cpp').read_text(encoding='utf8')
header = (am / 'am.h').read_text(encoding='utf8')


def part(source, start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


code = r"""
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>
#include <openssl/sha.h>
// Emulate accepted and rejected Android read-ahead hints. No actual kernel I/O.
#define ANDROID 1
#define POSIX_FADV_SEQUENTIAL 2
#define POSIX_FADV_WILLNEED 3
int hints=0;
bool reject=false;
int posix_fadvise(int fd,uint64_t offset,uint64_t length,int advice){
    assert(fd==42);
    if(advice==POSIX_FADV_WILLNEED)assert(length && length<=1048576 && offset+length<=5242937);
    ++hints;return reject?1:0;
}
using u8=uint8_t;
using u16=uint16_t;
using u64=uint64_t;
constexpr u64 TID_HIGH_UPDATE=0x0004000E,TID_HIGH_DLC=0x0004008C;
namespace CryptoPP {
struct SHA256 {
    static constexpr int DIGESTSIZE=32;
    std::vector<u8> bytes;
    void Update(const u8* b,size_t n){bytes.insert(bytes.end(),b,b+n);}
    void Final(u8* out){::SHA256(bytes.data(),bytes.size(),out);}
};
}
namespace Loader {enum class ResultStatus {Success};}
constexpr u64 MAX_CIA_PRE_CONTENT_SIZE=1<<24;
namespace FileSys {
constexpr u64 CIA_SECTION_ALIGNMENT=64;
struct CIAHeader {
    u64 header_size=sizeof(CIAHeader), tik_size=1, tmd_size=1, cert_size=1;
    unsigned content_present=0;
    void SetContentPresent(u16 i){content_present|=1u<<i;}
};
struct CIAContainer {
    CIAHeader header;
    u64 declared=0, meta=0, index=0;
    bool encrypted=false;
    Loader::ResultStatus Load(void*){return Loader::ResultStatus::Success;}
    u64 GetContentOffset() const {return 64;}
    u64 GetTotalContentSize() const {return declared;}
    u64 GetMetadataSize() const {return meta;}
    u64 GetContentIndex(size_t) const {return index;}
    bool HasEncryptedContent(void*) const {return encrypted;}
    CIAHeader* GetHeader(){return &header;}
    u64 title=0x0004000000123400ULL, size=0, old_hash=0x3344;
    auto& GetTitleMetadata() const {return *this;}
    auto& GetTicket() const {return *this;}
    u64 GetTicketID() const {return 1;}
    u64 GetTitleID() const {return title;}
    u64 GetTitleVersion() const {return 2;}
    size_t GetContentCount() const {return 1;}
    u64 GetContentSize(size_t) const {return size;}
    u64 GetContentIDByIndex(size_t) const {return 5;}
    u64 GetContentTypeByIndex(size_t) const {return 0;}
    u64 GetContentSizeByIndex(size_t) const {return size;}
    u64 GetContentHashByIndex(size_t) const {return old_hash;}
};
}
namespace FileUtil {
std::vector<u8> disk;
bool short_read=false;
struct IOFileBase {
    size_t pos=0;
    virtual ~IOFileBase()=default;
    int GetFd(){return 42;}
    bool IsOpen(){return true;}
    bool IsGood(){return true;}
    bool Seek(u64 start,int){pos=start;return true;}
    u64 GetSize(){return disk.size();}
    size_t ReadAtBytes(void*,size_t n,u64){return short_read ? 0 : n;}
    size_t ReadBytes(u8* p,size_t n){
        if(short_read || pos+n>disk.size())return 0;
        std::memcpy(p,disk.data()+pos,n);pos+=n;return n;
    }
};
struct IOFile:IOFileBase {IOFile(std::string,const char*){}};
struct Z3DSReadIOFile:IOFileBase {
    explicit Z3DSReadIOFile(std::unique_ptr<IOFileBase>){}
    static bool IsZ3DSIOFile(IOFileBase*){return true;}
};
}
namespace HW::UniqueData {
enum class UniqueCryptoFileID {NCCH};
auto OpenUniqueCryptoFile(std::unique_ptr<FileUtil::IOFileBase> f,const char*,UniqueCryptoFileID){return f;}
}
bool HasOversizedContent(const FileSys::CIAContainer& c){return c.size>0xffffffffULL;}
struct InstallTransaction {};
struct CIAFile {
    bool check_content_hash=false,compress_staged=false;
    bool from_cdn=false,plus_game=false,read_back=false,plus_local=false;
    bool decryption_authorized=false,do_signature_checks=false,is_closed=true,verification_failed=false;
    InstallTransaction* transaction=nullptr;
    struct State { std::vector<CryptoPP::SHA256> staged_hash{1}; } state;
    State* verification_state=&state;
    std::string content_file_paths[1]={"test.app.rfpart"};
    FileSys::CIAContainer container;
    void AuthorizeDecryptionFromHLE(){do_signature_checks=decryption_authorized=true;}
"""
code += part(header,'    void StageInstall(', '    const char* VerificationFailure')
code += part(header,'    void PreparePlusImport(', '    bool SignatureChecksEnabed')
code += r"""
    bool CheckStagedFiles(const FileSys::CIAContainer&,const std::function<bool()>&);
};
"""
code += part(cpp,'static bool ReadInstallInfo(', '// The compressed reader')
code += part(cpp,'static bool IsLocalGameImport(', 'static bool ReadLocalCIA(')
code += r"""
int main(){
    FileUtil::IOFileBase source;
    FileUtil::disk.resize(64+128);
    FileSys::CIAContainer base;
    base.size=128; base.declared=136; base.header.SetContentPresent(0);
    bool recovered=false;
    auto valid=[&](FileSys::CIAContainer cia,bool compressed=false){
        return ReadInstallInfo(&source,cia,compressed,recovered);
    };
    assert(valid(base) && recovered && source.pos==0);
    assert(!valid(base,true));
    auto bad=base;bad.declared=128;assert(valid(bad,true) && !recovered);
    bad.declared=127;assert(!valid(bad));
    bad.declared=~0ULL;assert(!valid(bad));
    bad=base;bad.size++;assert(!valid(bad));
    bad=base;bad.size--;assert(!valid(bad));
    bad=base;bad.meta=1;assert(!valid(bad));
    bad=base;bad.index=1;assert(!valid(bad));
    bad=base;bad.encrypted=true;assert(!valid(bad));
    bad=base;bad.header.SetContentPresent(1);assert(!valid(bad));
    bad=base;bad.title=TID_HIGH_DLC<<32;assert(!valid(bad));
    bad=base;bad.title=TID_HIGH_UPDATE<<32;assert(!valid(bad));
    bad=base;bad.title=0x4001000000000ULL;assert(!valid(bad));
    FileUtil::short_read=true;assert(!valid(base));FileUtil::short_read=false;
    FileUtil::disk.clear();
    std::cout<<"PASS stale CIA length recovery and rejection guards\n";
    InstallTransaction batch;
    for(u64 kind: {0x40000,0x4000e,0x4008c,0x40010,0x40030,0x40138}){
        for(bool replacing:{false,true}){
            bool game=kind==0x40000||kind==0x4000e||kind==0x4008c;
            CIAFile file;
            file.StageInstall(batch,IsLocalGameImport(kind<<32),replacing,false,false);
            file.PreparePlusImport(false);
            assert(file.plus_game==game && file.do_signature_checks==!game);
            assert(file.read_back==(game && replacing));
            assert(!file.check_content_hash);
        }
    }
    CIAFile recovered_file;
    recovered_file.StageInstall(batch,true,false,true,true);
    assert(recovered_file.compress_staged);
    assert(recovered_file.check_content_hash && recovered_file.read_back);
    CIAFile cdn;cdn.from_cdn=true;cdn.PreparePlusImport(true);assert(cdn.do_signature_checks);
    std::cout<<"PASS local game, update, DLC, system and network routing\n";
    CIAFile file;
    file.StageInstall(batch,true,true,false,false);
    auto& bytes=FileUtil::disk;
    bytes.resize(5242937,0xbc);
    file.container.size=bytes.size();
    file.state.staged_hash[0].Update(bytes.data(),bytes.size());
    auto expected=file.container;
    auto yes=[] {return true;};
    assert(file.CheckStagedFiles(expected,yes) && hints==6);
    reject=true;hints=0;
    assert(file.CheckStagedFiles(expected,yes) && hints==1);
    file.StageInstall(batch,true,true,false,true);hints=0;
    assert(file.CheckStagedFiles(expected,yes) && !hints);
    file.StageInstall(batch,true,true,false,false);reject=false;
    std::cout<<"PASS raw read-ahead, unsupported hint fallback, transformed stream exclusion\n";
    bytes.back()^=1;assert(!file.CheckStagedFiles(expected,yes));bytes.back()^=1;
    int calls=0;assert(!file.CheckStagedFiles(expected,[&]{return ++calls<3;}));
    FileUtil::short_read=true;assert(!file.CheckStagedFiles(expected,yes));FileUtil::short_read=false;
    expected.title++;assert(!file.CheckStagedFiles(expected,yes));expected.title--;
    expected.old_hash++;assert(!file.CheckStagedFiles(expected,yes));expected.old_hash--;
    bytes.pop_back();assert(!file.CheckStagedFiles(expected,yes));
    std::cout<<"PASS unchanged pre-patch manifest, staged bit flip, cancel, short read, changed title/manifest and truncation\n";
}
"""
Path(sys.argv[1]).write_text(code,encoding='utf8')
