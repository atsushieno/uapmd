#include "BeatThis.hpp"
#include "MainThreadTimelineEdit.hpp"

#include <chrono>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <thread>
#include <uapmd-addin-core/uapmd-addin-core.hpp>

namespace {
using namespace uapmd_addin;
using uapmd_mir::BeatGridMode;
constexpr std::string_view kClipCommands = "/uapmd/app/clip-command/v1";
constexpr std::string_view kModes[]{"Automatic", "Constant", "Follow performance"};

uapmd::ProjectClipSnapshot selectedClip(const uapmd::ProjectDocumentView& view,
                                        const ClipCommandTarget& target) {
    for (const auto& id : view.trackIds()) {
        const auto track = view.getTrack(id);
        if (!track || track->trackIndex != target.track_index)
            continue;
        for (const auto& clipId : view.clipIds(id)) {
            auto clip = view.getClip(clipId);
            if (clip && clip->clipNumericId == target.clip_id && clip->clipType == uapmd::ClipType::Audio)
                return *clip;
        }
    }
    throw std::runtime_error("Cannot find selected audio clip");
}

class BeatThisCommand final : public ClipCommand, public CommandChoices {
public:
    explicit BeatThisCommand(uapmd::SequencerEngine& engine) : engine_(engine) {}

    ~BeatThisCommand() override {
        cancel_ = true;
        if (worker_.joinable())
            worker_.join();
        lifetime_.reset();
    }

    std::string_view id() const noexcept override { return "uapmd-mir.beat-this"; }
    int order() const noexcept override { return 90; }
    std::string_view title() const noexcept override { return titleFor(false); }
    std::string_view titleFor(bool song) const noexcept {
        if (running_)
            return cancel_ ? "Cancelling Beat This!..." : "Cancel Beat This!";
        if (song)
            return "Detect tempo from rendered song (Beat This!)";
        return "Populate master track from beats (Beat This!)";
    }
    bool appliesTo(const ClipCommandTarget& target) const noexcept override {
        return !target.midi_clip && !target.master_track;
    }

    void invoke(const ClipCommandTarget& target) noexcept override {
        start(&target, nullptr, BeatGridMode::Automatic);
    }

    std::span<const std::string_view> choices() const noexcept override {
        if (running_)
            return {};
        return kModes;
    }
    void invokeChoice(size_t index, const ClipCommandTarget* target) noexcept override {
        if (target && index < std::size(kModes))
            start(target, nullptr, static_cast<BeatGridMode>(index));
    }

    void start(const ClipCommandTarget* target, ProjectAudioRenderer* renderer, BeatGridMode mode) noexcept {
        if (running_) {
            cancel_ = true;
            return;
        }
        std::shared_ptr<ProjectAudioRenderer::Job> render;
        try {
            if (worker_.joinable())
                worker_.join();
            auto& timeline = engine_.timeline();
            const auto& view = timeline.projectDocumentView();
            if (!view.masterTrackId())
                throw std::runtime_error("Missing master track");
            const auto revision = view.currentRevision();
            uapmd::ProjectClipSnapshot clip{};
            if (target) {
                clip = selectedClip(view, *target);
                if (clip.filepath.empty() || clip.sampleRate <= 0 || clip.durationSamples <= 0)
                    throw std::runtime_error("Select an audio clip backed by a file");
                if (!clip.audioWarps.empty())
                    throw std::runtime_error("Use the rendered song command for warped clips");
            } else {
                clip.name = "Rendered song";
                render = renderer->renderProjectAudio();
            }
            const auto resolution = timeline.state().projectTickResolution;
            cancel_ = false;
            running_ = true;
            worker_ = std::thread([this, clip, resolution, revision, render, mode]() mutable {
                try {
                    if (render) {
                        // Restoration of realtime playback can need the main thread.
                        // Never wait for it during cancellation or addin shutdown.
                        while (!render->finished) {
                            if (cancel_) {
                                render->cancel = true;
                                running_ = false;
                                return;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(25));
                        }
                        if (!render->error.empty())
                            throw std::runtime_error(render->error);
                        clip.filepath = render->path.string();
                        clip.position = uapmd::TimelinePosition(render->start_sample);
                        clip.sampleRate = render->sample_rate;
                        clip.durationSamples = render->frames;
                    }
                    auto map = uapmd_mir::analyzeBeats(clip, resolution ? resolution : 480, cancel_, mode);
                    if (!cancel_) {
                        uapmd_mir::runTimelineEditOnMainThread(lifetime_,
                            [this, clip, revision, mode, song = bool(render), map = std::move(map)]() mutable {
                                try {
                                    if (!cancel_)
                                        apply(clip, map, song, revision, mode);
                                } catch (const std::exception& e) {
                                    report(e);
                                }
                                running_ = false;
                            });
                        return;
                    }
                } catch (const std::exception& e) {
                    if (!cancel_)
                        report(e);
                }
                running_ = false;
            });
        } catch (const std::exception& e) {
            if (render)
                render->cancel = true;
            running_ = false;
            report(e);
        }
    }

private:
    static void report(const std::exception& e) {
        remidy::Logger::global()->logError("Beat This! %s", e.what());
    }

    void apply(const uapmd::ProjectClipSnapshot& clip, uapmd_mir::MasterClip& map,
               bool song, uapmd::ProjectRevision revision, BeatGridMode mode) {
        auto& timeline = engine_.timeline();
        const auto& view = timeline.projectDocumentView();
        if (song) {
            if (view.currentRevision() != revision)
                throw std::runtime_error("Project changed during song analysis");
        } else {
            const auto now = view.getClip(clip.clipId);
            if (!now || now->filepath != clip.filepath || now->sourceNodeId != clip.sourceNodeId ||
                now->position.samples != clip.position.samples || now->sampleRate != clip.sampleRate ||
                now->durationSamples != clip.durationSamples || !now->audioWarps.empty() ||
                now->sourceOffsetSamples != clip.sourceOffsetSamples)
                throw std::runtime_error("Audio clip changed during analysis");
        }
        const auto name = clip.name.empty() ? std::filesystem::path(clip.filepath).filename().string() : clip.name;
        const auto added = map.insert(timeline, "Beat This! " + name +
            " (" + std::string(kModes[static_cast<size_t>(mode)]) + ")");
        if (!added.success)
            throw std::runtime_error(added.error);
    }

    uapmd::SequencerEngine& engine_;
    uapmd_mir::AsyncEditLifetimeRef lifetime_ = uapmd_mir::makeAsyncEditLifetime();
    std::atomic<bool> cancel_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

class SongCommand final : public Command, public CommandChoices {
public:
    SongCommand(BeatThisCommand& command, ProjectAudioRenderer& renderer)
        : command_(command), renderer_(renderer) {}

    std::string_view id() const noexcept override { return "uapmd-mir.beat-this-song"; }
    std::string_view title() const noexcept override { return command_.titleFor(true); }
    void invoke() noexcept override { command_.start(nullptr, &renderer_, BeatGridMode::Automatic); }
    std::span<const std::string_view> choices() const noexcept override { return command_.choices(); }
    void invokeChoice(size_t index, const ClipCommandTarget*) noexcept override {
        if (index < std::size(kModes))
            command_.start(nullptr, &renderer_, static_cast<BeatGridMode>(index));
    }

private:
    BeatThisCommand& command_;
    ProjectAudioRenderer& renderer_;
};

class BeatThisAddin final : public Addin {
public:
    AddinIdentity identity() const noexcept override { return {"/uapmd/mir", "beat-this"}; }
    std::string_view name() const noexcept override { return "Beat This! (audio.cpp)"; }
    std::string_view path() const noexcept override { return kClipCommands; }

    bool initialize(AddinHost& host) noexcept override {
        auto* engine = static_cast<uapmd::SequencerEngine*>(host.extensionPoint("/uapmd/engine/v1"));
        registry_ = static_cast<ClipCommandRegistry*>(host.extensionPoint(kClipCommands));
        if (!engine || !registry_)
            return false;
        try {
            command_ = std::make_unique<BeatThisCommand>(*engine);
            registry_->registerCommand(*command_);
            projects_ = static_cast<CommandRegistry*>(host.extensionPoint("/uapmd/app/project-command/v1"));
            auto* renderer = static_cast<ProjectAudioRenderer*>(host.extensionPoint("/uapmd/app/project-audio-render/v1"));
            if (projects_ && renderer) {
                song_ = std::make_unique<SongCommand>(*command_, *renderer);
                projects_->registerCommand(*song_);
            }
            return true;
        } catch (...) {
            cleanup(host);
            return false;
        }
    }

    void cleanup(AddinHost&) noexcept override {
        if (projects_ && song_)
            projects_->unregisterCommand(*song_);
        song_.reset();
        projects_ = nullptr;
        if (registry_ && command_)
            registry_->unregisterCommand(*command_);
        command_.reset();
        registry_ = nullptr;
    }

private:
    CommandRegistry* projects_{};
    std::unique_ptr<SongCommand> song_;
    ClipCommandRegistry* registry_{};
    std::unique_ptr<BeatThisCommand> command_;
};

} // namespace

uapmd_addin::Addin* uapmd_beat_this_addin() noexcept {
    static BeatThisAddin addin;
    return &addin;
}
