// Licensed under GPLv3 or any later version

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include "audio_core/output_pacer.h"

namespace AudioCore {

TEST_CASE("Output pacing drains to silence and resumes both channels", "[audio_core][pacer]") {
    OutputFifo fifo;
    OutputPacer pacer;
    constexpr std::size_t frames = 256;
    std::array<s16, 2 * frames> output;
    std::array<s16, 4096 * 2> input;
    for (std::size_t i = 0; i < input.size(); i += 2) {
        input[i] = 12000;
        input[i + 1] = -12000;
    }
    for (const double speed : {1.0, 0.8, 1.2}) {
        CAPTURE(speed);
        output.fill(1);
        const auto silent = pacer.Render(fifo, output.data(), frames, speed);
        REQUIRE(silent.silent_frames == frames);
        CHECK(std::ranges::all_of(output, [](s16 sample) { return sample == 0; }));
        REQUIRE(fifo.Push(input) == input.size() / 2);
        const auto playing = pacer.Render(fifo, output.data(), frames, speed);
        REQUIRE(playing.silent_frames == 0);
        CHECK(output[2 * frames - 2] > 0);
        CHECK(output[2 * frames - 1] < 0);
        // Stop producing for long enough to exhaust the queue and the fade.
        for (int i = 0; i < 64; ++i) {
            pacer.Render(fifo, output.data(), frames, speed);
        }
    }
}

} // namespace AudioCore
