// Licensed under GPLv3 or any later version
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>
#include "common/file_util.h"
#include "common/logging/log.h"
#include "common/zstd_compression.h"

namespace Core::StateIO {

// Protect the short rename sequence against a concurrent Android slot listing.
inline std::mutex slot_mutex;

inline constexpr std::size_t BlockSize = 128 * 1024;
inline constexpr std::array<u8, 4> ZstdMagic{0x28, 0xb5, 0x2f, 0xfd};

// Both directions must accept the same upper bound.
inline void CheckStateSize(std::size_t size) {
    if (!size || size > 1024ULL * 1024 * 1024) {
        throw std::runtime_error("Savestate exceeds the decompression limit or is empty");
    }
}

inline auto Reader(FileUtil::IOFile& file) {
    return [&file](u8* dst, std::size_t len) -> std::size_t {
        const auto n = file.ReadBytes(dst, len);
        if (!file.IsGood() || n > len) {
            throw std::runtime_error("I/O error reading ZSTD stream");
        }
        return n;
    };
}

struct PayloadInfo {
    u64 size{};
    std::array<u8, 4> tail{};
};

// Filled only when the caller asks for it; the timing never changes a transaction outcome.
struct CommitTiming {
    std::int64_t write_ms{};
    std::int64_t verify_ms{};
    std::int64_t publish_ms{};
};

// Validate before touching guest state. Reuse small compressed payloads instead of
// fetching them twice. Larger files retain the bounded-memory streaming path.
template <class OnChunk = std::nullptr_t>
inline std::vector<u8> Preflight(FileUtil::IOFile& file, std::size_t offset,
                                 PayloadInfo* info = nullptr, OnChunk on_chunk = nullptr) {
    constexpr std::size_t cache_limit = 8 * 1024 * 1024;
    const auto size = file.GetSize();
    if (size == offset) {
        throw std::runtime_error("Empty ZSTD stream");
    }
    if (size < offset || size - offset <= ZstdMagic.size() || file.Tell() != offset) {
        throw std::runtime_error("Missing or invalid savestate payload");
    }
    const auto payload_size = size - offset;
    const bool cache_payload = payload_size <= cache_limit;
    std::vector<u8> cached;
    if (cache_payload) {
        cached.reserve(static_cast<std::size_t>(payload_size));
    }
    auto remaining = payload_size;
    if (info) {
        info->size = size;
    }
    bool first = true;
    Common::Compression::ZstdIStreamBuf input{[&, read = Reader(file)](u8* dst, std::size_t len) {
        const auto n = read(dst, len);
        if constexpr (!std::is_same_v<OnChunk, std::nullptr_t>) {
            on_chunk(dst, n, n == remaining);
        }
        if (first) {
            if (n < ZstdMagic.size() || !std::equal(ZstdMagic.begin(), ZstdMagic.end(), dst)) {
                throw std::runtime_error("Missing or invalid savestate payload");
            }
            first = false;
        }
        if (n > remaining) {
            throw std::runtime_error("Savestate changed during read");
        }
        remaining -= n;
        // Collect the slot fingerprint in the existing read, even across a block boundary.
        if (info && remaining < info->tail.size()) {
            const auto count = std::min<std::size_t>(n, info->tail.size() - remaining);
            std::copy_n(dst + n - count, count, info->tail.end() - remaining - count);
        }
        if (cache_payload) {
            cached.insert(cached.end(), dst, dst + n);
        }
        return n;
    }};
    input.RequireSingleFrame();
    auto scratch = std::make_unique_for_overwrite<char[]>(BlockSize);
    std::size_t total = 0;
    while (const auto n = input.sgetn(scratch.get(), BlockSize)) {
        total += n;
        CheckStateSize(total);
    }
    if (total == 0 || !file.IsGood() || file.Tell() != size ||
        (cached.empty() && (file.GetSize() != size || !file.Seek(offset, SEEK_SET)))) {
        throw std::runtime_error("Incomplete or changed savestate");
    }
    return cached;
}

inline Common::Compression::ZstdIStreamBuf OpenPayload(FileUtil::IOFile& file,
                                                       std::span<const u8> cached) {
    if (cached.empty()) {
        return Common::Compression::ZstdIStreamBuf{Reader(file)};
    }
    return Common::Compression::ZstdIStreamBuf{cached};
}

inline bool Matches(const std::string& path, std::span<const u8> header, std::span<const u8> data) {
    FileUtil::IOFile file(path, "rb");
    if (!file || file.GetSize() != header.size() + data.size()) {
        return false;
    }
    auto block = std::make_unique_for_overwrite<u8[]>(BlockSize);
    for (auto bytes : {header, data}) {
        while (!bytes.empty()) {
            const auto n = std::min(BlockSize, bytes.size());
            if (file.ReadBytes(block.get(), n) != n || !file.IsGood() ||
                std::memcmp(block.get(), bytes.data(), n) != 0) {
                return false;
            }
            bytes = bytes.subspan(n);
        }
    }
    return file.Close();
}

template <typename CheckTarget>
inline CommitTiming Commit(const std::string& path, std::span<const u8> header,
                           std::span<const u8> data, CheckTarget check_target) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    CommitTiming timing;
    const auto elapsed_ms = [](Clock::time_point from, Clock::time_point to) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
    };
    const auto stage = path + ".gp-tmp";
    const bool atomic = FileUtil::CanAtomicRename();

    // A pre-existing recovery file may be the only playable state. Never reclaim it
    // just because the current file decompresses. Only this transaction owns stage.
    {
        FileUtil::IOFile file(stage, "wb");
        if (!file || file.WriteBytes(header.data(), header.size()) != header.size() ||
            file.WriteBytes(data.data(), data.size()) != data.size() || !file.IsGood() ||
            !file.Sync() || !file.Close()) {
            file.Close();
            FileUtil::Delete(stage);
            throw std::runtime_error("Failed writing temporary savestate");
        }
    }
    const auto write_done = Clock::now();
    timing.write_ms = elapsed_ms(start, write_done);
    if (!Matches(stage, header, data)) {
        FileUtil::Delete(stage);
        throw std::runtime_error("Temporary savestate failed verification");
    }
    const auto verify_done = Clock::now();
    timing.verify_ms = elapsed_ms(write_done, verify_done);

    std::scoped_lock lock{slot_mutex};
    bool old;
    try {
        old = check_target();
    } catch (...) {
        FileUtil::Delete(stage);
        throw;
    }
    if (atomic) {
        if (!FileUtil::Rename(stage, path)) {
            FileUtil::Delete(stage);
            throw std::runtime_error("Could not atomically commit savestate");
        }
        if (!FileUtil::SyncDirectory(std::string(FileUtil::GetParentPath(path)))) {
            LOG_WARNING(Core, "[SaveFix1] Directory sync unavailable after savestate rename");
        }
        timing.publish_ms = elapsed_ms(verify_done, Clock::now());
        return timing;
    }

    // SAF cannot replace an existing document atomically. Keep the old document until
    // the new one can be reopened and compared. Never open the live slot for writing.
    auto backup = path + ".gp-bak";
    if (old && FileUtil::Exists(backup)) {
        backup = path + ".gp-prev";
        if (FileUtil::Exists(backup)) {
            FileUtil::Delete(stage);
            throw std::runtime_error("Both recovery files exist. Save to another slot.");
        }
    }
    if (old && (!FileUtil::Rename(path, backup) || !FileUtil::Exists(backup) ||
                FileUtil::Exists(path))) {
        throw std::runtime_error("Failed to back up previous savestate");
    }
    const bool promoted = FileUtil::Rename(stage, path);
    if (!promoted || !Matches(path, header, data)) {
        if (old) {
            // Quarantine only a document we just promoted. If the provider reports an
            // ambiguous state, leave both documents in place rather than overwriting either.
            if (promoted && FileUtil::Exists(path) && !FileUtil::Exists(stage)) {
                FileUtil::Rename(path, stage);
            }
            if (FileUtil::Exists(path) || !FileUtil::Rename(backup, path)) {
                LOG_ERROR(Core, "[SaveFix1] Old slot retained in {} after failed rollback", backup);
            }
        }
        throw std::runtime_error("Could not confirm savestate replacement");
    }
    if (old && !FileUtil::Delete(backup)) {
        LOG_WARNING(Core, "[SaveFix1] Could not remove previous savestate backup");
    }
    timing.publish_ms = elapsed_ms(verify_done, Clock::now());
    return timing;
}

} // namespace Core::StateIO
