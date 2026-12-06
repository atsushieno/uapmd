#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>

namespace uapmd {
    class RenderBlockPacing {
    public:
        using Clock = std::chrono::steady_clock;

        explicit RenderBlockPacing(int32_t sampleRate) : sample_rate_(sampleRate) {}

        Clock::time_point nextBlockTime() const { return next_block_time_; }

        void beginBlock(uint32_t frames) {
            const auto duration = std::chrono::duration<double>(static_cast<double>(frames) / sample_rate_);
            // Measure from the actual start so an overrun never dispatches a burst of blocks.
            next_block_time_ = Clock::now() + std::chrono::ceil<Clock::duration>(duration);
        }

    private:
        int32_t sample_rate_;
        Clock::time_point next_block_time_{Clock::time_point::min()};
    };

    // Render workers wait between blocks, outside DSP and graph mutation guards.
    template<class ShouldCancel>
    bool waitForRenderBlock(RenderBlockPacing::Clock::time_point deadline, ShouldCancel shouldCancel) {
        while (!shouldCancel()) {
            const auto now = RenderBlockPacing::Clock::now();
            if (now >= deadline)
                return true;
            std::this_thread::sleep_until(std::min(deadline, now + std::chrono::milliseconds(5)));
        }
        return false;
    }
}
