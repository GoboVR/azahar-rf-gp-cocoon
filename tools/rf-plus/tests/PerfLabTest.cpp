// Licensed under GPLv3 or any later version
// Standalone C++20 test with -DGP_PERFLAB and src on the include path.
#include <cassert>
#include <thread>
#include <vector>
#include "video_core/perf_lab.h"
#include "video_core/renderer_vulkan/upload_capacity.h"

using namespace VideoCore::PerfLab;

int main() {
    using Vulkan::UploadCapacity::Resolve;
    for (int value : {-1, 0, 1, 127, 129, 255, 257, 511, 512, 1024})
        assert(Resolve(value) == (512ULL << 20));
    assert(Resolve(128) == (128ULL << 20) && Resolve(256) == (256ULL << 20));
    struct Watch { Count tick, upper_bound; };
    const std::vector<Watch> old{{3, 64}, {7, 320}, {8, 448}, {10, 512}};
    assert(PendingSpan(old, 0, 128, 0) == 128);
    assert(PendingSpan(old, 3, 448, 2) == 448);
    assert(PendingSpan(old, 3, 448, 6) == 384);
    assert(PendingSpan(old, 3, 448, 7) == 128);
    assert(PendingSpan(old, 3, 448, 10) == 0);
    Collector collector;
    Window w;
    assert(!collector.Sample(w, true));
    collector.Begin();
    collector.GameFrame();
    collector.GameFrame(27);
    collector.Upload(128, 256, 512, false, false, 256);
    collector.Upload(300, 300, 512, true, false, 428);
    collector.UploadWait(Us{55});
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            for (int j = 0; j < 1000; ++j) {
                collector.FragmentLookup(j % 2 == 0);
                collector.PipelineLookup(j == 0);
                collector.RecentPipelineHit();
                collector.Record(&Window::wait, Us{j});
            }
        });
    }
    for (auto& thread : threads)
        thread.join();
    assert(collector.Sample(w, true));
    assert(w.final && w.size == 1 && w.index == 0 && w.last_frame == 27);
    assert(w.upload_calls == 2 && w.upload_bytes == 428 && w.upload_max == 300);
    assert(w.upload_end == 300 && w.upload_capacity == 512 && w.wraps == 1);
    assert(w.upload_pending == 428);
    assert(w.upload_waits == 1 && w.upload_wait_us == 55);
    assert(w.fs_hit == 2000 && w.fs_miss == 2000);
    assert(w.pl_hit == 7996 && w.pl_miss == 4 && w.pl_fast == 4000);
    assert(w.wait.calls == 4000 && w.wait.longest == 999 && w.wait.sum == 1998000);
    assert(!collector.Sample(w, true));
    collector.Begin();
    for (int i = 0; i < 250; ++i)
        collector.GameFrame();
    assert(collector.Sample(w, true));
    assert(w.size == 240 && w.dropped == 9);
    assert(!w.upload_calls && !w.upload_pending && !w.upload_wait_us && !w.last_frame);
    assert(w.index == 0 && !w.wait.calls && !w.fs_miss && !w.pl_hit);
}
