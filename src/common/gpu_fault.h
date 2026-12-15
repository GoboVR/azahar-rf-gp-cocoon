// Licensed under GPLv2 or any later version
#pragma once

#include <atomic>
#include <chrono>
#include <exception>
#include <new>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <system_error>
#include "common/logging/log.h"

// There is one active emulation session. Its first graphics fault wins until
// every owning thread has joined. Never advance a GPU tick to cancel a wait.
namespace GpuFault {

enum class Reason : int {
    None = 0,
    Device = 1001,
    Capacity = 1002,
    Driver = 1003,
    Initialization = 1004,
    HostMemory = 1005,
    HostSystem = 1006,
    Runtime = 1007,
};

struct InitializationError final : std::runtime_error {
    using std::runtime_error::runtime_error;
};
inline std::atomic<Reason> reason{Reason::None};

inline bool Failed() {
    return reason.load(std::memory_order_relaxed) != Reason::None;
}

inline void Report(Reason kind, const char* stage, const char* detail, int result = 0) {
    auto expected = Reason::None;
    if (reason.compare_exchange_strong(expected, kind)) {
        LOG_CRITICAL(Render_Vulkan, "[Compat1] fault={} stage={} result={} {}",
                     static_cast<int>(kind), stage, result, detail);
    }
}

inline void Driver(const char* stage, int result, const char* detail = "Vulkan error") {
    // VkResult values from the native API, also used by Vulkan-Hpp system_error.
    Report(result == -4 ? Reason::Device
                       : (result == -1 || result == -2 ? Reason::Capacity : Reason::Driver),
           stage, detail, result);
}

struct Cancelled final : std::exception {
    const char* what() const noexcept override { return "Graphics session cancelled"; }
};

inline void Check() {
    if (Failed()) [[unlikely]] {
        throw Cancelled{};
    }
}

template <typename F>
void Guard(const char* stage, F&& work) {
    try {
        work();
    } catch (const Cancelled&) {
        // A different thread has reported the first fault.
    } catch (const std::bad_alloc&) {
        Report(Reason::HostMemory, stage, "Host allocation failed");
    } catch (const InitializationError& error) {
        Report(Reason::Initialization, stage, error.what());
    } catch (const std::system_error& error) {
        const auto& code = error.code();
        if (std::string_view{code.category().name()} == "vk::Result") {
            Driver(stage, code.value(), error.what());
        } else {
            LOG_CRITICAL(Core, "[Stability2] stage={} category={} code={} {}", stage,
                         code.category().name(), code.value(), error.what());
            Report(Reason::HostSystem, stage, error.what(), code.value());
        }
    } catch (const std::runtime_error& error) {
        Report(Reason::Runtime, stage, error.what());
    }
}

// Opt in only for graphics jobs. Return normally to the queue so it accounts for
// completion even when the driver or compiler failed. AsyncHandle observes the
// session fault independently of the per-object success bit.
template <class Worker, class F>
void QueueWork(Worker& worker, const char* stage, F&& task) {
    worker.QueueWork([stage, work = std::forward<F>(task)]() mutable {
        try {
            Guard(stage, work);
        } catch (const std::exception& error) {
            Report(Reason::Runtime, stage, error.what());
        } catch (...) {
            Report(Reason::Runtime, stage, "Unexpected graphics worker exception");
        }
    });
}

[[noreturn]] inline void FailDriver(const char* stage, int result) {
    Driver(stage, result);
    throw Cancelled{};
}

// Separate queues use separate locks. Only actually blocked waits need a
// periodic cancellation check. A timeout alone never indicates device loss.
template <typename CV, typename Lock, typename Predicate>
bool Wait(CV& cv, Lock& lock, Predicate ready) {
    while (!ready() && !Failed()) {
        cv.wait_for(lock, std::chrono::milliseconds{100});
    }
    return !Failed();
}
} // namespace GpuFault
