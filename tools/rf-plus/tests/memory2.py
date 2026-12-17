"""Generate the Memory2 C++20 host test. Compile with -Isrc and assertions enabled."""
from pathlib import Path
import sys

vk = Path(__file__).resolve().parents[3] / "src/video_core/renderer_vulkan"
impl = (vk / "vk_image_memory.cpp").read_text(encoding="utf8")
header = (vk / "vk_image_memory.h").read_text(encoding="utf8")


def function(name, result="void"):
    start = impl.index(result + " ImageMemory::" + name + "(")
    return impl[start:impl.index("\n}", start) + 2] + "\n"


code = r"""
#include <cassert>
#include <cstdio>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <vector>
#include <atomic>
#include "video_core/renderer_vulkan/image_pool_policy.h"
#include "video_core/renderer_vulkan/vk_image_reuse_policy.h"
using namespace Vulkan;
using namespace std::chrono_literals;
using namespace Vulkan::ImagePoolPolicy;
using VkDeviceSize = Size;
using VkDeviceMemory = int;
using VkResult = int;
constexpr auto BLOCK_SIZE=BlockBytes;
constexpr int VK_SUCCESS=0;
#define LOG_INFO(...) ((void)0)
#define LOG_WARNING(...) ((void)0)
namespace Common {void SetCurrentThreadName(const char*){}}
struct Book {bool empty; Size largest;};
using VmaVirtualBlock=Book*;
struct VmaDetailedStatistics {Size unusedRangeSizeMax;};
bool vmaIsVirtualBlockEmpty(Book* book) {return book->empty;}
void vmaCalculateVirtualBlockStatistics(Book* b,VmaDetailedStatistics* out) {
    out->unusedRangeSizeMax=b->largest;
}
struct {
    void vkFreeMemory(int,int,void*) {assert(false);}
} VULKAN_HPP_DEFAULT_DISPATCHER;
struct ImageMemory {
"""
code += header[header.index("    struct Block {"):header.index("    /// Asks the driver")]
code += r"""
    bool stop{},growing{},growth_disabled{},low_ram{true},compact{};
    std::vector<Block> blocks;
    std::vector<Block> retired;
    ImageReusePolicy reuse;
    unsigned reused{};
    bool ReuseRetired();
    void ResetReuse();
    std::mutex mutex;
    std::condition_variable wake,grown;
    Time last_growth{},next_trim{};
    Size free_bytes{};
    struct {int GetDevice() const {return 0;}} instance;
    int frees{};
    Book fresh{true,BlockBytes};
    void TrimIdle(std::unique_lock<std::mutex>&);
    void Work();
    std::unique_lock<std::mutex>* verify_lock{};
    void FreeBlock(const Block& b) {
        if(verify_lock) assert(!verify_lock->owns_lock());
        std::scoped_lock lock{mutex};
        assert(b.used==0 && b.book->empty);
        for (auto& other:blocks) assert(other.memory!=b.memory);
        ++frees;
        grown.notify_all();
    }
    int MakeBlock(Block& block,const char*) {
        block.memory=3;
        block.book=&fresh;
        return VK_SUCCESS;
    }
};
"""
code += function("TrimIdle") + function("Work")
code += function("ReuseRetired", "bool") + function("ResetReuse")
code += r"""
int main(){
    static_assert(!LowRam(0,4096) && !LowRam(4096,0));
    static_assert(LowRam(1048576,4096) && LowRam(262144,16384));
    static_assert(!LowRam(1048577,4096) && !LowRam(393216,16384));
    static_assert(Reserve(1,false)==32*MiB && Reserve(1,true)==16*MiB);
    static_assert(Reserve(18*MiB,true)==36*MiB && Reserve(32*MiB,true)==BlockBytes);
    Time now=Clock::now(),old=now-30s;
    assert(!CanTrim(1,BlockBytes,now,old,old,false));
    assert(!CanTrim(2,88*MiB-1,now,old,old,false));
    assert(!CanTrim(2,88*MiB,now,now-11s,old,false));
    assert(CanTrim(2,88*MiB,now,now-12s,now,false));
    ImageMemory pool;
    std::unique_lock lock{pool.mutex};
    pool.verify_lock=&lock;
    Book first{false,28*MiB},spare{true,BlockBytes};
    pool.blocks={{1,&first,36*MiB,old},{2,&spare,0,old}};
    pool.free_bytes=92*MiB;
    pool.last_growth=old;
    auto reject=[&]{
        pool.TrimIdle(lock);
        assert(pool.frees==0 && pool.blocks.size()==2 && pool.free_bytes==92*MiB);
    };
    for(bool* flag : {&pool.stop,&pool.growing,&pool.growth_disabled}) {
        *flag=true;reject();*flag=false;
    }
    pool.retired.push_back({4,&spare});reject();pool.retired.clear();
    spare.empty=false;reject();spare.empty=true;
    pool.blocks[1].used=4;reject();pool.blocks[1].used=0;
    pool.blocks[1].empty_since=now;reject();pool.blocks[1].empty_since=old;
    first.largest=15*MiB;reject();first.largest=28*MiB;
    pool.TrimIdle(lock);
    assert(pool.frees==1 && pool.blocks.size()==1 && pool.blocks[0].memory==1);
    assert(pool.free_bytes==28*MiB && pool.compact && pool.next_trim>=now+90s);
    pool.verify_lock=nullptr;
    pool.growing=true;
    std::thread worker([&]{pool.Work();});
    assert(pool.grown.wait_for(lock,3s,[&]{return !pool.growing;}));
    assert(!pool.compact && pool.free_bytes==92*MiB && pool.blocks.size()==2);
    pool.blocks[1].empty_since=pool.last_growth=old;
    pool.TrimIdle(lock);
    assert(pool.frees==1); // regrowth cannot immediately trigger another trim
    pool.next_trim=old;
    assert(pool.grown.wait_for(lock,7s,[&]{return pool.frees==2;}));
    pool.stop=true;
    pool.wake.notify_one();
    lock.unlock();
    worker.join();
    assert(pool.blocks.size()==1 && pool.free_bytes==28*MiB);
    // The back of the queue drains first. Its only deferred block can be reclaimed
    // exactly once, with an intact VMA book and exactly one block of free space.
    ImageMemory pending;
    std::unique_lock pending_lock{pending.mutex};
    Book other{true,BlockBytes};
    pending.retired={{5,&spare},{6,&other}};
    pending.reuse.Defer(Clock::now());
    std::thread releaser([&]{ pending.Work(); });
    assert(pending.grown.wait_for(pending_lock,2s,[&]{return pending.frees==1;}));
    assert(pending.retired.size()==1 && pending.retired.back().memory==5);
    assert(pending.ReuseRetired() && !pending.ReuseRetired());
    assert(pending.blocks.size()==1 && pending.blocks.front().book==&spare);
    assert(pending.free_bytes==BlockBytes && pending.reused==1);
    assert(!pending.reuse.Release(Clock::now(),1,false).defer);
    pending.retired.push_back({7,&other});
    pending.reuse.Defer(Clock::now());
    pending_lock.unlock();
    pending.ResetReuse();
    pending_lock.lock();
    assert(pending.grown.wait_for(pending_lock,2s,[&]{return pending.frees==2;}));
    assert(pending.retired.empty() && !pending.ReuseRetired());
    pending.stop=true;
    pending.wake.notify_one();
    pending_lock.unlock();
    releaser.join();
    std::puts("Memory2: RAM boundary, trim, regrowth, reuse, worker handoff, reset and shutdown passed");
}
"""
Path(sys.argv[1]).write_text(code, encoding="utf8")
