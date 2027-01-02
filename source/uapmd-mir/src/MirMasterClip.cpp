#include "MirMasterClip.hpp"
#include "MirTempoMap.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <limits>
#include <umppi/umppi.hpp>

namespace uapmd_mir {
namespace {

constexpr uint8_t kTempoGroup = 0;
constexpr uint8_t kTempoChannel = 0;

double clampBpm(double bpm) {
    return std::clamp(bpm, 0.0001, 960.0);
}

uint32_t bpmToTenNanoseconds(double bpm) {
    return static_cast<uint32_t>(std::clamp(
        6000000000.0 / clampBpm(bpm), 1.0,
        static_cast<double>(std::numeric_limits<uint32_t>::max())));
}

void appendUmp(std::vector<uapmd_ump_t>& events, std::vector<uint64_t>& ticks,
               const umppi::Ump& ump, uint64_t tick) {
    const auto count = ump.getSizeInInts();
    const std::array<uint32_t, 4> words{ump.int1, ump.int2, ump.int3, ump.int4};
    for (int index = 0; index < count; ++index) {
        events.push_back(words[static_cast<size_t>(index)]);
        ticks.push_back(tick);
    }
}

void appendDelta(std::vector<uapmd_ump_t>& events, std::vector<uint64_t>& ticks,
                 uint64_t delta, uint64_t absoluteTick) {
    appendUmp(events, ticks,
               umppi::Ump(umppi::UmpFactory::deltaClockstamp(
                   static_cast<uint32_t>(std::min<uint64_t>(delta, 0xFFFFFu)))),
               absoluteTick);
}

} // namespace

uapmd::TimelineFacade::ClipAddResult MasterClip::insert(
        uapmd::TimelineFacade& timeline, const std::string& name) {
    std::vector<uapmd_ump_t> events;
    std::vector<uint64_t> ticks;
    appendUmp(events, ticks, umppi::Ump(umppi::UmpFactory::deltaClockstamp(0)), 0);
    appendUmp(events, ticks, umppi::Ump(umppi::UmpFactory::dctpq(
        static_cast<uint16_t>(tick_resolution))), 0);
    appendDelta(events, ticks, 0, 0);
    appendUmp(events, ticks, umppi::Ump(umppi::UmpFactory::startOfClip()), 0);

    struct ClipEvent {
        uint64_t tick;
        int priority;
        std::vector<umppi::Ump> messages;
    };
    std::vector<ClipEvent> clipEvents;
    for (const auto& tempo : tempos)
        clipEvents.push_back({tempo.tickPosition, 0, {umppi::UmpFactory::tempo(
            kTempoGroup, kTempoChannel, bpmToTenNanoseconds(tempo.bpm))}});
    for (const auto& signature : signatures)
        clipEvents.push_back({signature.tickPosition, 1, {umppi::UmpFactory::timeSignatureDirect(
            kTempoGroup, kTempoChannel, signature.numerator,
            uapmd::encodeMidiTimeSignatureDenominator(signature.denominator), 0)}});
    for (const auto& [tick, label] : chords)
        clipEvents.push_back({tick, 2, umppi::UmpFactory::metadataText(
            kTempoGroup, 0, kTempoChannel, 0, std::format("MIR chord {}", label))});
    clipEvents.push_back({end_tick, 3, {umppi::UmpFactory::endOfClip()}});

    std::ranges::sort(clipEvents, [](const auto& left, const auto& right) {
        if (left.tick != right.tick)
            return left.tick < right.tick;
        return left.priority < right.priority;
    });
    uint64_t lastTick = 0;
    for (const auto& event : clipEvents) {
        appendDelta(events, ticks, event.tick - lastTick, event.tick);
        for (const auto& ump : event.messages)
            appendUmp(events, ticks, ump, event.tick);
        lastTick = event.tick;
    }
    return timeline.addMasterMidiClip(
        position, std::move(events), std::move(ticks), tick_resolution, bpm,
        std::move(tempos), std::move(signatures), name, false, "",
        uapmd::ProjectMutationOrigin::User);
}

bool intervalsOverlap(const uapmd::ProjectClipSnapshot& left,
                      const uapmd::ProjectClipSnapshot& right) {
    const auto leftEnd = left.position.samples + left.durationSamples;
    const auto rightEnd = right.position.samples + right.durationSamples;
    return left.position.samples < rightEnd && right.position.samples < leftEnd;
}

#if UAPMD_ENABLE_MIR_ANALYSIS
MasterClip AnalysisResult::toMasterClip() const {
    const auto ticks = [&](double seconds) {
        return tempoMapTimeToTicks(tempo_points, seconds, tick_resolution, bpm);
    };
    MasterClip clip;
    clip.position = position;
    clip.tick_resolution = tick_resolution;
    clip.bpm = bpm;
    clip.end_tick = ticks(sample_rate > 0.0 ? duration_samples / sample_rate : 0.0);
    for (const auto& [time, tempo] : tempo_points)
        clip.tempos.push_back({ticks(time), tempo});
    if (clip.tempos.empty())
        clip.tempos.push_back({0, bpm});
    for (const auto& [time, numerator, denominator] : time_signatures)
        clip.signatures.push_back({ticks(time), numerator, denominator});
    if (clip.signatures.empty())
        clip.signatures.push_back({0, time_signature_numerator, time_signature_denominator});
    for (const auto& [time, label] : chords)
        clip.chords.emplace_back(ticks(time), label);
    return clip;
}
#endif

} // namespace uapmd_mir
