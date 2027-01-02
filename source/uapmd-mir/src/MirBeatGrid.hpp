#pragma once

#include <cstddef>
#include <span>
#include <vector>

namespace uapmd_mir {

enum class BeatGridMode { Automatic, Constant, FollowPerformance };

struct BeatGridPoint {
    size_t beat{};
    double seconds{};
};

// The line between consecutive points has a constant quarter-note duration.
// Include the final beat so adjacent regions share a single boundary time.
std::vector<BeatGridPoint> fitBeatGrid(std::span<const double> beats, BeatGridMode mode);

} // namespace uapmd_mir
