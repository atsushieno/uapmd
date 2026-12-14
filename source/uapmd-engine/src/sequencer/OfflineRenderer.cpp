#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include <choc/audio/choc_AudioFileFormat_WAV.h>
#include <choc/audio/choc_SampleBuffers.h>
#include <remidy/remidy.hpp>
#include <uapmd-data/uapmd-data.hpp>
#include <uapmd-engine/uapmd-engine.hpp>

#include "StopDrainUtilities.hpp"
#include "RenderBlockPacing.hpp"
#include "ScopedPluginProcessingMode.hpp"

using namespace uapmd_graph;

namespace uapmd {
namespace {

double makePositiveSeconds(double value) {
    if (!std::isfinite(value))
        return 0.0;
    return std::max(0.0, value);
}

int64_t computeOfflineStopDrainFrames(SequencerEngine& engine,
                                      int32_t sampleRate,
                                      OfflineInfiniteTailPolicy infiniteTailPolicy) {
    auto* masterTrack = engine.masterTrack();
    auto& tracks = engine.tracks();
    const uint32_t masterLead = engine.masterTrackRenderLeadInSamples();
    std::vector<StopDrainPathInfo> paths;
    uint32_t maxTrackRenderLead = 0;
    for (size_t i = 0; i < tracks.size(); ++i) {
        auto* track = tracks[i];
        if (!track)
            continue;
        const auto trackLead = engine.trackRenderLeadInSamples(static_cast<uapmd_track_index_t>(i));
        maxTrackRenderLead = std::max(maxTrackRenderLead, trackLead);
        paths.reserve(paths.size() + track->graph().outputBusCount());
        for (uint32_t busIndex = 0; busIndex < track->graph().outputBusCount(); ++busIndex) {
            const auto target = engine.trackOutputBusRoutingTarget(static_cast<uapmd_track_index_t>(i), busIndex);
            if (target.type == TrackOutputRoutingTargetType::DISABLED)
                continue;

            const bool routesThroughMaster = target.type == TrackOutputRoutingTargetType::MASTER_INPUT_BUS;
            const uint32_t outputLatency = track->graph().outputLatencyInSamples(busIndex);
            const uint32_t pathLatency = outputLatency + (routesThroughMaster ? masterLead : 0);
            paths.push_back(StopDrainPathInfo{
                pathLatency,
                track->tailLengthInSeconds() +
                    (routesThroughMaster && masterTrack ? masterTrack->tailLengthInSeconds() : 0.0),
            });
        }
    }
    return computeStopDrainFrames(
        sampleRate,
        masterLead,
        masterTrack ? masterTrack->tailLengthInSeconds() : 0.0,
        std::max(maxTrackRenderLead, masterLead),
        infiniteTailPolicy == OfflineInfiniteTailPolicy::LATENCY_FALLBACK
            ? InfiniteTailDrainFallback::LATENCY_FALLBACK
            : InfiniteTailDrainFallback::ZERO,
        paths);
}

class EngineStateGuard {
public:
    explicit EngineStateGuard(SequencerEngine& engine, bool& pluginProcessingRestored)
        : engine_(engine),
          plugin_processing_restored_(pluginProcessingRestored),
          timelineState_(&engine.timeline().state()),
          previousTimelineState_(*timelineState_),
          previousPlaybackPosition_(engine.playbackPosition()),
          previousOffline_(engine.offlineRendering()),
          playbackWasActive_(engine.isPlaybackActive()) {}

    TimelineState& timelineState() { return *timelineState_; }

    ~EngineStateGuard() {
        engine_.pausePlayback();
        engine_.resetProcessingState();
        engine_.playbackPosition(previousPlaybackPosition_);
        if (timelineState_)
            *timelineState_ = previousTimelineState_;
        engine_.offlineRendering(previousOffline_);
        if (playbackWasActive_ && plugin_processing_restored_)
            engine_.resumePlayback();
        else
            engine_.pausePlayback();
    }

private:
    SequencerEngine& engine_;
    bool& plugin_processing_restored_;
    TimelineState* timelineState_{nullptr};
    TimelineState previousTimelineState_{};
    int64_t previousPlaybackPosition_{0};
    bool previousOffline_{false};
    bool playbackWasActive_{false};
};

} // namespace

OfflineRenderResult renderOfflineProject(SequencerEngine& engine,
                                         const OfflineRenderSettings& settings,
                                         const OfflineRenderCallbacks& callbacks) {
    OfflineRenderResult result;

    if (settings.outputPath.empty()) {
        result.errorMessage = "Output path is empty.";
        return result;
    }
    if (settings.sampleRate <= 0) {
        result.errorMessage = "Sample rate must be positive.";
        return result;
    }
    const auto bufferSize = std::min<size_t>(settings.bufferSize, engine.audioBufferSizeInFrames());
    if (bufferSize == 0) {
        result.errorMessage = "Buffer size must be greater than zero.";
        return result;
    }
    if (settings.outputChannels == 0) {
        result.errorMessage = "Output channels must be greater than zero.";
        return result;
    }
    if (settings.umpBufferSize == 0) {
        result.errorMessage = "UMP buffer size must be greater than zero.";
        return result;
    }

    const double startSeconds = makePositiveSeconds(settings.startSeconds);
    const int64_t startSample = static_cast<int64_t>(std::llround(startSeconds * static_cast<double>(settings.sampleRate)));

    std::optional<int64_t> explicitEndSample;
    if (settings.endSeconds.has_value()) {
        double endSeconds = makePositiveSeconds(*settings.endSeconds);
        if (endSeconds < startSeconds)
            endSeconds = startSeconds;
        explicitEndSample = static_cast<int64_t>(std::llround(endSeconds * static_cast<double>(settings.sampleRate)));
    }

    int64_t contentEndSample = startSample;
    if (explicitEndSample) {
        contentEndSample = *explicitEndSample;
    } else if (settings.useContentFallback && settings.contentBoundsValid) {
        double fallbackSeconds = std::max(makePositiveSeconds(settings.contentEndSeconds), startSeconds);
        contentEndSample = static_cast<int64_t>(std::llround(fallbackSeconds * static_cast<double>(settings.sampleRate)));
    } else {
        result.errorMessage = "Unable to determine render length.";
        return result;
    }

    if (contentEndSample <= startSample) {
        result.errorMessage = "Render range must be greater than zero.";
        return result;
    }

    const int64_t userGuardFrames = settings.tailSeconds > 0.0
        ? static_cast<int64_t>(std::llround(settings.tailSeconds * static_cast<double>(settings.sampleRate)))
        : 0;
    const bool silenceStopEnabled = settings.enableSilenceStop && settings.silenceDurationSeconds > 0.0;
    const int64_t silenceStartSample = std::max(contentEndSample, startSample);
    const int64_t silenceHoldFrames = silenceStopEnabled
        ? static_cast<int64_t>(std::llround(settings.silenceDurationSeconds * static_cast<double>(settings.sampleRate)))
        : 0;
    const float silenceThreshold = silenceStopEnabled
        ? static_cast<float>(std::pow(10.0, settings.silenceThresholdDb / 20.0))
        : 0.0f;

    if (!settings.outputPath.parent_path().empty()) {
        std::error_code dirEc;
        std::filesystem::create_directories(settings.outputPath.parent_path(), dirEc);
        if (dirEc) {
            result.errorMessage = std::format("Cannot create output directory: {}", dirEc.message());
            return result;
        }
    }

    try {
        if (engine.frozenTrackManager().hasBusyTrack()) {
            result.errorMessage = "A track freeze render is already active.";
            return result;
        }
        EngineStateGuard engineState(engine, result.plugin_processing_restored);
        ScopedPluginProcessingMode pluginModes(engine, &result.plugin_processing_restored);
        engine.offlineRendering(true);
        engine.pausePlayback();
        std::vector<int32_t> renderInstances;
        const auto& tracks = engine.tracks();
        for (size_t index = 0; index < tracks.size(); ++index)
            if (tracks[index] && !tracks[index]->bypassed() &&
                engine.frozenTrackManager().runtimeStateForTrack(static_cast<int32_t>(index)) !=
                    FrozenTrackManager::RuntimeState::Frozen) {
                const auto ids = tracks[index]->orderedInstanceIds();
                renderInstances.insert(renderInstances.end(), ids.begin(), ids.end());
            }
        if (auto* master = engine.masterTrack()) {
            const auto ids = master->orderedInstanceIds();
            renderInstances.insert(renderInstances.end(), ids.begin(), ids.end());
        }
        std::optional<RenderBlockPacing> pacing;
        if (pluginModes.prepare(renderInstances))
            pacing.emplace(settings.sampleRate);

        auto finish = [&]() {
            const auto restoreError = pluginModes.restore();
            if (!restoreError.empty()) {
                result.success = false;
                if (!result.errorMessage.empty())
                    result.errorMessage += "; ";
                result.errorMessage += restoreError;
                std::error_code removeEc;
                std::filesystem::remove(settings.outputPath, removeEc);
            }
            return result;
        };

        // Offline algorithms can report different timing from realtime DSP.
        const int64_t engineStopDrainFrames =
            computeOfflineStopDrainFrames(engine, settings.sampleRate, settings.infiniteTailPolicy);
        const int64_t guardFrames = std::max(userGuardFrames, engineStopDrainFrames);
        const int64_t hardStopSample = contentEndSample + guardFrames;
        const int64_t totalRenderFrames = std::max<int64_t>(1, hardStopSample - startSample);
        const double totalRenderSeconds = static_cast<double>(totalRenderFrames) / static_cast<double>(settings.sampleRate);

        auto& timelineState = engineState.timelineState();
        timelineState.isPlaying = true;
        timelineState.loopEnabled = false;
        timelineState.sample_rate = settings.sampleRate;
        timelineState.playheadPosition = TimelinePosition::fromSamples(
            startSample,
            settings.sampleRate,
            timelineState.tempo);
        timelineState.loopStart = timelineState.playheadPosition;
        timelineState.loopEnd = timelineState.playheadPosition;
        engine.playbackPosition(startSample);
        engine.resumePlayback();

        remidy::MasterContext masterContext;
        masterContext.sampleRate(settings.sampleRate);
        masterContext.isPlaying(true);
        masterContext.playbackPositionSamples(startSample);

        remidy::AudioProcessContext deviceContext(masterContext, settings.umpBufferSize);
        deviceContext.configureMainBus(settings.outputChannels, settings.outputChannels, bufferSize);

        choc::audio::AudioFileProperties props;
        props.sampleRate = static_cast<double>(settings.sampleRate);
        props.numChannels = settings.outputChannels;
        props.bitDepth = choc::audio::BitDepth::float32;

        auto writer = choc::audio::WAVAudioFileFormat<true>().createWriter(settings.outputPath.string(), props);
        if (!writer) {
            result.errorMessage = "Failed to open output file for writing.";
            std::error_code removeEc;
            std::filesystem::remove(settings.outputPath, removeEc);
            return finish();
        }

        int64_t currentSample = startSample;
        int64_t silenceFramesAccumulated = 0;
        std::vector<const float*> channelPtrs(settings.outputChannels, nullptr);
        OfflineRenderProgress progress{};
        bool stopRequested = false;
        const auto shouldCancel = [&] { return callbacks.shouldCancel && callbacks.shouldCancel(); };

        while (currentSample < hardStopSample) {
            if (pacing ? !waitForRenderBlock(pacing->nextBlockTime(), shouldCancel) : shouldCancel()) {
                result.canceled = true;
                break;
            }

            if (!stopRequested && currentSample >= contentEndSample) {
                engine.stopPlayback();
                stopRequested = true;
            }

            const int64_t phaseEndSample = stopRequested ? hardStopSample : contentEndSample;
            const int64_t framesRemaining = phaseEndSample - currentSample;
            const uint32_t framesToRender = static_cast<uint32_t>(std::min<int64_t>(framesRemaining, bufferSize));
            if (framesToRender == 0)
                break;

            masterContext.playbackPositionSamples(currentSample);
            deviceContext.frameCount(framesToRender);

            for (uint32_t ch = 0; ch < settings.outputChannels; ++ch) {
                float* out = deviceContext.getFloatOutBuffer(0, ch);
                if (out)
                    std::memset(out, 0, framesToRender * sizeof(float));
                float* in = deviceContext.getFloatInBuffer(0, ch);
                if (in)
                    std::memset(in, 0, framesToRender * sizeof(float));
            }

            if (pacing)
                pacing->beginBlock(framesToRender);
            const auto status = engine.processAudio(deviceContext);
            if (status == SequencerEngine::kProcessAudioRetry) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
                continue;
            }
            if (status != 0)
                throw std::runtime_error(std::format("Audio processing failed at {:.3f} s (status {}).",
                    static_cast<double>(currentSample) / settings.sampleRate, status));

            const bool prerollActive =
                engine.isPlaybackActive() &&
                engine.renderPlaybackPosition() < engine.playbackPosition();
            if (prerollActive)
                continue;

            bool silent = silenceStopEnabled;
            for (uint32_t ch = 0; ch < settings.outputChannels; ++ch) {
                const float* buffer = deviceContext.getFloatOutBuffer(0, ch);
                channelPtrs[ch] = buffer;
                if (silent && buffer)
                    silent = std::none_of(buffer, buffer + framesToRender, [silenceThreshold](float sample) {
                        return std::fabs(sample) > silenceThreshold;
                    });
            }

            silenceFramesAccumulated = silent ? silenceFramesAccumulated + framesToRender : 0;

            auto view = choc::buffer::createChannelArrayView(channelPtrs.data(), settings.outputChannels, framesToRender);
            if (!writer->appendFrames(view))
                throw std::runtime_error("Failed to write rendered audio to the WAV file.");

            currentSample += framesToRender;

            progress.renderedFrames = currentSample - startSample;
            progress.totalFrames = totalRenderFrames;
            progress.renderedSeconds = static_cast<double>(progress.renderedFrames) / static_cast<double>(settings.sampleRate);
            progress.totalSeconds = totalRenderSeconds;
            progress.progress = std::clamp(
                static_cast<double>(progress.renderedFrames) / static_cast<double>(totalRenderFrames),
                0.0,
                1.0);

            if (callbacks.onProgress)
                callbacks.onProgress(progress);

            if (settings.enableSilenceStop &&
                currentSample >= silenceStartSample &&
                silenceFramesAccumulated >= silenceHoldFrames &&
                silenceHoldFrames > 0) {
                break;
            }
        }

        if (result.canceled) {
            writer.reset();
            std::error_code removeEc;
            std::filesystem::remove(settings.outputPath, removeEc);
            result.errorMessage = "Render canceled.";
            return finish();
        }

        if (!writer->flush())
            throw std::runtime_error("Failed to finalize the rendered WAV file.");

        result.success = true;
        result.renderedSeconds = static_cast<double>(std::max<int64_t>(0, currentSample - startSample)) /
                                 static_cast<double>(settings.sampleRate);
        return finish();
    } catch (const std::exception& e) {
        result.success = false;
        result.errorMessage = e.what();
        std::error_code removeEc;
        std::filesystem::remove(settings.outputPath, removeEc);
        return result;
    }
}

} // namespace uapmd
