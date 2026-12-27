// Licensed under GPLv3 or any later version

#include <chrono>
#include <catch2/catch_test_macros.hpp>
#include "common/hitch_tracker.h"
#include "common/logging/backend.h"
#include "core/perf_stats.h"

namespace Common::Hitches {

TEST_CASE("Reading the hitch overlay preserves the logging interval", "[common][hitches]") {
    Common::Log::DisableLoggingInTests();
    const bool enabled = IsEnabled();
    SetOverlayEnabled(true);
    EndVBlank();
    EndVBlank();
    auto& calls = Detail::GpuCalls()[static_cast<std::size_t>(GpuCall::Transfer)];
    const auto previous = calls.load();
    NoteGpuCall(GpuCall::Transfer);
    const auto interval = SummaryNumber();
    for (int i = 0; i < 10; ++i) {
        CHECK(OverlayText().find("game to gpu") != std::string::npos);
        CHECK(calls.load() == previous + 1);
        CHECK(SummaryNumber() == interval);
    }
    calls.store(previous);
    SetOverlayEnabled(enabled);
    if (!enabled) {
        EndVBlank();
    }
}

TEST_CASE("Frame mean excludes warmup even without CSV storage", "[common][perf_stats]") {
    Core::PerfStats stats{0};
    double sum = 0;
    for (int i = 1; i <= 10; ++i) {
        stats.BeginSystemFrame();
        stats.EndSystemFrame(std::chrono::microseconds{i});
        if (i <= 5) {
            CHECK(stats.GetMeanFrametime() == 0.0);
        } else {
            sum += std::chrono::duration<double, std::milli>(stats.GetLastSystemFrameTime()).count();
            CHECK(stats.GetMeanFrametime() == sum / (i - 5));
        }
    }
}

} // namespace Common::Hitches
