// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include "common/common_types.h"
#include "core/memory/page_address.h"

namespace Memory {

// A GPU clear may briefly replace a whole color target. During that interval
// neither guest reads nor previously submitted deliveries may bypass the clear.
struct LateReadPermit {
    enum class State : u8 { Active, Suspended, Revoked };
    std::atomic<State> state{State::Active};

    // A command can be reported complete before its writes have been decoded.
    // Keep delivery and eligibility separate from permission to bypass the decoder.
    std::atomic<u64> blocked_until{};

    bool Readable() const {
        // Observe decoder completion before testing the state it published.
        return blocked_until.load() == 0 && Active();
    }
    bool Active() const {
        return state.load() == State::Active;
    }
    bool Revoked() const {
        return state.load() == State::Revoked;
    }
    bool Revoke() {
        return !Revoked() && state.exchange(State::Revoked) != State::Revoked;
    }
};

/**
 * Late small readbacks policy & delivery queue (isolated from MemorySystem).
 *
 * For small surfaces the game reads back every frame, the rasterizer posts bytes asynchronously
 * (Post) and they are copied into guest memory at the next VBlank (Apply) while the game's
 * reads of that range are exempted from waiting on the GPU (IsExempt).
 *
 * Thread discipline:
 *  - `ranges` and `vblank`: Emulation thread mutates; `write_guard_mutex` protects structural
 *    mutations of `ranges` because RefreshWriteGuard reads `ranges` under `write_guard_mutex`.
 *  - `pending` and `has_pending`: Any thread posts under `mutex`; Emulation thread swaps in Apply.
 *  - Owned by value inside MemorySystem::Impl; zero virtual dispatch, inline hot path.
 */
class LateWrites {
public:
    struct Thresholds {
        /// VBlanks without a late write after which a stretch is read the usual way again
        /// (tuned for per-frame small GPU readbacks such as lens flare / visibility queries).
        static constexpr u64 RANGE_VBLANKS = 12;
        /// Maximum simultaneous late-readback stretches tracked before evicting the oldest.
        static constexpr std::size_t MAX_RANGES = 16;
    };

    // A new ticket is issued on reuse, even for the exact same address and size.
    using Ticket = std::shared_ptr<LateReadPermit>;

    u64 VBlank() const {
        return vblank;
    }

    // Called with the decoder idle. A full writeback supersedes older readbacks,
    // but the GPU guard still measures its deadlines on the same VBlank clock.
    template <typename RefreshFn>
    void Discard(std::mutex& ranges_mutex, RefreshFn&& on_refresh) {
        std::vector<Range> removed;
        {
            std::scoped_lock lock{ranges_mutex};
            for (const auto& range : ranges)
                range.ticket->Revoke();
            removed.swap(ranges);
        }
        {
            std::scoped_lock lock{mutex};
            pending.clear();
            has_pending.store(false, std::memory_order_relaxed);
        }
        for (const auto& range : removed) {
            on_refresh(range.addr, range.size);
        }
    }

    void Reset(std::mutex& ranges_mutex) {
        Discard(ranges_mutex, [](PAddr, u32) {});
        vblank = 0;
    }

    u64 AdvanceVBlank() {
        return ++vblank;
    }

    // Caller holds the ranges mutex. Clear a bit only if one readable permit covers
    // the entire cell (64 bytes) or the individual byte of an edge cell.
    template <u32 BytesPerBit>
    [[nodiscard]] u64 FilterReadMask(u64 start, u64 mask) const {
        static_assert(BytesPerBit == 1 || BytesPerBit == 64);
        if (mask == 0) {
            return 0;
        }
        const u64 end = start + 64 * BytesPerBit;
        for (const auto& range : ranges) {
            const u64 limit = u64{range.addr} + range.size;
            if (limit <= start || range.addr >= end || !range.ticket->Readable()) {
                continue;
            }
            const u64 first = (std::max<u64>(range.addr, start) - start + BytesPerBit - 1) /
                              BytesPerBit;
            const u64 past = (std::min(limit, end) - start) / BytesPerBit;
            if (first < past) {
                mask &= ~ByteMask(static_cast<u32>(first), static_cast<u32>(past - 1));
            }
        }
        return mask;
    }

    template <typename WaitFn>
    bool IsExempt(PAddr paddr, u32 size, WaitFn&& wait) const {
        for (const Range& range : ranges) {
            if (paddr < range.addr || u64{paddr} + size > u64{range.addr} + range.size ||
                vblank - range.last_vblank > Thresholds::RANGE_VBLANKS)
                continue;
            const auto& ticket = *range.ticket;
            // The decoder may resume or revoke the permit while we wait. Never
            // touch the rasterizer here, later commands can still be running.
            if (const u64 seq = ticket.blocked_until.load()) {
                if (ticket.Revoked())
                    continue;
                wait(seq);
                if (ticket.Readable())
                    return true;
            } else if (ticket.Active()) {
                return true;
            }
        }
        return false;
    }

    bool IsExempt(PAddr paddr, u32 size) const {
        return IsExempt(paddr, size, [](u64) {});
    }

    template <typename RefreshFn>
    Ticket ExemptReads(PAddr addr, u32 size, std::mutex& ranges_mutex, RefreshFn&& on_refresh) {
        if (!size)
            return {};
        std::optional<Range> dropped;
        Ticket ticket;
        {
            std::scoped_lock lock{ranges_mutex};
            auto it = std::ranges::find_if(ranges, [&](const Range& r) {
                return r.addr == addr && r.size == size;
            });
            if (it != ranges.end() && it->ticket->Active() &&
                vblank - it->last_vblank <= Thresholds::RANGE_VBLANKS) {
                it->last_vblank = vblank;
                return it->ticket;
            }
            ticket = std::make_shared<LateReadPermit>();
            if (it == ranges.end() && ranges.size() == Thresholds::MAX_RANGES) {
                it = std::ranges::find_if(ranges, [](const Range& r) {
                    return r.ticket->Revoked();
                });
                if (it == ranges.end())
                    it = ranges.begin();
            }
            if (it != ranges.end()) {
                it->ticket->Revoke();
                dropped = *it;
                ranges.erase(it);
            }
            ranges.push_back({addr, size, vblank, ticket});
        }
        if (dropped && (dropped->addr != addr || dropped->size != size))
            on_refresh(dropped->addr, dropped->size);
        on_refresh(addr, size);
        return ticket;
    }

    // Emulation thread, before early completion. Even a suspended permit can be
    // resumed by an older draw while the new command is still queued.
    template <typename RefreshFn>
    bool BlockReads(u64 seq, std::span<const std::pair<PAddr, u32>> writes, RefreshFn&& refresh,
                    bool incomplete = false) {
        bool blocked = false;
        for (const auto& range : ranges) {
            if (range.ticket->Revoked())
                continue;
            if (!incomplete && !std::ranges::any_of(writes, [&](const auto& write) {
                    const auto [addr, size] = write;
                    return size && addr < u64{range.addr} + range.size &&
                           range.addr < u64{addr} + size;
                }))
                continue;
            if (range.ticket->blocked_until.exchange(seq) == 0)
                refresh(range.addr, range.size);
            blocked = true;
        }
        return blocked;
    }

    // Decoder thread. Only release the last overlapping command. Refreshing
    // a guard acquires ranges_mutex itself, so defer it until after the walk.
    template <typename RefreshFn>
    void UnblockReads(u64 seq, std::mutex& ranges_mutex, RefreshFn&& refresh) {
        std::array<std::pair<PAddr, u32>, Thresholds::MAX_RANGES> changed;
        std::size_t count = 0;
        {
            std::scoped_lock lock{ranges_mutex};
            for (const auto& range : ranges) {
                auto& ticket = *range.ticket;
                if (ticket.blocked_until.load(std::memory_order_relaxed) != seq)
                    continue;
                u64 expected = seq;
                if (ticket.blocked_until.compare_exchange_strong(expected, 0) && ticket.Active())
                    changed[count++] = {range.addr, range.size};
            }
        }
        for (std::size_t i = 0; i < count; ++i)
            refresh(changed[i].first, changed[i].second);
    }

    // Serialize with the final copy. A concurrent expiry or discard is permanent.
    bool SetSuspended(const Ticket& ticket, bool suspend) {
        using State = LateReadPermit::State;
        std::scoped_lock lock{mutex};
        auto expected = suspend ? State::Active : State::Suspended;
        const auto desired = suspend ? State::Suspended : State::Active;
        return ticket->state.compare_exchange_strong(expected, desired);
    }

    bool Revoke(const Ticket& ticket) {
        std::scoped_lock lock{mutex};
        return ticket->Revoke();
    }

    void Post(PAddr addr, std::vector<u8>&& bytes, const Ticket& ticket) {
        std::scoped_lock lock{mutex};
        if (!ticket->Active())
            return;
        pending.push_back({addr, std::move(bytes), ticket});
        has_pending.store(true, std::memory_order_release);
    }

    template <typename GetPtrFn, typename RefreshFn, typename WrittenFn>
    void Apply(std::mutex& ranges_mutex, GetPtrFn&& get_ptr, RefreshFn&& on_refresh,
               WrittenFn&& on_written) {
        if (has_pending.load(std::memory_order_acquire)) {
            std::vector<Write> writes;
            {
                std::scoped_lock lock{mutex};
                writes.swap(pending);
                has_pending.store(false, std::memory_order_relaxed);
            }
            for (const auto& [addr, bytes, ticket] : writes) {
                auto range = std::ranges::find(ranges, ticket, &Range::ticket);
                if (range == ranges.end() || addr < range->addr ||
                    u64{addr} + bytes.size() > u64{range->addr} + range->size ||
                    vblank - range->last_vblank > Thresholds::RANGE_VBLANKS + 1)
                    continue;

                u8* const target = get_ptr(addr);
                bool copied;
                {
                    // A clear can suspend delivery between Post and this VBlank.
                    // Losing the copy must also invalidate the right to read old RAM.
                    std::scoped_lock lock{mutex};
                    copied = target && ticket->Active();
                    if (copied) {
                        std::memcpy(target, bytes.data(), bytes.size());
                        range->last_vblank = vblank;
                    } else if (!ticket->Revoke()) {
                        continue;
                    }
                }
                if (copied)
                    on_written(addr, static_cast<u32>(bytes.size()));
                else
                    on_refresh(range->addr, range->size);
            }
        }
        // Keep the existing one-VBlank delivery grace before stopping future downloads.
        bool prune = false;
        for (const Range& range : ranges) {
            if (vblank - range.last_vblank > Thresholds::RANGE_VBLANKS && range.ticket->Revoke())
                on_refresh(range.addr, range.size);
            prune = prune || range.ticket->Revoked();
        }
        // Decoder guard walks share this lock. Never call on_refresh while holding it.
        if (prune) {
            std::scoped_lock lock{ranges_mutex};
            std::erase_if(ranges, [](const Range& r) { return r.ticket->Revoked(); });
        }
    }

private:
    struct Range {
        PAddr addr{};
        u32 size{};
        u64 last_vblank{};
        Ticket ticket;
    };

    struct Write {
        PAddr addr;
        std::vector<u8> bytes;
        Ticket ticket;
    };
    std::vector<Range> ranges;
    u64 vblank{};
    std::mutex mutex;
    std::vector<Write> pending;
    std::atomic<bool> has_pending{false};
};

} // namespace Memory
