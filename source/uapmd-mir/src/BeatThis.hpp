#pragma once

#include <atomic>
#include "MirBeatGrid.hpp"
#include "MirMasterClip.hpp"

namespace uapmd_mir {

// Runs off the main thread with a snapshot of the selected clip.
MasterClip analyzeBeats(const uapmd::ProjectClipSnapshot& clip, uint32_t resolution,
                        const std::atomic<bool>& cancel, BeatGridMode mode = BeatGridMode::Automatic);

} // namespace uapmd_mir
