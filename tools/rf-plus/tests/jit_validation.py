# Licensed under GPLv3 or any later version
"""Generate a host test of the actual Dynarmic validation callback with two guest pages."""
from pathlib import Path
import sys

root = Path(__file__).resolve().parents[3]
arm = (root / "src/core/arm/dynarmic/arm_dynarmic.cpp").read_text(encoding="utf8")
base = (root / "externals/dynarmic/src/dynarmic/interface/A32/config.h").read_text(encoding="utf8")
code = r"""
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <optional>
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using VAddr = u32;
namespace Memory {
constexpr u32 CITRA_PAGE_BITS = 12, CITRA_PAGE_SIZE = 4096, CITRA_PAGE_MASK = 4095;
}
struct UserCallbacks {
    virtual std::optional<u32> MemoryReadCode(VAddr) = 0;
"""
start = base.index("    virtual bool MemoryHoldsCode(")
code += base[start:base.index("\n    }", start) + 6]
code += r"""
};
struct Callbacks : UserCallbacks {
    struct Table {
        std::array<u8*,2> pages{};
        auto& GetPointerArray() { return pages; }
    } table;
    struct Parent { Table* current_page_table; } parent{&table};
    struct Guest {
        unsigned reads{};
        std::optional<u32> Read32OrNullopt(VAddr addr) {
            assert(addr == Memory::CITRA_PAGE_SIZE);
            ++reads; // A real unmapped read invokes UnmappedAccess before returning nullopt.
            return std::nullopt;
        }
    } memory;
"""
code += arm[arm.index("    std::optional<std::uint32_t> MemoryReadCode("):
            arm.index("    std::uint8_t MemoryRead8(")]
code += r"""
};
int main() {
    Callbacks cb;
    std::array<u8,4096> a{}, b{};
    constexpr u32 words[] = {7, 11};
    std::memcpy(a.data()+4092, words, 4);
    std::memcpy(b.data(), words+1, 4);
    cb.table.pages = {a.data(), b.data()};
    assert(cb.MemoryHoldsCode(4092, words, 2));
    b[0] ^= 1;
    assert(!cb.MemoryHoldsCode(4092, words, 2));
    b[0] ^= 1;
    cb.table.pages[1] = nullptr;
    assert(!cb.MemoryHoldsCode(4092, words, 2));
    const auto probes = cb.memory.reads;
    assert(!cb.MemoryReadCode(4096));
    assert(cb.memory.reads == probes+1);
    cb.table.pages[1] = b.data();
    assert(cb.MemoryHoldsCode(4092, words, 2));
    std::cout << "normal read callbacks during stale validation=" << probes
              << ", during actual fetch=1\n";
    return probes == 0 ? 0 : 1;
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf8")
