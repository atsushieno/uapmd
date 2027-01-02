#include "BeatThis.hpp"
#include "MainThreadTimelineEdit.hpp"

#include <memory>
#include <stdexcept>
#include <thread>
#include <uapmd-addin-core/uapmd-addin-core.hpp>

namespace {
using namespace uapmd_addin;
constexpr std::string_view kClipCommands = "/uapmd/app/clip-command/v1";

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

void checkMasterTrack(const uapmd::ProjectDocumentView& view, const uapmd::ProjectClipSnapshot& clip) {
    const auto master = view.masterTrackId();
    if (!master)
        throw std::runtime_error("Missing master track");
    for (const auto& id : view.clipIds(*master)) {
        const auto existing = view.getClip(id);
        if (existing && uapmd_mir::intervalsOverlap(*existing, clip))
            throw std::runtime_error("A master clip already occupies this range");
    }
}

class BeatThisCommand final : public ClipCommand {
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
    std::string_view title() const noexcept override {
        if (running_)
            return cancel_ ? "Cancelling Beat This!..." : "Cancel Beat This!";
        return "Populate master track from beats (Beat This!)";
    }
    bool appliesTo(const ClipCommandTarget& target) const noexcept override {
        return !target.midi_clip && !target.master_track;
    }

    void invoke(const ClipCommandTarget& target) noexcept override {
        if (running_) {
            cancel_ = true;
            return;
        }
        try {
            if (worker_.joinable())
                worker_.join();
            auto& timeline = engine_.timeline();
            const auto& view = timeline.projectDocumentView();
            const auto clip = selectedClip(view, target);
            if (clip.filepath.empty() || clip.sampleRate <= 0 || clip.durationSamples <= 0)
                throw std::runtime_error("Select an audio clip backed by a file");
            if (!clip.audioWarps.empty())
                throw std::runtime_error("Beat This! cannot analyze warped clips");
            checkMasterTrack(view, clip);
            const auto resolution = timeline.state().projectTickResolution;
            cancel_ = false;
            running_ = true;
            worker_ = std::thread([this, clip, resolution] {
                try {
                    auto map = uapmd_mir::analyzeBeats(clip, resolution ? resolution : 480, cancel_);
                    if (!cancel_) {
                        uapmd_mir::runTimelineEditOnMainThread(lifetime_,
                            [this, clip, map = std::move(map)]() mutable {
                                try {
                                    if (!cancel_)
                                        apply(clip, map);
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
            running_ = false;
            report(e);
        }
    }

private:
    static void report(const std::exception& e) {
        remidy::Logger::global()->logError("Beat This! %s", e.what());
    }

    void apply(const uapmd::ProjectClipSnapshot& clip, uapmd_mir::MasterClip& map) {
        auto& timeline = engine_.timeline();
        const auto& view = timeline.projectDocumentView();
        const auto now = view.getClip(clip.clipId);
        if (!now || now->filepath != clip.filepath || now->sourceNodeId != clip.sourceNodeId ||
            now->position.samples != clip.position.samples || now->sampleRate != clip.sampleRate ||
            now->durationSamples != clip.durationSamples || !now->audioWarps.empty() ||
            now->sourceOffsetSamples != clip.sourceOffsetSamples)
            throw std::runtime_error("Audio clip changed during analysis");
        checkMasterTrack(view, clip);
        const auto added = map.insert(timeline, "Beat This! " + clip.name);
        if (!added.success)
            throw std::runtime_error(added.error);
    }

    uapmd::SequencerEngine& engine_;
    uapmd_mir::AsyncEditLifetimeRef lifetime_ = uapmd_mir::makeAsyncEditLifetime();
    std::atomic<bool> cancel_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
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
            return true;
        } catch (...) {
            command_.reset();
            return false;
        }
    }

    void cleanup(AddinHost&) noexcept override {
        if (registry_ && command_)
            registry_->unregisterCommand(*command_);
        command_.reset();
        registry_ = nullptr;
    }

private:
    ClipCommandRegistry* registry_{};
    std::unique_ptr<BeatThisCommand> command_;
};

} // namespace

uapmd_addin::Addin* uapmd_beat_this_addin() noexcept {
    static BeatThisAddin addin;
    return &addin;
}
