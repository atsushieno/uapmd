#pragma once

#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <uapmd-engine/uapmd-engine.hpp>

namespace uapmd_mir {

// All times are ticks from position. Use the same events for the MIDI 2.0
// stream and the timeline metadata so playback and project reload agree.
struct MasterClip {
    uapmd::TimelinePosition position;
    uint32_t tick_resolution{};
    double bpm{};
    uint64_t end_tick{};
    std::vector<uapmd::MidiTempoChange> tempos;
    std::vector<uapmd::MidiTimeSignatureChange> signatures;
    std::vector<std::pair<uint64_t, std::string>> chords;

    uapmd::TimelineFacade::ClipAddResult insert(uapmd::TimelineFacade& timeline, const std::string& name);
};

// libsonare and librosa.cpp report seconds. Beat This! already has an
// integral beat index and can build MasterClip directly.
#if UAPMD_ENABLE_MIR_ANALYSIS
struct AnalysisResult {
    uapmd::TimelinePosition position;
    uint32_t tick_resolution{480};
    int64_t duration_samples{0};
    double sample_rate{0.0};
    double bpm{120.0};
    uint8_t time_signature_numerator{4};
    uint8_t time_signature_denominator{4};
    std::vector<std::tuple<double, uint8_t, uint8_t>> time_signatures;
    std::vector<std::pair<double, double>> tempo_points;
    std::vector<std::pair<double, std::string>> chords;

    MasterClip toMasterClip() const;
};
#endif

bool intervalsOverlap(const uapmd::ProjectClipSnapshot& left, const uapmd::ProjectClipSnapshot& right);

} // namespace uapmd_mir
