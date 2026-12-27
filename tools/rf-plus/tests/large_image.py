"""Generate a C++20 GP image-layout test. Build with assertions enabled. No ROMs needed."""
from pathlib import Path
import sys


core = Path(__file__).resolve().parents[3] / "src/core"
ncch = (core / "file_sys/ncch_container.cpp").read_text(encoding="utf-8")
headers = (core / "file_sys/ncch_container.h").read_text(encoding="utf-8")
loader = (core / "loader/ncch.cpp").read_text(encoding="utf-8")
process = (core / "hle/kernel/process.cpp").read_text(encoding="utf-8")
files = (core.parent / "common/file_derived.cpp").read_text(encoding="utf-8")


def section(source, start, end):
    pos = source.index(start)
    return source[pos:source.index(end, pos)]


# Use the production region builder and SubIOFile open routine with a virtual
# backing file. Only the size and last position are needed, including above 4 GiB.
code = r"""
#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <iterator>
#include <memory>
#include <utility>
using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s64 = int64_t;
#define LOG_DEBUG(...)
namespace FileUtil {
struct IOFileBase {
    bool valid = true;
    u64 capacity, position = 0;
    explicit IOFileBase(u64 n) : capacity(n) {}
    virtual ~IOFileBase() = default;
    bool IsOpen() const { return valid; }
    u64 GetSize() const { return capacity; }
    bool Seek(s64 off, int) { position = off; return valid && position <= capacity; }
};
struct NullIOFile : IOFileBase {
    NullIOFile() : IOFileBase(0) { valid = false; }
};
struct SubIOFile : IOFileBase {
    std::unique_ptr<IOFileBase> child;
    u64 m_sub_file_offset, m_sub_file_capacity;
    bool m_good = false;
    IOFileBase* Child() { return child.get(); }
    bool Open();
    SubIOFile(std::unique_ptr<IOFileBase> f, size_t offset, size_t size)
        : IOFileBase(size), child(std::move(f)), m_sub_file_offset(offset), m_sub_file_capacity(size) {
        valid = Open();
    }
};
"""
code += section(files, "bool SubIOFile::Open()", "bool SubIOFile::IsGood()")
code += "}\n"
code += section(ncch, "static constexpr u32 kBlockSize", "u64 GetModId")
code += section(ncch, "std::unique_ptr<FileUtil::IOFileBase> OpenMediaRegion", "/// Enabled managed")
code += r"""
u64 Metadata(u32 units, u8 shift) {
    struct Header {
        u32 content_size;
        u8 content_unit_size;
"""
code += section(headers, "    u32 GetContentUnitSize()", "\n};")
code += r"""
    };
    struct { Header ncch_header; } base_ncch{{units, shift}};
    struct TitleInfo { u64 size; } info{}, *title_info = &info;
"""
code += section(loader, "    title_info->size =", "    title_info->unused")
code += r"""
    return info.size;
}
namespace CodeSet { struct Segment { u32 addr, offset, size; }; }
using VMAPermission = int;
using MemoryState = int;
struct Mapping {
    int allocations = 0, writes = 0;
    struct Memory {
        void WriteBlock(Mapping& m, u32, u8*, u32) { ++m.writes; }
    };
    struct { Memory memory; } kernel;
    void HeapAllocate(u32*, u32, u32, int, int, bool) { ++allocations; }
    void run() {
        u32 out_addr{};
        struct Code { u8 byte{}; u8* data() { return &byte; } };
        struct { Code memory; } holder;
        auto* codeset = &holder;
"""
code += section(process, "    auto MapSegment =", "    // Map CodeSet segments")
code += r"""
        CodeSet::Segment segment{};
        MapSegment(segment, 0, 0);
        assert(!writes && !allocations);
        segment.size = 1;
        MapSegment(segment, 0, 0);
        assert(writes == 1 && allocations == 1);
    }
};
int main() {
    static_assert(sizeof(size_t) >= 8);
    constexpr u64 four = 1ULL << 32;
    constexpr u64 header = 0x1000;
    for (u32 units : {1u, 0x7fffffu, 0x800000u, 0x800001u, 0x1000000u, 0xffffffffu}) {
        const u64 bytes = static_cast<u64>(units) * 512;
        assert(Metadata(units, 0) == bytes);
        assert(Metadata(units, 1) == 2 * bytes);
        for (const bool proto : {false, true}) {
            for (const u64 skip : {u64{0}, header}) {
                const u64 start = proto ? units : bytes;
                const u64 length = proto ? 0x2000 : four;
                const u32 count = proto ? 0x2000 : 0x800000;
                auto open = [&](u64 capacity) {
                    auto file = std::make_unique<FileUtil::IOFileBase>(capacity);
                    return OpenMediaRegion(std::move(file), units, count, proto, skip);
                };
                auto valid = open(start + length);
                assert(valid->IsOpen() && valid->GetSize() == length - skip);
                assert(static_cast<FileUtil::SubIOFile*>(valid.get())->Child()->position == start + skip);
                assert(!open(start + length - 1)->IsOpen());
                assert(!open(start - 1)->IsOpen());
            }
        }
    }
    assert(!OpenMediaRegion(std::make_unique<FileUtil::IOFileBase>(2 * four), 8, 7, false, header)->IsOpen());
    assert(!OpenMediaRegion(std::make_unique<FileUtil::IOFileBase>(2 * four), 8, 4095, true, header)->IsOpen());
    Mapping{}.run();
    puts("PASS 24 media layouts, exact/short/beyond EOF, 12 title sizes, short RomFS headers, empty/nonempty segments");
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf-8")
