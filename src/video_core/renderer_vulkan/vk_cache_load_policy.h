// Licensed under GPLv3 or any later version
#pragma once

#include <string>

namespace Vulkan {

// An interrupted load is evidence about pipeline warmup, not about the user's PICA
// shader sources. Only isolate rebuildable driver blobs and the pipeline list.
// The retry marker is published first, so an interrupted repair cannot loop.
struct CacheLoadPolicy {
    enum class Mode { Normal, Rebuild, MemoryOnly };

    template <class Storage, class Candidates>
    static Mode Begin(Storage& storage, const std::string& flag, Candidates candidates) {
        const auto retry = flag + ".retry";
        if (storage.Exists(retry)) {
            return Mode::MemoryOnly;
        }
        if (!storage.Exists(flag)) {
            return storage.Create(flag) ? Mode::Normal : Mode::MemoryOnly;
        }
        if (!storage.Rename(flag, retry)) {
            return Mode::MemoryOnly;
        }
        for (const auto& path : candidates()) {
            if (!storage.Exists(path)) {
                continue;
            }
            // One backup per derived file. No originals are deleted.
            const auto backup = path + ".interrupted";
            if ((storage.Exists(backup) && !storage.Remove(backup)) ||
                !storage.Rename(path, backup)) {
                return Mode::MemoryOnly;
            }
        }
        return Mode::Rebuild;
    }
};

} // namespace Vulkan
