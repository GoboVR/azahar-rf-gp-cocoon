# Licensed under GPLv3 or any later version
"""Compile the real diagnostic paths with synthetic guest pages. See tests/README.md."""
from pathlib import Path
import sys

src = Path(__file__).resolve().parents[3] / "src"
arm = (src / "core/arm/exception_handler.cpp").read_text(encoding="utf8")
core = (src / "core/core.cpp").read_text(encoding="utf8")
fault = (src / "common/gpu_fault.h").read_text(encoding="utf8")
code = r"""
#include <boost/archive/archive_exception.hpp>
#include <fmt/format.h>
#include <array>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <unordered_map>

using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;
using VAddr = u32;

struct ARM_Interface {
    u32 sp;
    u32 GetReg(int reg) const { assert(reg == 13); return sp; }
};
namespace Memory {
constexpr u32 CITRA_PAGE_BITS = 12, CITRA_PAGE_MASK = 4095;
struct MemorySystem {
    std::unordered_map<u32, const u8*> pointers;
    bool active = true;
    // Intentionally no Read32OrNullopt, MMIO or rasterizer entry points.
    auto GetCurrentPageTable() { return active ? this : nullptr; }
};
}
namespace GpuFault {
"""
code += fault[fault.index("struct Cancelled"):fault.index("inline void Check()")]
code += "}\n"
code += arm[arm.index("static std::string DumpStack"):arm.index("static const char* ExceptionTypeToString")]
code += core[core.index("static const char* RestoreFailureCause"):core.index("System::ResultStatus System::RunLoop")]
code += r"""
int main() {
    Memory::MemorySystem memory;
    std::array<u8,4096> page{};
    page.back() = 0xAA;
    page[0] = 0xBB;
    memory.pointers[0] = page.data();
    const auto empty = DumpStack({8192}, memory);
    assert(empty.find("?? ?? ?? ??") != std::string::npos);
    const auto split = DumpStack({4095}, memory);
    assert(split.find("AA ?? ?? ??") != std::string::npos);
    memory.pointers[1] = page.data();
    assert(DumpStack({4095}, memory).find("AA BB 00 00") != std::string::npos);
    memory.pointers[UINT32_MAX >> 12] = page.data();
    const auto top = DumpStack({UINT32_MAX}, memory);
    assert(top.find("AA") != std::string::npos && top.find("BB") == std::string::npos);
    memory.active = false;
    assert(DumpStack({0}, memory).empty());

    using Error = boost::archive::archive_exception;
    const auto cause = [](const std::exception& e) { return std::string_view(RestoreFailureCause(e)); };
    assert(cause(Error(Error::input_stream_error)) == "stream");
    assert(cause(Error(Error::unsupported_version)) == "archive");
    assert(cause(std::bad_alloc{}) == "allocation");
    assert(cause(std::ios_base::failure("private")) == "stream");
    assert(cause(std::system_error(std::make_error_code(std::errc::io_error))) == "system");
    assert(cause(GpuFault::Cancelled{}) == "gpu");
    assert(cause(std::runtime_error("private")) == "other");
    std::cout << "PASS unmapped / split / wrap / missing stack and restore error categories\n";
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf8")
