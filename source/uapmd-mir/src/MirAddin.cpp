#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <format>
#include <limits>
#include <memory>
#include <ranges>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#if UAPMD_ENABLE_LIBSONARE
#include <sonare/sonare_c.h>
#endif
#include <uapmd-addin-core/uapmd-addin-core.hpp>
#if UAPMD_ENABLE_LIBSONARE
#include <uapmd-engine/uapmd-engine.hpp>
#include "MainThreadTimelineEdit.hpp"
#include "MirDiagnostics.hpp"
#include "MirMasterClip.hpp"
#include "MirTempoAnalysis.hpp"
#include "MirRhythmAnalysis.hpp"
#endif

using namespace uapmd_addin;

namespace {

#if UAPMD_ENABLE_LIBSONARE

constexpr std::string_view kCommandExtensionPoint{"/uapmd/app/project-command/v1"};
constexpr uint32_t kDefaultTickResolution = 480;

enum class MirStage {
    Idle,
    Preparing,
    Analyzing,
    Writing,
};

using uapmd_mir::AnalysisResult;

std::string chordLabel(const SonareChord& chord) {
    static constexpr std::array<std::string_view, 12> roots{
        "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    static constexpr std::array<std::string_view, 17> qualities{
        "", "m", "dim", "aug", "7", "maj7", "m7", "sus2", "sus4", "",
        "add9", "madd9", "dim7", "half-dim7", "maj9", "9", "sus2add4"};

    const auto root = static_cast<size_t>(chord.root);
    const auto quality = static_cast<size_t>(chord.quality);
    if (root >= roots.size())
        return "N.C.";
    if (quality >= qualities.size() || chord.quality == SONARE_CHORD_UNKNOWN)
        return std::string(roots[root]);
    return std::format("{}{}", roots[root], qualities[quality]);
}

class MirCommand final : public Command {
public:
    explicit MirCommand(uapmd::SequencerEngine& engine)
        : engine_(engine) {}

    ~MirCommand() override {
        stop();
    }

    std::string_view id() const noexcept override {
        return "uapmd-mir.analyze-project";
    }

    std::string_view title() const noexcept override {
        static constexpr std::string_view base{"Populate master track (libsonare)"};
        if (!running_.load(std::memory_order_acquire))
            return base;

        // While a run is in flight the command cancels it, so the label says
        // so -- still carrying the stage and the elapsed time.
        static thread_local std::string label;
        try {
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - startedAt_).count();
            if (cancelling()) {
                label = std::format("Cancelling {} ({}s)", base, elapsed);
                return label;
            }
            const auto processed = processedSources_.load(std::memory_order_acquire);
            const auto total = totalSources_.load(std::memory_order_acquire);
            const auto stage = stage_.load(std::memory_order_acquire);
            const auto stageName = stage == MirStage::Preparing ? "preparing"
                : stage == MirStage::Analyzing ? "analyzing"
                : stage == MirStage::Writing ? "writing results"
                : "starting";
            if (total > 0)
                label = std::format("Cancel {} ({} {}/{}; {}s)", base,
                                    stageName, processed, total, elapsed);
            else
                label = std::format("Cancel {} ({}; {}s)", base, stageName, elapsed);
        } catch (...) {
            return "Cancel Populate master track (libsonare)";
        }
        return label;
    }

    int order() const noexcept override {
        return 1000;
    }

    // True once cancellation was asked for but the worker has not wound down.
    bool cancelling() const noexcept {
        return running_.load(std::memory_order_acquire)
            && stopRequested_.load(std::memory_order_acquire);
    }

    // Asks the worker to stop without waiting for it. Cancelling runs on the UI
    // thread and the worker only notices between audio sources, so joining here
    // would freeze the interface for as long as one source takes to analyze.
    void requestStop() noexcept {
        stopRequested_.store(true, std::memory_order_release);
    }

    bool enabled() const noexcept override {
        // Never greyed out: while running, activating it cancels.
        return true;
    }

    void invoke() noexcept override {
        if (running_.load(std::memory_order_acquire)) {
            requestStop();
            return;
        }
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            return;

        try {
            startedAt_ = std::chrono::steady_clock::now();
            stage_.store(MirStage::Preparing, std::memory_order_release);
            processedSources_.store(0, std::memory_order_release);
            if (worker_.joinable())
                worker_.join();
            stopRequested_.store(false, std::memory_order_release);
            worker_ = std::thread([this] {
                // A run that got as far as queueing its results stays
                // "running" until the main thread has applied them.
                if (!analyzeProject())
                    running_.store(false, std::memory_order_release);
            });
        } catch (...) {
            running_.store(false, std::memory_order_release);
        }
    }

    void stop() noexcept {
        if (worker_.joinable())
            stopRequested_.store(true, std::memory_order_release);
        if (worker_.joinable())
            worker_.join();
        // Only once the worker is gone, so nothing is queuing edits any more.
        // This is the teardown path, so an edit still waiting for the event
        // loop is dropped rather than run against an engine on its way out.
        edit_lifetime_.reset();
        running_.store(false, std::memory_order_release);
    }

private:
    // Returns true when the results were handed to the main thread, which is
    // then what finishes the run.
    bool analyzeProject() noexcept {
        try {
            uapmd_mir::MirDiagnosticLog diagnostics;
            uapmd_mir::MirDiagnosticLogGuard diagnosticLogGuard{diagnostics};
            auto& timeline = engine_.timeline();
            const auto& view = engine_.timeline().projectDocumentView();
            uint32_t projectTickResolution = timeline.state().projectTickResolution;
            const auto findTickResolution = [&](uapmd::ProjectObjectId trackId) {
                for (const auto& clipId : view.clipIds(trackId)) {
                    const auto clip = view.getClip(clipId);
                    if (clip && clip->clipType == uapmd::ClipType::Midi
                        && !clip->name.starts_with("MIR: ")
                        && clip->tickResolution > 0)
                        return clip->tickResolution;
                }
                return uint32_t{0};
            };
            if (projectTickResolution == 0)
                if (const auto masterTrackId = view.masterTrackId())
                    projectTickResolution = findTickResolution(*masterTrackId);
            if (projectTickResolution == 0) {
                for (const auto& trackId : view.trackIds()) {
                    projectTickResolution = findTickResolution(trackId);
                    if (projectTickResolution > 0)
                        break;
                }
            }
            if (projectTickResolution == 0)
                projectTickResolution = kDefaultTickResolution;

            std::vector<AnalysisResult> results;
            std::vector<uapmd::ProjectClipSnapshot> midiClips;
            for (const auto& trackId : view.trackIds()) {
                for (const auto& clipId : view.clipIds(trackId)) {
                    const auto clip = view.getClip(clipId);
                    if (clip && clip->clipType == uapmd::ClipType::Midi)
                        midiClips.push_back(*clip);
                }
            }

            const auto sourceIds = view.audioSourceIds();
            totalSources_.store(static_cast<int>(sourceIds.size()), std::memory_order_release);
            stage_.store(MirStage::Analyzing, std::memory_order_release);
            for (const auto& sourceId : sourceIds) {
                if (stopRequested_.load(std::memory_order_acquire))
                    return false;
                processedSources_.fetch_add(1, std::memory_order_acq_rel);

                const auto source = view.getAudioSource(sourceId);
                if (!source || source->frameCount <= 0 || source->channelCount == 0 || source->sampleRate <= 0)
                    continue;
                const auto sourceClip = view.getClip(source->clipId);
                if (!sourceClip)
                    continue;
                if (std::ranges::any_of(midiClips, [&](const auto& midiClip) {
                        return uapmd_mir::intervalsOverlap(*sourceClip, midiClip);
                    }))
                    continue;

                const auto frameCount = static_cast<size_t>(source->frameCount);
                std::vector<std::vector<float>> channels(
                    source->channelCount, std::vector<float>(frameCount));
                std::vector<float*> destinations;
                destinations.reserve(channels.size());
                for (auto& channel : channels)
                    destinations.push_back(channel.data());

                if (!view.readAudioSourceSamples(
                        sourceId, 0, source->frameCount, destinations.data(), source->channelCount))
                    continue;

                std::vector<float> mono(frameCount, 0.0f);
                for (size_t frame = 0; frame < frameCount; ++frame) {
                    for (const auto& channel : channels)
                        mono[frame] += channel[frame];
                    mono[frame] /= static_cast<float>(channels.size());
                }

                const auto rawLog = [&diagnostics](std::string_view message) {
                    diagnostics.append(message);
                };
                rawLog(std::format(
                    "libsonare raw source frames={} sample_rate={:.6f} duration={:.6f}s",
                    frameCount, source->sampleRate, frameCount / source->sampleRate));

                AnalysisResult result;
                result.position = sourceClip->position;
                result.tick_resolution = projectTickResolution;
                result.duration_samples = sourceClip->durationSamples;
                result.sample_rate = source->sampleRate;
                result.bpm = 120.0;
                result.tempo_points = uapmd_mir::sonare::detectTempoMap(
                    mono, static_cast<int>(source->sampleRate), result.bpm, rawLog);
                if (!result.tempo_points.empty())
                    result.bpm = result.tempo_points.front().second;

                result.time_signatures = uapmd_mir::sonare::detectRhythmMap(
                    mono, static_cast<int>(source->sampleRate),
                    result.tempo_points, result.bpm, rawLog);
                if (!result.time_signatures.empty()) {
                    result.time_signature_numerator = std::get<1>(result.time_signatures.front());
                    result.time_signature_denominator = std::get<2>(result.time_signatures.front());
                }

                SonareChordDetectionOptions options{};
                options.min_duration = 0.25f;
                options.smoothing_window = 0.5f;
                options.threshold = 0.35f;
                options.use_triads_only = 0;
                options.n_fft = 4096;
                options.hop_length = 512;
                options.use_beat_sync = 1;
                options.use_hmm = 1;
                options.hmm_beam_width = 8;
                options.use_key_context = 0;
                options.detect_inversions = 1;
                options.chroma_method = 1;

                SonareChordAnalysisResult chords{};
                rawLog("uapmd calling libsonare chord analysis");
                const auto chordError = sonare_detect_chords_ex(
                    mono.data(), mono.size(), static_cast<int>(source->sampleRate),
                    &options, &chords);
                if (chordError == SONARE_OK) {
                    rawLog(std::format(
                        "libsonare raw chords count={}", chords.chord_count));
                    for (size_t index = 0; index < chords.chord_count; ++index) {
                        const auto& chord = chords.chords[index];
                        rawLog(std::format(
                            "libsonare raw chord index={} start={:.6f}s end={:.6f}s root={} quality={} bass={} confidence={:.6f}",
                            index, chord.start, chord.end, static_cast<int>(chord.root),
                            static_cast<int>(chord.quality), static_cast<int>(chord.bass),
                            chord.confidence));
                        result.chords.emplace_back(chord.start, chordLabel(chord));
                    }
                    sonare_free_chord_analysis_result(&chords);
                } else
                    rawLog(std::format(
                        "libsonare raw chords error={}", static_cast<int>(chordError)));
                results.push_back(std::move(result));
            }

            std::ranges::sort(results, [](const auto& left, const auto& right) {
                return left.position.samples < right.position.samples;
            });

            stage_.store(MirStage::Writing, std::memory_order_release);
            // The analysis is over; all that is left mutates the timeline,
            // which is main-thread work -- see MainThreadTimelineEdit.hpp.
            uapmd_mir::runTimelineEditOnMainThread(
                edit_lifetime_,
                [this, results = std::move(results)] {
                    // Cancelling stays meaningful right up to the moment the
                    // edit lands: a run that was cancelled leaves the project
                    // alone, the same as one cancelled mid-analysis.
                    if (!stopRequested_.load(std::memory_order_acquire))
                        writeResults(results);
                    running_.store(false, std::memory_order_release);
                });
            return true;
        } catch (const std::exception& error) {
            remidy::Logger::global()->logError(std::format(
                "MIR project analysis failed: {}", error.what()).c_str());
        } catch (...) {
            remidy::Logger::global()->logError("MIR project analysis failed");
        }
        return false;
    }

    // Runs on the main thread.
    void writeResults(const std::vector<AnalysisResult>& results) noexcept {
        try {
            auto& timeline = engine_.timeline();
            if (!timeline.masterTimelineTrack())
                return;
            // Populating the master track is purely additive. Whatever the
            // track already holds stays untouched, including the clips of an
            // earlier run of this or the other MIR backend, so that the
            // results of both backends can be compared side by side. The
            // guard below only keeps one run's own results from overlapping
            // each other.
            //
            // Insertion with User origin captures clip fragments for undo
            // history. Those captures must happen outside a document
            // transaction, so let each facade mutation manage its own
            // command step.
            int64_t lastEnd = std::numeric_limits<int64_t>::min();
            for (const auto& result : results) {
                if (result.position.samples < lastEnd)
                    continue;
                auto clip = result.toMasterClip();
                const auto added = clip.insert(timeline, "MIR: libsonare " + std::to_string(result.position.samples));
                if (added.success)
                    lastEnd = result.position.samples + result.duration_samples;
            }
        } catch (const std::exception& error) {
            remidy::Logger::global()->logError(std::format(
                "MIR result write failed: {}", error.what()).c_str());
        } catch (...) {
            remidy::Logger::global()->logError("MIR result write failed");
        }
    }

    uapmd::SequencerEngine& engine_;
    std::atomic<bool> running_{false};
    std::atomic<MirStage> stage_{MirStage::Idle};
    std::atomic<int> processedSources_{0};
    std::atomic<int> totalSources_{0};
    std::atomic<bool> stopRequested_{false};
    std::chrono::steady_clock::time_point startedAt_{};
    // Ties the queued result write to this command's own lifetime.
    uapmd_mir::AsyncEditLifetimeRef edit_lifetime_{uapmd_mir::makeAsyncEditLifetime()};
    std::thread worker_;
};

#endif

class MirAddin final : public Addin {
public:
    AddinIdentity identity() const noexcept override {
        return {"/uapmd/mir", "analysis"};
    }

    std::string_view name() const noexcept override {
        return "libsonare music information retrieval";
    }

    std::string_view path() const noexcept override {
        return kCommandExtensionPoint;
    }

    bool initialize(AddinHost& host) noexcept override {
#if UAPMD_ENABLE_LIBSONARE
        auto* engine = static_cast<uapmd::SequencerEngine*>(
            host.extensionPoint("/uapmd/engine/v1"));
        registry_ = static_cast<CommandRegistry*>(host.extensionPoint(kCommandExtensionPoint));
        if (!engine || !registry_)
            return false;

        try {
            command_ = std::make_unique<MirCommand>(*engine);
            registry_->registerCommand(*command_);
            return true;
        } catch (...) {
            command_.reset();
            registry_ = nullptr;
            return false;
        }
#else
        (void) host;
        return true;
#endif
    }

    void cleanup(AddinHost&) noexcept override {
#if UAPMD_ENABLE_LIBSONARE
        if (registry_ && command_)
            registry_->unregisterCommand(*command_);
        if (command_)
            command_->stop();
        command_.reset();
        registry_ = nullptr;
#endif
    }

private:
#if UAPMD_ENABLE_LIBSONARE
    CommandRegistry* registry_{};
    std::unique_ptr<MirCommand> command_;
#endif
};

MirAddin mirAddin;

} // namespace

// Assembled into the library's AddinEntry by AddinEntry.cpp.
uapmd_addin::Addin* uapmd_mir_analysis_addin() noexcept {
    return &mirAddin;
}
