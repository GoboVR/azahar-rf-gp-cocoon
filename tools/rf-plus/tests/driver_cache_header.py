"""Generate the C++20 header validation test. Include the Vulkan headers. No GPU needed."""
from pathlib import Path
import sys

source = Path(__file__).resolve().parents[3] / "src/video_core/renderer_vulkan/vk_pipeline_cache.cpp"
impl = source.read_text(encoding="utf-8")
start = impl.index("bool PipelineCache::IsCacheValid(")
function = impl[start:impl.index("\n}", start) + 2]

code = r"""
#include <span>
#include <cstring>
#include <cstdio>
#include <vulkan/vulkan.hpp>
using u32 = uint32_t;
using u8 = uint8_t;
#define LOG_ERROR(...) ((void)0)
struct PipelineCache {
    struct Instance {
        u32 GetVendorID() const { return 11; }
        u32 GetDeviceID() const { return 22; }
        auto GetPipelineCacheUUID() const { return vk::PipelineCacheHeaderVersionOne{}.pipelineCacheUUID; }
    } instance;
    bool IsCacheValid(std::span<const u8>, std::size_t) const;
};
""" + function + r"""
int main() {
    vk::PipelineCacheHeaderVersionOne h{};
    h.vendorID = 11;
    h.deviceID = 22;
    h.headerVersion = vk::PipelineCacheHeaderVersion::eOne;
    const std::span<const u8> data{reinterpret_cast<const u8*>(&h), sizeof(h)};
    for (unsigned int bytes : {31u, 32u, 33u, 64u, 65u}) {
        h.headerSize = bytes;
        const PipelineCache cache{};
        // Full 32-byte payload vs a 32-byte preview of a larger file.
        if (cache.IsCacheValid(data, data.size()) != (bytes == 32)) return 1;
        if (cache.IsCacheValid(data, 64) != (bytes >= 32 && bytes <= 64)) return 2;
        if (cache.IsCacheValid(data.first(31), 64)) return 3;
    }
    std::puts("PASS Vulkan cache preview, truncated and full payload bounds");
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf-8")
