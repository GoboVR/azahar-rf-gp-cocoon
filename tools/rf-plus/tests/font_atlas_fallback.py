"""Run python font_atlas_fallback.py test.cpp, then compile and run with C++20.
Exercise the production allocation, cache and retry branches with a fake Vulkan device.
"""
from pathlib import Path
import sys

src = Path(__file__).resolve().parents[3] / "src"
vk = src / "video_core/renderer_vulkan"


def part(name, begin, end):
    text = (vk / name).read_text(encoding="utf8")
    start = text.index(begin)
    return text[start:text.index(end, start)]


code = r"""
#include <cassert>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#define LOG_CRITICAL(...)
#define LOG_WARNING(...)
#define LOG_INFO(...)
#define LOG_DEBUG(...)
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
"""
for name in ("common/gpu_fault.h", "video_core/heuristics/font_atlas_policy.h"):
    code += (src / name).read_text(encoding="utf8").replace(
        "#pragma once", "").replace('#include "common/logging/log.h"', "")

code += r"""
namespace vk {
struct OutOfHostMemoryError {};
struct OutOfDeviceMemoryError {};
struct CommandBuffer {};
}
namespace Common {
template<class T> T AlignUp(T n, T a) { return (n + a - 1) / a * a; }
}
namespace VideoCore {
struct SurfaceParams { u64 size; };
}
constexpr int VK_SUCCESS = 0, VK_ERROR_OUT_OF_HOST_MEMORY = -1, VK_ERROR_OUT_OF_DEVICE_MEMORY = -2;
enum class Allocation { Required, Optional };
void allocate(int result, Allocation mode) {
"""
code += part("vk_texture_runtime.cpp", "        if (result != VK_SUCCESS) [[unlikely]] {\n"
             "            if (mode == Allocation::Optional", "#ifdef GP_PERFLAB")
code += r"""
}
struct TextureRuntime {
    struct { u64 size = 256; u64 Capacity() const {return size;} } upload_buffer;
    struct { void EndRendering() {} } renderpass_cache;
    int image = 0, view = 0, commands = 0;
    TextureRuntime& GetInstance() {return *this;}
    TextureRuntime& GetScheduler() {return *this;}
    int NonCoherentAtomSize() const {return 16;}
    template<class F> void Record(F) {++commands;}
};
void InitImages(vk::CommandBuffer, int, std::array<int, 1>, std::array<int, 1>) {}
struct Surface {
    struct UiAtlas {};
    Surface(TextureRuntime& runtime, const VideoCore::SurfaceParams&, UiAtlas) {
        allocate(runtime.image, Allocation::Optional);
        if (runtime.view == -1) throw vk::OutOfHostMemoryError{};
        if (runtime.view == -2) throw vk::OutOfDeviceMemoryError{};
        if (runtime.view == -4) GpuFault::FailDriver("view", -4);
    }
    int RawImage() const {return 1;}
    int Aspect() const {return 1;}
    static std::unique_ptr<Surface> TryCreateUiAtlas(TextureRuntime&, const VideoCore::SurfaceParams&);
};
"""
code += part("vk_texture_runtime.cpp", "std::unique_ptr<Surface> Surface::TryCreateUiAtlas", "#endif")
code += r"""
using Policy = VideoCore::FontAtlasPolicy;
using T = Policy::Thresholds;
using Bytes = std::span<const u8>;
"""
code += part("vk_font_atlas.cpp", "constexpr u32 Columns", "// JNI returns")
code += r"""
namespace UiHd {
bool fail = true;
std::vector<u8> DrawGlyphs(const std::u16string& text, u32 w, u32 h, bool) {
    if (fail) return {};
    std::vector<u8> tiles((text.size()+31)/32 * 32 * w * h);
    for (u32 i=0; i<text.size(); ++i) {
        if (text[i] == u'X') continue; // Missing glyph.
        auto* p = tiles.data() + TileOffset(i,w,h);
        for (u32 y=h/2-4; y<h/2+4; ++y)
            std::fill_n(p+y*w*Columns+w/2-4, 8, 255);
    }
    return tiles;
}
}
"""
code += part("vk_font_atlas.cpp", "std::vector<u8> DrawTiles(", "} // namespace")
code += r"""
void testPunctuation() {
    using Cell = Policy::Cell;
    UiHd::fail = false;
    constexpr u32 w=64, h=16, pitch=w*T::SCALE;
    std::vector<u8> mask(w*h);
    const Cell high{0x201c,0,0,16,16}, low{'.',16,0,4,16}, missing{'X',20,0,4,16};
    const Cell blank{0x3002,24,0,16,16}, vertical{0x2026,40,0,16,16};
    mask[1*w+2]=mask[2*w+3]=255;
    mask[12*w+17]=mask[13*w+18]=255;
    mask[13*w+21]=255;
    for (u32 y=2; y<14; ++y) mask[y*w+45]=255;
    Policy::Page page{w,h,8,1,{}, {high,low,missing,blank,vertical}};
    const auto result=Redraw(page,mask,w,h);
    assert(result.size()==w*h*16);
    const auto ink=[&](Cell c){
        return Measure(result.data()+c.x*T::SCALE,pitch,c.w*T::SCALE,c.h*T::SCALE,128);
    };
    const auto a=ink(high), b=ink(low);
    assert(a.x==8 && a.y==52 && a.w==8 && a.h==8);
    assert(b.x==4 && b.y==8 && b.w==8 && b.h==8);
    assert(ink(blank).w==0 && ink(missing).w!=0 && ink(vertical).h==48);
    // A shared punctuation cell has no unique replacement glyph. A solid
    // neighbour just outside it must not paint the transparent first column.
    auto shared = page;
    auto adjacent = mask;
    shared.contours = {{0,56,0,8,16}};
    for (u32 y=0; y<h; ++y)
        adjacent[y*w+55] = adjacent[y*w+60] = 255;
    const auto isolated = Redraw(shared,adjacent,w,h);
    assert(isolated.size()==result.size());
    for (u32 y=0; y<h*T::SCALE; ++y) {
        assert(isolated[y*pitch+56*T::SCALE]==0);
        assert(isolated[y*pitch+60*T::SCALE+1]==255);
        assert(isolated[y*pitch+56*T::SCALE-1]>0);
    }
    // Isolate cell writes, including a tile in the second JNI row.
    page.marks.assign(32,blank);
    page.marks.push_back(low);
    std::vector<u8> out(result.size(),17);
    assert(RedrawMarks(page,mask,w,h,out)==1);
    assert(out[15*pitch+68]==255 && out[15*pitch+63]==17 && out[15*pitch+80]==17);
    assert(out[79]==0);
    page.marks={blank,missing,vertical,{0x3002,60,0,16,16}};
    assert(Redraw(page,mask,w,h).empty());
    std::cout<<"PASS punctuation bearings, narrow cells, blank/missing/vertical fallback and isolation\n";
}
void testGlyphRetry() {
    using P = VideoCore::FontAtlasPolicy;
    struct Result { P::Key key; std::size_t revision; std::vector<u8> alpha; };
    P policy;
    P::Cache cache;
    const P::Key key{1, 1};
    auto pending = std::async(std::launch::async, [&] {
        return Result{key, policy.Revision(), DrawTiles(u"X", 64, 64)};
    });
    pending.wait();
    const u64 frame = 1;
    auto poll = [&] {
"""
code += part("vk_font_atlas.cpp", "    Result result{};", "    const auto device = runtime")
code += r"""
        assert(false);
    };
    poll();
    assert(!policy.CanAttempt(frame + P::Thresholds::RETRY_FRAMES - 1));
    assert(policy.CanAttempt(frame + P::Thresholds::RETRY_FRAMES));
    assert(!cache.Find(key, policy.Revision()));
    pending = std::async(std::launch::async, [&] {
        return Result{key, policy.Revision()+1, {255}};
    });
    poll(); // A result from another mapping must not reach the Vulkan upload.
    assert(!cache.Find(key, policy.Revision()));
    UiHd::fail = false;
    assert(!DrawTiles(u"X", 64, 64).empty()); // Valid all-zero tiles are not JNI errors.
}
int main() {
    testGlyphRetry();
    testPunctuation();
    using P = VideoCore::FontAtlasPolicy;
    using GpuFault::Guard, GpuFault::Reason, GpuFault::reason;
    P policy;
    P::Cache cache;
    std::array<std::unique_ptr<Surface>, P::Thresholds::MAX_IMAGES> images;
    std::future<void> pending;
    const P::Key key{1, 1};
    auto lookup = [&](u64 frame) -> Surface* {
"""
code += part("vk_font_atlas.cpp", "    const auto revision = policy.Revision();", "    const u32 size = key.width")
code += r"""
        return nullptr;
    };
    policy.Started(0);
    // Only a completed scan can reject a key. A miss is scoped to that revision.
    assert(!lookup(1) && !policy.Finished());
    assert(!cache.Find(key, policy.Revision()));
    policy.Inspect({}, nullptr);
    assert(policy.Finished());
    for (unsigned i = 128; i < P::Thresholds::RETRY_FRAMES; ++i)
        assert(!lookup(i) && policy.Finished());
    assert(cache.Find(key, policy.Revision()) == P::Thresholds::MAX_IMAGES);
    assert(!cache.Find(key, policy.Revision() + 1));
    assert(!lookup(P::Thresholds::RETRY_FRAMES) && !policy.Finished());
    assert(policy.Background());

    TextureRuntime runtime;
    VideoCore::SurfaceParams params{256};
    auto create = [&] { return Surface::TryCreateUiAtlas(runtime, params); };
    runtime.upload_buffer.size = 255;
    assert(!create());
    runtime.upload_buffer.size = 256;
    for (int failure : {-1, -2}) {
        runtime.image = failure;
        Guard("mask", [&] { assert(!create()); });
        assert(!GpuFault::Failed());
        runtime.image = 0;
        runtime.view = failure;
        Guard("mask view", [&] { assert(!create()); });
        assert(!GpuFault::Failed());
        runtime.view = 0;
        Guard("required", [&] { allocate(failure, Allocation::Required); });
        assert(reason == Reason::Capacity);
        reason = Reason::None;
    }
    runtime.image = -4;
    Guard("device", [&] { create(); });
    assert(reason == Reason::Device);
    reason = Reason::None;
    runtime.image = 0;
    runtime.view = -4;
    Guard("device", [&] { create(); });
    assert(reason == Reason::Device);
    reason = Reason::None;
    assert(runtime.commands == 0);
    runtime.view = 0;
    assert(create() && runtime.commands == 1);

    policy.Inspect({}, nullptr);
    const auto resident = cache.Save(key);
    images[resident] = create();
    assert(lookup(600) == images[resident].get() && policy.Finished());
    assert(lookup(10000) == images[resident].get() && !policy.Finished());
    policy.Inspect({}, nullptr);
    cache.Reset();
    cache.Reject(key, policy.Revision());
    assert(!lookup(20000) && !policy.Finished());
    std::cout << "PASS async glyph retry, unchanged draw, staging capacity, image/view OOM, required OOM, device loss and recovery\n";
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf8")
