// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <chrono>
#ifdef __ANDROID__
#include <unistd.h>
#endif
#include "common/logging/log.h"
#include "common/thread.h"
#include "video_core/renderer_vulkan/vk_image_memory.h"
#include "video_core/renderer_vulkan/vk_instance.h"

#include <vk_mem_alloc.h>

namespace Vulkan {

namespace {

/// Three targets of the largest kind in use fit in one (2800x1680 with four bytes a pixel is
/// 18 MiB), and the kernel takes about a frame and a half for it where it is slow
constexpr VkDeviceSize BLOCK_SIZE = ImagePoolPolicy::BlockBytes;
/// A block is asked for ahead when less than this is free in all of them together: the size of
/// the largest image that is made here
constexpr VkDeviceSize HEADROOM = BLOCK_SIZE / 2;

double MsSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
}

} // Anonymous namespace

#ifdef GP_PERFLAB
void ImageMemory::SampleBlocks(VkDeviceSize& used, VkDeviceSize& reserved) {
    std::scoped_lock lock{mutex};
    reserved = blocks.size() * BLOCK_SIZE;
    used = reserved - free_bytes;
    reserved += retired.size() * BLOCK_SIZE;
    const auto now = ImagePoolPolicy::Clock::now();
    for (const Block& block : blocks) {
        const auto age = block.used || !low_ram ? 0 :
            std::chrono::duration_cast<std::chrono::seconds>(now - block.empty_since).count();
        LOG_INFO(Render_Vulkan, "[Memory2Pool] used={} idle_s={} blocks={} waits={} compact={}",
                 block.used, age, blocks.size(), waits, compact);
    }
}
#endif

ImageMemory::ImageMemory(const Instance& instance_) : instance{instance_} {
    // The kind of memory the allocator gives an image that is never mapped
    const VmaAllocationCreateInfo alloc_info = {
        .usage = VMA_MEMORY_USAGE_GPU_ONLY,
    };
    if (vmaFindMemoryTypeIndex(instance.GetAllocator(), ~0u, &alloc_info, &memory_type) !=
        VK_SUCCESS) {
        LOG_WARNING(Render_Vulkan, "Image memory: no kind of memory found for it, not in use");
        return;
    }
#ifdef __ANDROID__
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long page_size = sysconf(_SC_PAGESIZE);
    low_ram = pages > 0 && page_size > 0 && ImagePoolPolicy::LowRam(pages, page_size);
    LOG_INFO(Render_Vulkan, "[Memory2] pages={} page_bytes={} idle_trim={}", pages, page_size,
             low_ram);
#endif
    usable = true;
    // The first block, while the game starts
    growing = true;
    worker = std::thread([this] { Work(); });
}

ImageMemory::~ImageMemory() {
    if (worker.joinable()) {
        {
            std::scoped_lock lock{mutex};
            stop = true;
        }
        wake.notify_all();
        worker.join();
    }
    for (const Block& block : retired) {
        FreeBlock(block);
    }
    for (const Block& block : blocks) {
        // (Images that outlive this have lost their memory either way)
        vmaClearVirtualBlock(block.book);
        FreeBlock(block);
    }
    LOG_INFO(Render_Vulkan,
             "Image memory: {} images made in its blocks, {} not for it, {} times the maker "
             "waited for a block ({} with enough aggregate space), {} empty blocks reused",
             made, not_here, waits, fragmented_waits, reused);
}

VkResult ImageMemory::MakeBlock(Block& block, const char* how) {
    const VkDevice device = instance.GetDevice();
    const auto start = std::chrono::steady_clock::now();
    const VkMemoryAllocateInfo memory_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = BLOCK_SIZE,
        .memoryTypeIndex = memory_type,
    };
    const VkResult result = VULKAN_HPP_DEFAULT_DISPATCHER.vkAllocateMemory(device, &memory_info,
                                                                           nullptr, &block.memory);
    if (result != VK_SUCCESS) {
        LOG_WARNING(Render_Vulkan, "Image memory: the driver gave no block ({})",
                    static_cast<int>(result));
        return result;
    }
    const VmaVirtualBlockCreateInfo book_info = {
        .size = BLOCK_SIZE,
    };
    const VkResult book_result = vmaCreateVirtualBlock(&book_info, &block.book);
    if (book_result != VK_SUCCESS) {
        VULKAN_HPP_DEFAULT_DISPATCHER.vkFreeMemory(device, block.memory, nullptr);
        return book_result;
    }
    LOG_INFO(Render_Vulkan, "Image memory: a block of {} MiB from the driver in {:.1f} ms, {}",
             BLOCK_SIZE >> 20, MsSince(start), how);
    return VK_SUCCESS;
}

void ImageMemory::FreeBlock(const Block& block) {
    vmaDestroyVirtualBlock(block.book);
    VULKAN_HPP_DEFAULT_DISPATCHER.vkFreeMemory(instance.GetDevice(), block.memory, nullptr);
}

// Only the pool worker retires an idle spare. No GPU wait, image eviction
// or driver call on the render thread. Destroy() has already released every
// suballocation. Remove the block under the same lock used by Create().
void ImageMemory::TrimIdle(std::unique_lock<std::mutex>& lock) {
    using namespace ImagePoolPolicy;
    const auto now = Clock::now();
    if (!CanTrim(blocks.size(), free_bytes, now, last_growth, next_trim,
                 stop || growing || growth_disabled || !retired.empty())) {
        return;
    }
    const auto spare = std::find_if(blocks.begin(), blocks.end(), [&](const Block& block) {
        return !block.used && now - block.empty_since >= Idle && vmaIsVirtualBlockEmpty(block.book);
    });
    if (spare == blocks.end()) {
        return;
    }
    VkDeviceSize largest{};
    for (auto it = blocks.begin(); it != blocks.end(); ++it) {
        if (it == spare) {
            continue;
        }
        VmaDetailedStatistics stats{};
        vmaCalculateVirtualBlockStatistics(it->book, &stats);
        largest = std::max(largest, stats.unusedRangeSizeMax);
        if (largest >= 16 * MiB) {
            break;
        }
    }
    if (!IdleBlock(spare->used, spare->empty_since, now, largest)) {
        return;
    }
    const Block released = *spare;
    blocks.erase(spare);
    free_bytes -= BLOCK_SIZE;
    compact = true;
    next_trim = now + Cooldown;
    const auto remaining = blocks.size();
    lock.unlock();
    FreeBlock(released);
    LOG_INFO(Render_Vulkan, "[Memory2] released idle block, remaining={} largest_free={} KiB",
             remaining, largest >> 10);
    lock.lock();
}

void ImageMemory::ResetReuse() {
    std::scoped_lock lock{mutex};
    reuse.Reset();
    wake.notify_one();
}

// Called under mutex only after active blocks have been tried, or instead of prefetching.
// The driver has not seen a free for this memory. Keep its empty VMA book intact.
bool ImageMemory::ReuseRetired() {
    if (retired.empty()) {
        return false;
    }
    try {
        blocks.push_back(retired.back());
    } catch (const std::bad_alloc&) {
        return false;
    }
    retired.pop_back();
    if (retired.empty()) {
        reuse.Reset();
    }
    free_bytes += BLOCK_SIZE;
    ++reused;
    return true;
}

void ImageMemory::Work() {
    Common::SetCurrentThreadName("ImageMemory");
    std::unique_lock lock{mutex};
    while (true) {
        const auto ready = [this] { return stop || growing || !retired.empty(); };
        if (low_ram && blocks.size() > 1 && !growth_disabled) {
            if (!wake.wait_for(lock, std::chrono::seconds{3}, ready)) {
                TrimIdle(lock);
                continue;
            }
        } else {
            wake.wait(lock, ready);
        }
        if (stop) {
            // (Whoever waits for a block is not left waiting)
            growing = false;
            grown.notify_all();
            return;
        }
        if (!retired.empty()) {
            const auto release =
                reuse.Release(ImagePoolPolicy::Clock::now(), retired.size(), growing);
            if (release.defer) {
                wake.wait_until(lock, release.until);
                continue;
            }
            const Block gone = retired.back();
            retired.pop_back();
            if (retired.empty()) {
                reuse.Reset();
            }
            lock.unlock();
            FreeBlock(gone);
            lock.lock();
            continue;
        }
        // The call into the kernel, with nothing locked
        lock.unlock();
        Block block{};
        const VkResult result = MakeBlock(block, "ahead of need");
        lock.lock();
        if (result == VK_SUCCESS) {
            try {
                if (low_ram) {
                    block.empty_since = last_growth = ImagePoolPolicy::Clock::now();
                    compact = false;
                }
                blocks.push_back(block);
                free_bytes += BLOCK_SIZE;
            } catch (const std::bad_alloc&) {
                FreeBlock(block);
                growth_disabled = true;
                LOG_WARNING(Render_Vulkan, "Image pool bookkeeping exhausted, using VMA");
            }
        } else {
            growth_disabled = true;
            LOG_WARNING(Render_Vulkan, "Image pool growth disabled after allocation error {}",
                        static_cast<int>(result));
        }
        growing = false;
        grown.notify_all();
    }
}

bool ImageMemory::Create(const VkImageCreateInfo& info, VkImage& image, ImagePlace& place) {
    if (!usable) {
        return false;
    }
    const auto& calls = VULKAN_HPP_DEFAULT_DISPATCHER;
    const VkDevice device = instance.GetDevice();
    if (calls.vkCreateImage(device, &info, nullptr, &image) != VK_SUCCESS) {
        image = VkImage{};
        return false;
    }
    const auto give_up = [&] {
        calls.vkDestroyImage(device, image, nullptr);
        image = VkImage{};
        return false;
    };

    // What the image needs, and whether the driver would rather give it memory of its own
    VkMemoryRequirements need{};
    bool own_memory = false;
    if (calls.vkGetImageMemoryRequirements2) {
        VkMemoryDedicatedRequirements dedicated = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
        };
        VkMemoryRequirements2 requirements = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
            .pNext = &dedicated,
        };
        const VkImageMemoryRequirementsInfo2 of_image = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
            .image = image,
        };
        calls.vkGetImageMemoryRequirements2(device, &of_image, &requirements);
        need = requirements.memoryRequirements;
        own_memory = dedicated.prefersDedicatedAllocation || dedicated.requiresDedicatedAllocation;
    } else {
        calls.vkGetImageMemoryRequirements(device, image, &need);
    }
    if (own_memory || need.size > BLOCK_SIZE / 2 ||
        (need.memoryTypeBits & (1u << memory_type)) == 0) {
        std::scoped_lock lock{mutex};
        if (not_here++ == 0) {
            LOG_INFO(Render_Vulkan,
                     "Image memory: an image of {} KiB is not for the blocks ({}); such images "
                     "get their memory as before",
                     need.size >> 10,
                     own_memory                   ? "the driver wants memory of its own for it"
                     : need.size > BLOCK_SIZE / 2 ? "more than half a block"
                                                  : "another kind of memory");
        }
        return give_up();
    }

    VkDeviceSize offset = 0;
    double waited_ms = -1.0;
    {
        std::unique_lock lock{mutex};
        std::chrono::steady_clock::time_point wait_start{};
        const VmaVirtualAllocationCreateInfo want = {
            .size = need.size,
            .alignment = need.alignment,
        };
        bool waited = false;
        while (true) {
            Block* in = nullptr;
            for (Block& block : blocks) {
                if (ImageReusePolicy::CannotFit(BLOCK_SIZE - block.used, block.miss_size,
                                                block.miss_alignment, need.size, need.alignment)) {
                    continue;
                }
                const VkResult fit = vmaVirtualAllocate(block.book, &want, &place.part, &offset);
                if (fit == VK_SUCCESS) {
                    in = &block;
                    break;
                }
                // Vulkan image alignments are powers of two. A stricter alignment and
                // larger size cannot fit a hole that failed this allocation.
                if (fit == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
                    block.miss_size = need.size;
                    block.miss_alignment = need.alignment;
                }
            }
            if (in) {
                in->used += need.size;
                place.memory = in->memory;
                place.size = need.size;
                place.alignment = need.alignment;
                break;
            }
            if (!stop && ReuseRetired()) {
                continue;
            }
            if (stop || growth_disabled) {
                place = {};
                lock.unlock();
                return give_up();
            }
            if (!waited) {
                waited = true;
                waits++;
                if (free_bytes >= need.size) {
                    ++fragmented_waits;
                }
                wait_start = std::chrono::steady_clock::now();
            }
            // A single owner for growth prevents overlapping 64 MiB requests
            // if several images hit fragmented blocks together.
            if (!growing) {
                growing = true;
                wake.notify_one();
            }
            grown.wait(lock, [this] { return !growing || stop; });
        }
        if (waited) {
            waited_ms = MsSince(wait_start);
        }
        free_bytes -= need.size;
        made++;
        // Colour/depth targets arrive in bursts. Aim for space for the next pair,
        // bounded by one block. Keep the original headroom for smaller textures.
        if (!growing && !stop && !growth_disabled &&
            ImageReusePolicy::NeedsBlock(blocks, free_bytes, need.size, need.alignment, compact) &&
            !ReuseRetired()) {
            growing = true;
            wake.notify_one();
        }
    }

    if (waited_ms >= 0.0) {
        LOG_INFO(Render_Vulkan, "Image memory: an image of {} KiB waited {:.1f} ms for a block",
                 need.size >> 10, waited_ms);
    }

    if (calls.vkBindImageMemory(device, image, place.memory, offset) != VK_SUCCESS) {
        const VkImage bound = image;
        image = VkImage{};
        Destroy(bound, place);
        return false;
    }
    return true;
}

void ImageMemory::Destroy(VkImage image, ImagePlace& place) {
    VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyImage(instance.GetDevice(), image, nullptr);
    std::scoped_lock lock{mutex};
    for (auto it = blocks.begin(); it != blocks.end(); ++it) {
        if (it->memory != place.memory) {
            continue;
        }
        vmaVirtualFree(it->book, place.part);
        it->used -= place.size;
        it->miss_size = 0;
        it->miss_alignment = 0;
        free_bytes += place.size;
        if (low_ram && !it->used) {
            it->empty_since = ImagePoolPolicy::Clock::now();
        }
        // A block left empty goes back to the driver once there is a block's worth free beside
        // it and the headroom: given back sooner, it would be asked for again at the next image
        if (it->used == 0 && free_bytes >= 2 * BLOCK_SIZE + HEADROOM) {
            try {
                retired.push_back(*it);
            } catch (const std::bad_alloc&) {
                // Keep the empty block reusable if retirement cannot be queued.
                break;
            }
            blocks.erase(it);
            free_bytes -= BLOCK_SIZE;
#ifdef __ANDROID__
            // A large sum of small holes cannot serve the same aligned request again.
            // Use known failed fits only. Never walk VMA allocations on the render thread.
            if (retired.size() == 1 && !stop && !growing && !growth_disabled &&
                std::all_of(blocks.begin(), blocks.end(), [&](const Block& other) {
                    return ImageReusePolicy::CannotFit(BLOCK_SIZE - other.used, other.miss_size,
                                                       other.miss_alignment, place.size,
                                                       place.alignment);
                })) {
                reuse.Defer(ImagePoolPolicy::Clock::now());
            }
#endif
            wake.notify_one();
        }
        break;
    }
    place = {};
}

} // namespace Vulkan
