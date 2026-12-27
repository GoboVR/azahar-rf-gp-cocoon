"""Generate the C++20 header validation test. Include the Vulkan headers. No GPU needed."""
from pathlib import Path
import sys

source = Path(__file__).resolve().parents[3] / "src/video_core/renderer_vulkan/vk_pipeline_cache.cpp"
impl = source.read_text(encoding="utf-8")
start = impl.index("bool PipelineCache::IsCacheValid(")
function = impl[start:impl.index("\n}", start) + 2]

limits = impl[impl.index("struct DriverCacheFileHeader"):impl.index("bool RecoverDriverFile")]
start = impl.index("    std::size_t size{};", impl.index("// The allocating Vulkan-Hpp"))
snapshot = impl[start:impl.index("    const u64 hash =", start)]

code = r"""
#include <cassert>
#include <span>
#include <vector>
#include <new>
#include <cstring>
#include <cstdio>
#include <vulkan/vulkan.hpp>
using u64 = uint64_t;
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
""" + function + limits + r"""
namespace GpuFault {
    int error{};
    void Driver(const char*, int value) { error = value; }
    bool Failed() { return error != 0; }
}

// Use the production query and copy code with a driver whose size can change.
struct FakeDriver {
    size_t reported = 32;
    size_t copied = 32;
    vk::Result result = vk::Result::eSuccess;
    int reads{};
    vk::Result getPipelineCacheData(int, size_t* n, void* data) {
        if (!data) {
            *n = reported;
            return vk::Result::eSuccess;
        }
        assert(*n == reported);
        ++reads;
        *n = copied;
        return result;
    }
};
bool published{};
void snapshotCache(FakeDriver& device) {
    int cache{};
    const auto driver_pipeline_cache = &cache;
    const std::string driver_identity = "test";
""" + snapshot + r"""
    published = true;
}
int main() {
    FakeDriver large{DriverPayloadLimit(4) + 1};
    snapshotCache(large);
    assert(!published && !large.reads && !GpuFault::Failed());
    FakeDriver empty{0};
    snapshotCache(empty);
    assert(!published && !empty.reads);
    FakeDriver growing{32, 32, vk::Result::eIncomplete};
    snapshotCache(growing);
    assert(!published && growing.reads == 1 && !GpuFault::Failed());
    FakeDriver shrinking{32, 12};
    snapshotCache(shrinking);
    assert(!published && shrinking.reads == 1 && !GpuFault::Failed());
    FakeDriver stable;
    snapshotCache(stable);
    assert(published && stable.reads == 1);
    published = false;
    FakeDriver lost{32, 32, vk::Result::eErrorDeviceLost};
    snapshotCache(lost);
    assert(!published && GpuFault::Failed());
    std::puts("PASS bounded Vulkan cache snapshots, size changes and device failure");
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
