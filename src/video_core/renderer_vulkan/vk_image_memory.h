// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
#include "common/common_types.h"
#include "video_core/renderer_vulkan/image_pool_policy.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_image_reuse_policy.h"

VK_DEFINE_HANDLE(VmaVirtualBlock)
VK_DEFINE_NON_DISPATCHABLE_HANDLE(VmaVirtualAllocation)

namespace Vulkan {

class Instance;

/// Where an image has its memory, if it has it from ImageMemory
struct ImagePlace {
    /// The memory of the block it is in
    VkDeviceMemory memory{};
    /// What the block's bookkeeping calls its part
    VmaVirtualAllocation part{};
    VkDeviceSize size{};
    VkDeviceSize alignment{};

    explicit operator bool() const {
        return memory != VkDeviceMemory{};
    }
};

/**
 * Device memory for the images of surfaces, in blocks that a thread of its own asks the driver
 * for ahead of need.
 *
 * The kernel hands over memory at a few hundred megabytes a second (an Adreno 722 device: 100 ms
 * for the 256 MiB block the allocator asks for once its smaller ones are full), and it did that
 * on the thread that made the image that no longer fit: the thread that decodes the game's
 * commands, in the middle of a frame, with the game waiting for that frame. Here a block is
 * asked for when the free space falls under a mark, by a thread nothing waits for, and no lock
 * is held meanwhile: the thread that makes images finds room that is already there. Only when
 * images take up more at once than was kept ahead does it wait, for the block under way or for
 * one it asks for itself, as it used to for every block.
 *
 * Within a block the allocator's own bookkeeping is used (a virtual block). Images of more than
 * half a block, and those the driver wants to give memory of their own, are not made here.
 */
class ImageMemory {
public:
    explicit ImageMemory(const Instance& instance, VkDeviceSize block_size = 64ull << 20);
    ~ImageMemory();

    ImageMemory(const ImageMemory&) = delete;
    ImageMemory& operator=(const ImageMemory&) = delete;

    /// Makes the image, with its memory from a block. False if it is not one for here or there
    /// is no memory: nothing is made then, and the caller makes it as before.
    bool Create(const VkImageCreateInfo& info, VkImage& image, ImagePlace& place);

    /// Destroys an image made here and frees its part of the block
    void Destroy(VkImage image, ImagePlace& place);
    void ResetReuse();
#ifdef GP_PERFLAB
    void SampleBlocks(VkDeviceSize& used, VkDeviceSize& reserved);
#endif

private:
    struct Block {
        VkDeviceMemory memory{};
        VmaVirtualBlock book{};
        VkDeviceSize used{};
        ImagePoolPolicy::Time empty_since{};
        // A failed aligned fit stays impossible until a range in this block is freed.
        VkDeviceSize miss_size{};
        VkDeviceSize miss_alignment{};
    };

    /// Asks the driver for a block; `how` says for the log who does
    VkResult MakeBlock(Block& block, const char* how);
    void FreeBlock(const Block& block);
    bool ReuseRetired();
    /// The thread that asks ahead, and gives back the blocks left empty
    void Work();
    void TrimIdle(std::unique_lock<std::mutex>& lock);
    bool low_ram{};
    bool compact{};
    ImagePoolPolicy::Time last_growth{};
    ImagePoolPolicy::Time next_trim{};

    const Instance& instance;
    VkDeviceSize block_size{};
    VkDeviceSize headroom{};
    u32 memory_type{};
    bool usable{};

    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable grown;
    std::vector<Block> blocks;
    /// Empty blocks remain reusable until the worker takes ownership under mutex.
    std::vector<Block> retired;
    ImageReusePolicy reuse;
    u32 reused{};
    u32 fragmented_waits{};
    /// What is free in all the blocks together
    VkDeviceSize free_bytes{};
    /// A block is being asked for ahead
    bool growing{};
    // A failed growth leaves remaining blocks reusable. Never race the fallback
    // allocator for another 64 MiB in the same pool after a driver failure.
    bool growth_disabled{};
    bool stop{};
    /// For the log: images made here, images not for here, times the maker had to wait
    u32 made{};
    u32 not_here{};
    u32 waits{};
    std::thread worker;
};

} // namespace Vulkan
