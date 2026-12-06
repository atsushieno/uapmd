#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <remidy/remidy.hpp>
#include <uapmd-engine/uapmd-engine.hpp>
#include <uapmd-plugin-hosting/uapmd-plugin-hosting.hpp>

#include "FrozenTrackAudio.hpp"
#include "RenderBlockPacing.hpp"

namespace uapmd {
namespace {

constexpr std::string_view kManifestHeader = "uapmd-track-freezing-v2";
constexpr std::string_view kLegacyManifestHeader = "uapmd-track-freezing-v1";
constexpr uint32_t kRenderBufferSize = kAudioBlockCapacityInFrames;
constexpr auto kLoaderPollInterval = std::chrono::milliseconds(5);
// Stored renders the current document does not refer to are removed, least recently used first, beyond this.
constexpr uint64_t kStoredCachedAudioLimitBytes = 1024ULL * 1024ULL * 1024ULL;
constexpr std::string_view kCachePrefix{"cache."};

std::string_view trim(std::string_view value) {
    while (!value.empty() &&
           (value.front() == ' ' || value.front() == '\t' ||
            value.front() == '\r'))
        value.remove_prefix(1);
    while (!value.empty() &&
           (value.back() == ' ' || value.back() == '\t' ||
            value.back() == '\r'))
        value.remove_suffix(1);
    return value;
}

// What a render of this track must match to be reused; bus count is that of the render.
FrozenTrackAudioIdentity identityForTrack(SequencerEngine& engine, int32_t trackIndex, size_t busCount) {
    FrozenTrackAudioIdentity identity;
    identity.sampleRate = std::max(1, engine.currentSampleRate());
    auto& tracks = engine.tracks();
    if (trackIndex < 0 || static_cast<size_t>(trackIndex) >= tracks.size() || !tracks[static_cast<size_t>(trackIndex)])
        return identity;
    auto* track = tracks[static_cast<size_t>(trackIndex)];
    for (uint32_t bus = 0; bus < busCount; ++bus)
        identity.busLatencies.push_back(track->graph().outputLatencyInSamples(bus));
    for (const auto instanceId : track->orderedInstanceIds())
        if (auto* instance = engine.getPluginInstance(instanceId))
            identity.plugins.push_back(instance->formatName() + "\n" + instance->pluginId());
    return identity;
}

} // namespace

FrozenTrackManagerProjectSerializationExtension::
    FrozenTrackManagerProjectSerializationExtension(FrozenTrackManager& manager)
    : manager_(manager) {
}

std::string_view
FrozenTrackManagerProjectSerializationExtension::extensionId() const {
    return manager_.extensionId();
}

bool FrozenTrackManagerProjectSerializationExtension::saveProjectExtensionData(
    ProjectSerializationWriteContext& context,
    std::string& error) {
    return manager_.saveProjectExtensionData(context, error);
}

bool FrozenTrackManagerProjectSerializationExtension::loadProjectExtensionData(
    ProjectSerializationReadContext& context,
    std::string& error) {
    return manager_.loadProjectExtensionData(context, error);
}

FrozenTrackAudioProcessorExtension::FrozenTrackAudioProcessorExtension(
    FrozenTrackManager& manager)
    : manager_(manager) {
}

bool FrozenTrackAudioProcessorExtension::shouldProcessAudio(
    SequencerEngine& engine,
    uapmd_track_index_t trackIndex,
    SequencerTrack& track,
    AudioProcessContext& context) {
    return manager_.shouldProcessAudio(
        engine, trackIndex, track, context);
}

void FrozenTrackAudioProcessorExtension::processAudio(
    SequencerEngine& engine,
    uapmd_track_index_t trackIndex,
    SequencerTrack& track,
    AudioProcessContext& context) {
    manager_.processAudio(engine, trackIndex, track, context);
}

void FrozenTrackAudioProcessorExtension::audioContentChanged(
    SequencerEngine&,
    uapmd_track_index_t trackIndex) {
    manager_.audioContentChanged(trackIndex);
}

FrozenTrackManager::FrozenTrackManager(
    SequencerEngine& engine,
    TimelineFacade& timeline)
    : engine_(engine)
    , timeline_(timeline)
    , playback_active_(engine.isPlaybackActive())
    , async_lifetime_(std::make_shared<AsyncLifetime>())
    , project_serialization_extension_(
          std::make_unique<FrozenTrackManagerProjectSerializationExtension>(*this))
    , audio_processor_extension_(
          std::make_unique<FrozenTrackAudioProcessorExtension>(*this)) {
    async_lifetime_->owner.store(this, std::memory_order_release);
    const std::weak_ptr<AsyncLifetime> weakLifetime(async_lifetime_);
    transport_quiet_listener_token_ =
        engine_.tailProcessManager().addTransportQuietListener([weakLifetime] {
            remidy::EventLoop::enqueueTaskOnMainThread([weakLifetime] {
                const auto lifetime = weakLifetime.lock();
                auto* owner = lifetime
                    ? lifetime->owner.load(std::memory_order_acquire)
                    : nullptr;
                if (owner)
                    owner->transportBecameQuiet();
            });
        });
    project_document_event_listener_token_ =
        timeline_.projectDocumentEvents().addProjectDocumentEventListener(*this);
    publishPlaybackSnapshot();
    // Stored renders wait for the document that refers to them, which is not known yet.
    FrozenTrackAudio::removeAbandonedFiles(cachedAudioDirectory());
}

FrozenTrackManager::~FrozenTrackManager() {
    stopping_.store(true, std::memory_order_release);
    async_lifetime_->owner.store(nullptr, std::memory_order_release);
    if (transport_quiet_listener_token_ != 0)
        engine_.tailProcessManager().removeTransportQuietListener(
            transport_quiet_listener_token_);
    active_playback_snapshot_.store(nullptr, std::memory_order_release);
    if (project_document_event_listener_token_ != 0)
        timeline_.projectDocumentEvents().removeProjectDocumentEventListener(
            project_document_event_listener_token_);

    joinRenderThread();
    if (active_render_)
        engine_.finishOfflineTrackRender(true);

    {
        std::lock_guard lock(loader_mutex_);
        loader_stopping_ = true;
    }
    loader_wake_.notify_all();
    if (loader_thread_.joinable())
        loader_thread_.join();
}

FrozenTrackManagerProjectSerializationExtension&
FrozenTrackManager::projectSerializationExtension() {
    return *project_serialization_extension_;
}

FrozenTrackAudioProcessorExtension&
FrozenTrackManager::audioProcessorExtension() {
    return *audio_processor_extension_;
}

std::string_view FrozenTrackManager::extensionId() const {
    return kExtensionId;
}

bool FrozenTrackManager::shouldProcessAudio(
    SequencerEngine&,
    uapmd_track_index_t trackIndex,
    SequencerTrack&,
    AudioProcessContext&) {
    const auto* snapshot =
        active_playback_snapshot_.load(std::memory_order_acquire);
    if (!snapshot || trackIndex < 0 ||
        static_cast<size_t>(trackIndex) >= snapshot->tracks.size())
        return false;
    const auto* state = snapshot->tracks[static_cast<size_t>(trackIndex)];
    return state &&
        state->runtime_state.load(std::memory_order_acquire) ==
            RuntimeState::Frozen &&
        state->cached_audio.load(std::memory_order_acquire);
}

void FrozenTrackManager::processAudio(
    SequencerEngine& engine,
    uapmd_track_index_t trackIndex,
    SequencerTrack&,
    AudioProcessContext& context) {
    // The extension owns the entire block when shouldProcessAudio() succeeds.
    // Clear first so a short cache, a missing channel, pause, or stop can never
    // expose output left by the previous callback.
    context.clearAudioOutputs();

    const auto* snapshot =
        active_playback_snapshot_.load(std::memory_order_acquire);
    if (!snapshot || trackIndex < 0 ||
        static_cast<size_t>(trackIndex) >= snapshot->tracks.size())
        return;

    auto* state = snapshot->tracks[static_cast<size_t>(trackIndex)];
    if (!state)
        return;
    // Announce the cache before using it, so that the main thread does not release it meanwhile.
    CachedAudio* cachedAudio;
    do {
        cachedAudio = state->cached_audio.load(std::memory_order_seq_cst);
        state->cached_audio_in_use.store(cachedAudio, std::memory_order_seq_cst);
    } while (cachedAudio != state->cached_audio.load(std::memory_order_seq_cst));
    if (!cachedAudio)
        return;

    // The track context carries the render position for this exact audio
    // block. Do not use the engine-wide position here: the timeline pump can
    // prepare contexts ahead of the realtime callback, and transport
    // transitions can update the global position between those two stages.
    const int64_t cacheFrame =
        context.masterContext().playbackPositionSamples() -
        cachedAudio->startSample();
    // Also while stopped, so that the loader has the playhead loaded when playback starts.
    cachedAudio->playbackPosition(cacheFrame);
    if (engine.isPlaybackActive()) {
        const bool waitForDisk = engine.offlineRendering();
        const int32_t frameCount = std::max(0, context.frameCount());
        uint32_t cachedChannel = 0;
        for (int32_t bus = 0; bus < context.audioOutBusCount(); ++bus)
            for (uint32_t channel = 0;
                 channel <
                 static_cast<uint32_t>(context.outputChannelCount(bus));
                 ++channel) {
                auto* output = context.getFloatOutBuffer(bus, channel);
                if (output && cachedChannel < cachedAudio->channelCount())
                    cachedAudio->read(cachedChannel, cacheFrame, output, frameCount, waitForDisk);
                ++cachedChannel;
            }
    }
    state->cached_audio_in_use.store(nullptr, std::memory_order_release);
}

void FrozenTrackManager::audioContentChanged(int32_t trackIndex) {
    const auto referenceId = trackReferenceIdForIndex(trackIndex);
    if (!referenceId.empty())
        invalidateTrack(referenceId);
}

FrozenTrackManager::FreezePolicy
FrozenTrackManager::freezePolicyForTrack(int32_t trackIndex) const {
    const auto referenceId = trackReferenceIdForIndex(trackIndex);
    if (referenceId.empty())
        return FreezePolicy::Off;
    std::lock_guard lock(mutex_);
    if (auto it = policies_by_track_reference_.find(referenceId);
        it != policies_by_track_reference_.end())
        return it->second;
    return FreezePolicy::Off;
}

bool FrozenTrackManager::setFreezePolicyForTrack(
    int32_t trackIndex,
    FreezePolicy policy) {
    const auto referenceId = trackReferenceIdForIndex(trackIndex);
    if (referenceId.empty())
        return false;

    bool startRender = false;
    bool resetLiveGraph = false;
    uint64_t transitionGeneration = 0;
    {
        std::lock_guard lock(mutex_);
        const auto existing = policies_by_track_reference_.find(referenceId);
        const auto oldPolicy = existing == policies_by_track_reference_.end()
            ? FreezePolicy::Off
            : existing->second;
        if (oldPolicy == policy)
            return false;

        auto& runtime = runtime_by_track_reference_[referenceId];
        ++runtime.invalidation_generation;
        transitionGeneration = runtime.invalidation_generation;
        runtime.error_message.clear();
        auto& playbackState =
            playback_states_by_track_reference_[referenceId];
        if (!playbackState)
            playbackState = std::make_unique<PlaybackState>();

        if (policy == FreezePolicy::Off) {
            policies_by_track_reference_.erase(referenceId);
            runtime.render_deferred_until_transport_quiet = false;
            resetLiveGraph = runtime.state == RuntimeState::Frozen;
            const bool activeRender =
                active_render_ &&
                active_render_->track_reference_id == referenceId;
            if (!resetLiveGraph &&
                (!activeRender ||
                 runtime.state != RuntimeState::Rendering)) {
                runtime.state = RuntimeState::Live;
                playbackState->cached_audio.store(
                    nullptr, std::memory_order_release);
            }
        } else {
            policies_by_track_reference_[referenceId] = FreezePolicy::On;
            if (playback_active_.load(std::memory_order_acquire) ||
                !engine_.tailProcessManager().isTransportQuiet()) {
                runtime.render_deferred_until_transport_quiet = true;
                runtime.state = RuntimeState::Live;
            } else {
                runtime.render_deferred_until_transport_quiet = false;
                runtime.state = RuntimeState::Rendering;
                startRender = true;
            }
        }
    }
    if (resetLiveGraph) {
        // Keep serving the immutable cache while the main-thread reset clears
        // suspended plugin DSP and host alignment buffers. Publish the live
        // state before audio processing is admitted again.
        engine_.resetTrackProcessingState(
            trackIndex,
            true,
            [this, &referenceId, transitionGeneration] {
                std::lock_guard lock(mutex_);
                auto runtime =
                    runtime_by_track_reference_.find(referenceId);
                if (runtime == runtime_by_track_reference_.end() ||
                    runtime->second.invalidation_generation !=
                        transitionGeneration)
                    return;
                runtime->second.state = RuntimeState::Live;
                auto& state =
                    playback_states_by_track_reference_[referenceId];
                state->cached_audio.store(
                    nullptr, std::memory_order_release);
                state->policy.store(
                    FreezePolicy::Off, std::memory_order_release);
                state->runtime_state.store(
                    RuntimeState::Live, std::memory_order_release);
            });
    }
    updatePlaybackState(referenceId);
    if (startRender)
        beginRender(referenceId);
    return true;
}

bool FrozenTrackManager::unfreezeTrack(int32_t trackIndex) {
    return setFreezePolicyForTrack(trackIndex, FreezePolicy::Off);
}

void FrozenTrackManager::transportPlaybackStarted() {
    playback_active_.store(true, std::memory_order_release);
    std::lock_guard lock(mutex_);
    for (auto& [referenceId, runtime] :
         runtime_by_track_reference_) {
        if (runtime.state != RuntimeState::Rendering ||
            !policies_by_track_reference_.contains(referenceId))
            continue;
        ++runtime.invalidation_generation;
        runtime.state = RuntimeState::Live;
        runtime.render_deferred_until_transport_quiet = true;
        auto& state = playback_states_by_track_reference_[referenceId];
        if (!state)
            state = std::make_unique<PlaybackState>();
        state->policy.store(
            FreezePolicy::On, std::memory_order_release);
        state->runtime_state.store(
            RuntimeState::Live, std::memory_order_release);
        state->cached_audio.store(nullptr, std::memory_order_release);
    }
}

void FrozenTrackManager::transportPlaybackStopped() {
    playback_active_.store(false, std::memory_order_release);
    // Play/Resume may have been deferred while an active render restores the
    // plugin instances. Stop/Pause revokes that deferred user request: once
    // the renderer completes, it may resume queued freezing work, but must
    // never change the transport state itself.
    std::lock_guard lock(mutex_);
    pending_playback_start_ = {};
}

void FrozenTrackManager::transportBecameQuiet() {
    if (stopping_.load(std::memory_order_acquire) ||
        playback_active_.load(std::memory_order_acquire) ||
        !engine_.tailProcessManager().isTransportQuiet())
        return;
    std::vector<std::string> deferred;
    {
        std::lock_guard lock(mutex_);
        for (auto& [referenceId, runtime] :
             runtime_by_track_reference_) {
            if (!runtime.render_deferred_until_transport_quiet ||
                !policies_by_track_reference_.contains(referenceId))
                continue;
            runtime.render_deferred_until_transport_quiet = false;
            deferred.push_back(referenceId);
        }
    }
    for (const auto& referenceId : deferred)
        invalidateTrack(referenceId);
}

FrozenTrackManager::RuntimeState
FrozenTrackManager::runtimeStateForTrack(int32_t trackIndex) const {
    const auto referenceId = trackReferenceIdForIndex(trackIndex);
    if (referenceId.empty())
        return RuntimeState::Live;
    std::lock_guard lock(mutex_);
    if (auto it = runtime_by_track_reference_.find(referenceId);
        it != runtime_by_track_reference_.end())
        return it->second.state;
    return RuntimeState::Live;
}

std::optional<OfflineRenderProgress>
FrozenTrackManager::renderProgressForTrack(int32_t trackIndex) const {
    const auto referenceId = trackReferenceIdForIndex(trackIndex);
    if (referenceId.empty())
        return std::nullopt;
    std::lock_guard lock(mutex_);
    if (!active_render_ ||
        active_render_->track_reference_id != referenceId)
        return std::nullopt;
    return active_render_->progress;
}

std::optional<FrozenTrackManager::FrozenAudioSummary>
FrozenTrackManager::frozenAudioSummaryForTrack(int32_t trackIndex) const {
    const auto referenceId = trackReferenceIdForIndex(trackIndex);
    if (referenceId.empty())
        return std::nullopt;
    std::shared_ptr<CachedAudio> cachedAudio;
    {
        std::lock_guard lock(mutex_);
        const auto it = playback_states_by_track_reference_.find(referenceId);
        const auto* published = it != playback_states_by_track_reference_.end() && it->second
            ? it->second->cached_audio.load(std::memory_order_acquire)
            : nullptr;
        if (!published)
            return std::nullopt;
        for (const auto& retained : retained_cached_audio_)
            if (retained.get() == published)
                cachedAudio = retained;
    }
    if (!cachedAudio)
        return std::nullopt;
    // Reads the file without the lock; the shared reference keeps it open.
    const auto measured = cachedAudio->summarize();
    FrozenAudioSummary summary;
    summary.startSample = cachedAudio->startSample();
    summary.channels = cachedAudio->channelCount();
    summary.frames = measured.frames;
    summary.peak = measured.peak;
    summary.rms = measured.rms;
    return summary;
}

uint64_t FrozenTrackManager::invalidationGenerationForTrack(
    int32_t trackIndex) const {
    const auto referenceId = trackReferenceIdForIndex(trackIndex);
    if (referenceId.empty())
        return 0;
    std::lock_guard lock(mutex_);
    if (auto it = runtime_by_track_reference_.find(referenceId);
        it != runtime_by_track_reference_.end())
        return it->second.invalidation_generation;
    return 1;
}

std::string FrozenTrackManager::errorMessageForTrack(int32_t trackIndex) const {
    const auto referenceId = trackReferenceIdForIndex(trackIndex);
    if (referenceId.empty())
        return {};
    std::lock_guard lock(mutex_);
    if (auto it = runtime_by_track_reference_.find(referenceId);
        it != runtime_by_track_reference_.end())
        return it->second.error_message;
    return {};
}

bool FrozenTrackManager::isTrackBusy(int32_t trackIndex) const {
    return runtimeStateForTrack(trackIndex) == RuntimeState::Rendering;
}

bool FrozenTrackManager::isInstanceBusy(int32_t instanceId) const {
    const auto trackIndex = engine_.findTrackIndexForInstance(instanceId);
    return trackIndex >= 0 && isTrackBusy(trackIndex);
}

bool FrozenTrackManager::hasBusyTrack() const {
    std::lock_guard lock(mutex_);
    return std::ranges::any_of(
        runtime_by_track_reference_,
        [](const auto& entry) {
            return entry.second.state == RuntimeState::Rendering;
        });
}

void FrozenTrackManager::projectTrackBecameDirty(int32_t trackIndex) {
    if (trackIndex == kMasterTrackIndex) {
        invalidateAllTracks();
        return;
    }
    audioContentChanged(trackIndex);
}

bool FrozenTrackManager::requestPlaybackAfterBusyTrackRestored(
    std::function<void()> startPlayback) {
    std::lock_guard lock(mutex_);
    // Queued tracks are Live while another track owns the renderer. Preserve
    // their requests before clearing the execution queue for playback; the
    // Rendering-only cancellation below cannot discover these waiting tracks.
    for (const auto& referenceId : queued_renders_)
        if (policies_by_track_reference_.contains(referenceId))
            runtime_by_track_reference_[referenceId]
                .render_deferred_until_transport_quiet = true;
    bool hasActiveRender = false;
    for (auto& [referenceId, runtime] : runtime_by_track_reference_) {
        if (runtime.state != RuntimeState::Rendering ||
            !policies_by_track_reference_.contains(referenceId))
            continue;
        ++runtime.invalidation_generation;
        runtime.render_deferred_until_transport_quiet = true;
        if (active_render_ &&
            active_render_->track_reference_id == referenceId) {
            hasActiveRender = true;
            continue;
        }
        runtime.state = RuntimeState::Live;
        auto& state = playback_states_by_track_reference_[referenceId];
        if (!state)
            state = std::make_unique<PlaybackState>();
        state->policy.store(FreezePolicy::On, std::memory_order_release);
        state->runtime_state.store(
            RuntimeState::Live, std::memory_order_release);
        state->cached_audio.store(nullptr, std::memory_order_release);
    }
    queued_renders_.clear();
    if (!hasActiveRender)
        return false;

    // Playback was explicitly requested while the existing instances were in
    // use by the renderer. Keep the request only until cancellation restores
    // those instances; a successful freeze completion never creates this
    // callback on its own.
    pending_playback_start_ = std::move(startPlayback);
    return true;
}

void FrozenTrackManager::projectLoaded(const ProjectDocumentEvent&) {
    clearAllPlaybackCaches();
}

void FrozenTrackManager::projectClosing(const ProjectDocumentEvent&) {
    {
        std::lock_guard lock(mutex_);
        policies_by_track_reference_.clear();
        runtime_by_track_reference_.clear();
        for (auto& [_, state] : playback_states_by_track_reference_) {
            state->policy.store(FreezePolicy::Off, std::memory_order_release);
            state->runtime_state.store(
                RuntimeState::Live, std::memory_order_release);
            state->cached_audio.store(nullptr, std::memory_order_release);
        }
    }
    publishPlaybackSnapshot();
}

void FrozenTrackManager::trackAdded(const ProjectDocumentEvent& event) {
    if (!event.trackId())
        return;
    {
        std::lock_guard lock(mutex_);
        policies_by_track_reference_.erase(*event.trackId());
        runtime_by_track_reference_[*event.trackId()].state =
            RuntimeState::Live;
        auto& state = playback_states_by_track_reference_[*event.trackId()];
        if (!state)
            state = std::make_unique<PlaybackState>();
        state->policy.store(FreezePolicy::Off, std::memory_order_release);
        state->runtime_state.store(
            RuntimeState::Live, std::memory_order_release);
        state->cached_audio.store(nullptr, std::memory_order_release);
    }
    publishPlaybackSnapshot();
}

void FrozenTrackManager::trackRemoved(const ProjectDocumentEvent& event) {
    if (!event.trackId())
        return;
    {
        std::lock_guard lock(mutex_);
        policies_by_track_reference_.erase(*event.trackId());
        runtime_by_track_reference_.erase(*event.trackId());
        if (auto it =
                playback_states_by_track_reference_.find(*event.trackId());
            it != playback_states_by_track_reference_.end()) {
            it->second->policy.store(
                FreezePolicy::Off, std::memory_order_release);
            it->second->runtime_state.store(
                RuntimeState::Live, std::memory_order_release);
            it->second->cached_audio.store(
                nullptr, std::memory_order_release);
        }
    }
    // PlaybackState objects are intentionally retained for the manager's
    // lifetime. Older realtime snapshots may still contain their addresses.
    publishPlaybackSnapshot();
}

void FrozenTrackManager::trackChanged(const ProjectDocumentEvent& event) {
    // These controls run after the track graph or frozen cache, so changing
    // them, including through undo or redo, can reuse the rendered audio.
    if (event.type() == "track-mute-changed" ||
        event.type() == "track-solo-changed" ||
        event.type() == "track-output-panners-changed")
        return;
    // The policy transition itself creates or revokes the frozen render. It is
    // not source material that should invalidate the render it just started.
    if (event.type() == "track-freeze-policy-changed")
        return;
    invalidateTrackForDocumentEvent(event);
}

// A frozen render is a recording of what the track produced at one moment. Any
// change to the track's clips makes it wrong, so it is revoked here rather than
// relying on each call site to remember. Revoking is idempotent -- it bumps a
// monotonic generation counter -- so explicit engine dirty notifications and
// document-event invalidation remain harmless when both observe one edit.
//
// Plugin graph changes use the same invalidation path, with the graph listener
// excluding the freeze renderer's temporary transitions while Rendering.
void FrozenTrackManager::invalidateTrackForDocumentEvent(
    const ProjectDocumentEvent& event) {
    if (!event.trackId())
        return;
    invalidateTrack(*event.trackId());
}

void FrozenTrackManager::clipAdded(const ProjectDocumentEvent& event) {
    invalidateTrackForDocumentEvent(event);
}

void FrozenTrackManager::clipRemoved(const ProjectDocumentEvent& event) {
    invalidateTrackForDocumentEvent(event);
}

void FrozenTrackManager::clipChanged(const ProjectDocumentEvent& event) {
    invalidateTrackForDocumentEvent(event);
}

void FrozenTrackManager::audioSourceAdded(const ProjectDocumentEvent&) {
}

void FrozenTrackManager::audioSourceRemoved(const ProjectDocumentEvent&) {
}

void FrozenTrackManager::audioSourceChanged(const ProjectDocumentEvent&) {
}

void FrozenTrackManager::pluginGraphChanged(
    const ProjectDocumentEvent& event) {
    if (!event.trackId())
        return;
    const auto trackIndex = trackIndexForReferenceId(*event.trackId());
    // The freeze renderer temporarily replaces and restores the live graph
    // while a track is Rendering. Those internal transitions must not revoke
    // the render they are currently producing. User graph edits are rejected
    // while Rendering and are therefore safe to invalidate here otherwise.
    if (trackIndex >= 0 && isTrackBusy(trackIndex))
        return;
    invalidateTrackForDocumentEvent(event);
}

void FrozenTrackManager::masterTrackChanged(const ProjectDocumentEvent&) {
}

bool FrozenTrackManager::saveProjectExtensionData(
    ProjectSerializationWriteContext& context,
    std::string& error) {
    std::unordered_map<std::string, FreezePolicy> policies;
    // A render that is Frozen now matches the document being saved, as every edit revokes it.
    std::vector<std::pair<std::string, std::shared_ptr<CachedAudio>>> frozen;
    {
        std::lock_guard lock(mutex_);
        policies = policies_by_track_reference_;
        for (const auto& [referenceId, runtime] : runtime_by_track_reference_) {
            if (runtime.state != RuntimeState::Frozen || !policies.contains(referenceId))
                continue;
            const auto state = playback_states_by_track_reference_.find(referenceId);
            const auto* published = state != playback_states_by_track_reference_.end() && state->second
                ? state->second->cached_audio.load(std::memory_order_acquire)
                : nullptr;
            for (const auto& retained : retained_cached_audio_)
                if (published && retained.get() == published)
                    frozen.emplace_back(referenceId, retained);
        }
    }

    std::string manifest(kManifestHeader);
    manifest += "\n";
    for (const auto& [referenceId, policy] : policies)
        if (!referenceId.empty() && policy == FreezePolicy::On)
            manifest += "track." + referenceId + "=on\n";
    std::vector<std::string> storedTokens;
    for (const auto& [referenceId, audio] : frozen)
        if (audio->persist()) {
            manifest += std::string(kCachePrefix) + referenceId + "=" + audio->token() + "\n";
            storedTokens.push_back(audio->token());
        }

    const bool written = context.writeExtensionFile(
        extensionId(),
        kManifestPath,
        std::vector<uint8_t>(manifest.begin(), manifest.end()),
        error);
    FrozenTrackAudio::collectGarbage(cachedAudioDirectory(), kStoredCachedAudioLimitBytes, storedTokens);
    return written;
}

bool FrozenTrackManager::loadProjectExtensionData(
    ProjectSerializationReadContext& context,
    std::string& error) {
    std::string readError;
    auto bytes =
        context.readExtensionFile(extensionId(), kManifestPath, readError);
    std::unordered_map<std::string, FreezePolicy> policies;
    std::unordered_map<std::string, std::string> tokens;
    if (bytes) {
        std::string_view manifest(
            reinterpret_cast<const char*>(bytes->data()), bytes->size());
        const auto newline = manifest.find('\n');
        const auto header = manifest.substr(0, newline);
        if (header != kManifestHeader && header != kLegacyManifestHeader) {
            error = "Unsupported track-freezing manifest version.";
            return false;
        }

        size_t offset =
            newline == std::string_view::npos ? manifest.size() : newline + 1;
        while (offset < manifest.size()) {
            const auto lineEnd = manifest.find('\n', offset);
            const auto line = trim(manifest.substr(offset, lineEnd - offset));
            offset = lineEnd == std::string_view::npos
                ? manifest.size()
                : lineEnd + 1;
            const auto equals = line.find('=');
            if (equals == std::string_view::npos)
                continue;
            const auto key = trim(line.substr(0, equals));
            const auto value = trim(line.substr(equals + 1));
            constexpr std::string_view trackPrefix{"track."};
            if (key.starts_with(trackPrefix) && value == "on") {
                const auto referenceId = key.substr(trackPrefix.size());
                if (!referenceId.empty())
                    policies.emplace(referenceId, FreezePolicy::On);
            } else if (key.starts_with(kCachePrefix) && !value.empty())
                tokens.emplace(std::string(key.substr(kCachePrefix.size())), std::string(value));
        }
    }

    std::vector<std::string> toRender;
    std::vector<std::tuple<std::string, std::string, uint64_t>> toRestore;
    {
        std::lock_guard lock(mutex_);
        policies_by_track_reference_ = std::move(policies);
        runtime_by_track_reference_.clear();
        for (const auto& [referenceId, _] : policies_by_track_reference_) {
            // Restoring counts as Rendering: busy, so that state reports from loading plugins revoke nothing.
            auto& runtime = runtime_by_track_reference_[referenceId];
            runtime.state = RuntimeState::Rendering;
            auto& state = playback_states_by_track_reference_[referenceId];
            if (!state)
                state = std::make_unique<PlaybackState>();
            state->cached_audio.store(nullptr, std::memory_order_release);
            if (const auto token = tokens.find(referenceId); token != tokens.end())
                toRestore.emplace_back(referenceId, token->second, runtime.invalidation_generation);
            else
                toRender.push_back(referenceId);
        }
    }
    clearAllPlaybackCaches();
    error.clear();
    std::vector<std::string> storedTokens;
    for (const auto& [_, token] : tokens)
        storedTokens.push_back(token);
    FrozenTrackAudio::collectGarbage(cachedAudioDirectory(), kStoredCachedAudioLimitBytes, storedTokens);
    for (auto& [referenceId, token, generation] : toRestore)
        beginRestore(std::move(referenceId), std::move(token), generation);
    for (const auto& referenceId : toRender)
        beginRender(referenceId);
    return true;
}

std::string FrozenTrackManager::trackReferenceIdForIndex(
    int32_t trackIndex) const {
    if (trackIndex < 0)
        return {};
    auto tracks = timeline_.tracks();
    if (static_cast<size_t>(trackIndex) >= tracks.size() ||
        !tracks[static_cast<size_t>(trackIndex)])
        return {};
    return tracks[static_cast<size_t>(trackIndex)]->referenceId();
}

int32_t FrozenTrackManager::trackIndexForReferenceId(
    std::string_view trackReferenceId) const {
    auto tracks = timeline_.tracks();
    for (size_t index = 0; index < tracks.size(); ++index)
        if (tracks[index] &&
            tracks[index]->referenceId() == trackReferenceId)
            return static_cast<int32_t>(index);
    return -1;
}

void FrozenTrackManager::invalidateTrack(
    std::string_view trackReferenceId) {
    if (trackReferenceId.empty())
        return;
    if (playback_active_.load(std::memory_order_acquire) ||
        !engine_.tailProcessManager().isTransportQuiet()) {
        std::lock_guard lock(mutex_);
        const std::string referenceId(trackReferenceId);
        auto& runtime = runtime_by_track_reference_[referenceId];
        ++runtime.invalidation_generation;
        runtime.error_message.clear();
        if (!policies_by_track_reference_.contains(referenceId))
            return;
        runtime.render_deferred_until_transport_quiet = true;
        if (runtime.state == RuntimeState::Rendering) {
            runtime.state = RuntimeState::Live;
            auto& state =
                playback_states_by_track_reference_[referenceId];
            if (!state)
                state = std::make_unique<PlaybackState>();
            state->policy.store(
                FreezePolicy::On, std::memory_order_release);
            state->runtime_state.store(
                RuntimeState::Live, std::memory_order_release);
            state->cached_audio.store(
                nullptr, std::memory_order_release);
        }
        return;
    }

    bool rerender = false;
    bool resetLiveGraph = false;
    uint64_t transitionGeneration = 0;
    {
        std::lock_guard lock(mutex_);
        const std::string referenceId(trackReferenceId);
        auto& runtime = runtime_by_track_reference_[referenceId];
        ++runtime.invalidation_generation;
        transitionGeneration = runtime.invalidation_generation;
        runtime.error_message.clear();
        rerender =
            policies_by_track_reference_.contains(referenceId);
        resetLiveGraph = runtime.state == RuntimeState::Frozen;
        if (!resetLiveGraph)
            runtime.state =
                rerender ? RuntimeState::Rendering : RuntimeState::Live;
        auto& state = playback_states_by_track_reference_[referenceId];
        if (!state)
            state = std::make_unique<PlaybackState>();
        if (!resetLiveGraph)
            state->cached_audio.store(nullptr, std::memory_order_release);
    }
    if (resetLiveGraph) {
        const auto trackIndex =
            trackIndexForReferenceId(trackReferenceId);
        const auto transition = [this,
                                 referenceId =
                                     std::string(trackReferenceId),
                                 transitionGeneration,
                                 &rerender] {
            std::lock_guard lock(mutex_);
            auto runtime =
                runtime_by_track_reference_.find(referenceId);
            if (runtime == runtime_by_track_reference_.end() ||
                runtime->second.invalidation_generation !=
                    transitionGeneration) {
                rerender = false;
                return;
            }
            rerender =
                policies_by_track_reference_.contains(referenceId);
            runtime->second.state =
                rerender ? RuntimeState::Rendering : RuntimeState::Live;
            auto& state =
                playback_states_by_track_reference_[referenceId];
            state->cached_audio.store(
                nullptr, std::memory_order_release);
            state->policy.store(
                rerender ? FreezePolicy::On : FreezePolicy::Off,
                std::memory_order_release);
            state->runtime_state.store(
                runtime->second.state, std::memory_order_release);
        };
        if (trackIndex >= 0)
            engine_.resetTrackProcessingState(
                trackIndex, true, transition);
        else
            transition();
    }
    updatePlaybackState(trackReferenceId);
    if (rerender)
        beginRender(std::string(trackReferenceId));
}

void FrozenTrackManager::invalidateAllTracks() {
    std::vector<std::string> referenceIds;
    {
        std::lock_guard lock(mutex_);
        referenceIds.reserve(runtime_by_track_reference_.size());
        for (const auto& [referenceId, _] :
             runtime_by_track_reference_)
            referenceIds.push_back(referenceId);
    }
    for (const auto& referenceId : referenceIds)
        invalidateTrack(referenceId);
}

void FrozenTrackManager::beginRender(std::string trackReferenceId) {
    const std::weak_ptr<AsyncLifetime> weakLifetime(async_lifetime_);
    remidy::EventLoop::enqueueTaskOnMainThread(
        [weakLifetime, trackReferenceId = std::move(trackReferenceId)]() mutable {
            const auto lifetime = weakLifetime.lock();
            auto* owner = lifetime
                ? lifetime->owner.load(std::memory_order_acquire)
                : nullptr;
            if (owner)
                owner->prepareRender(std::move(trackReferenceId));
        });
}

void FrozenTrackManager::prepareRender(std::string trackReferenceId) {
    if (stopping_.load(std::memory_order_acquire))
        return;
    bool trackRenderActive;
    {
        std::lock_guard lock(mutex_);
        trackRenderActive = static_cast<bool>(active_render_);
    }
    if ((engine_.offlineRendering() && !trackRenderActive) ||
        playback_active_.load(std::memory_order_acquire) ||
        !engine_.tailProcessManager().isTransportQuiet()) {
        std::lock_guard lock(mutex_);
        auto runtime =
            runtime_by_track_reference_.find(trackReferenceId);
        if (runtime == runtime_by_track_reference_.end() ||
            !policies_by_track_reference_.contains(trackReferenceId))
            return;
        runtime->second.state = RuntimeState::Live;
        runtime->second.render_deferred_until_transport_quiet = true;
        auto& state =
            playback_states_by_track_reference_[trackReferenceId];
        if (!state)
            state = std::make_unique<PlaybackState>();
        state->policy.store(
            FreezePolicy::On, std::memory_order_release);
        state->runtime_state.store(
            RuntimeState::Live, std::memory_order_release);
        state->cached_audio.store(nullptr, std::memory_order_release);
        return;
    }

    bool queued = false;
    {
        std::lock_guard lock(mutex_);
        if (active_render_) {
            if (std::ranges::find(
                    queued_renders_, trackReferenceId) ==
                queued_renders_.end())
                queued_renders_.push_back(trackReferenceId);
            auto& runtime =
                runtime_by_track_reference_[trackReferenceId];
            runtime.state = RuntimeState::Live;
            queued = true;
        }
    }
    if (queued) {
        updatePlaybackState(trackReferenceId);
        return;
    }

    const auto trackIndex = trackIndexForReferenceId(trackReferenceId);
    if (trackIndex < 0)
        return;

    auto operation = std::make_shared<RenderOperation>();
    operation->track_reference_id = std::move(trackReferenceId);
    operation->settings.trackIndex = trackIndex;
    operation->settings.startSample = 0;
    // The plugins run at the engine rate; the timeline state keeps its default.
    operation->settings.sampleRate =
        std::max(1, engine_.currentSampleRate());
    operation->settings.bufferSize = kRenderBufferSize;
    operation->settings.umpBufferSize =
        static_cast<uint32_t>(engine_.umpBufferSizeInBytes());
    std::string audioError;
    operation->audio = FrozenTrackAudio::create(cachedAudioDirectory(), audioError);
    operation->settings.sink = operation->audio.get();
    {
        std::lock_guard lock(mutex_);
        auto runtime =
            runtime_by_track_reference_.find(operation->track_reference_id);
        if (runtime == runtime_by_track_reference_.end() ||
            !policies_by_track_reference_.contains(
                operation->track_reference_id))
            return;
        operation->generation = runtime->second.invalidation_generation;
    }

    if (!operation->audio) {
        failRender(operation, std::move(audioError));
        return;
    }

    if (engine_.trackHasLiveInput(trackIndex)) {
        failRender(
            operation,
            "Tracks with device audio input cannot be frozen.");
        return;
    }

    const auto bounds = timeline_.calculateTrackContentBounds(trackIndex);
    if (!bounds.hasContent || bounds.lastSample <= 0) {
        failRender(operation, "The track has no renderable timeline content.");
        return;
    }
    operation->settings.endSample = bounds.lastSample;
    operation->settings.include_plugin_tail = true;
    operation->progress.totalFrames =
        operation->settings.endSample - operation->settings.startSample;
    operation->progress.totalSeconds =
        static_cast<double>(operation->progress.totalFrames) /
        static_cast<double>(operation->settings.sampleRate);

    {
        std::lock_guard lock(mutex_);
        runtime_by_track_reference_[operation->track_reference_id].state = RuntimeState::Rendering;
    }
    updatePlaybackState(operation->track_reference_id);
    std::string error;
    if (!engine_.beginOfflineTrackRender(operation->settings, error)) {
        failRender(operation, std::move(error));
        startNextQueuedRender();
        return;
    }
    {
        std::lock_guard lock(mutex_);
        active_render_ = operation;
        auto& runtime =
            runtime_by_track_reference_[operation->track_reference_id];
        runtime.state = RuntimeState::Rendering;
    }
    updatePlaybackState(operation->track_reference_id);
    startRenderThread(operation);
}

void FrozenTrackManager::startRenderThread(
    const std::shared_ptr<RenderOperation>& operation) {
    joinRenderThread();
    render_thread_ = std::thread([this, operation] { renderOnThread(operation); });
}

void FrozenTrackManager::joinRenderThread() {
    if (render_thread_.joinable())
        render_thread_.join();
}

void FrozenTrackManager::renderOnThread(
    const std::shared_ptr<RenderOperation>& operation) {
    OfflineTrackRenderStepResult step;
    while (operationIsCurrent(*operation)) {
        step = engine_.renderOfflineTrackStep(std::numeric_limits<uint32_t>::max());
        {
            std::lock_guard lock(mutex_);
            if (active_render_ == operation)
                operation->progress = step.progress;
        }
        if (step.state != OfflineTrackRenderStepState::InProgress)
            break;
        if (step.nextBlockTime && !waitForRenderBlock(*step.nextBlockTime, [&] { return !operationIsCurrent(*operation); }))
            break;
        // A project edit may be waiting for the step that just ended.
        std::this_thread::yield();
    }
    const std::weak_ptr<AsyncLifetime> weakLifetime(async_lifetime_);
    remidy::EventLoop::enqueueTaskOnMainThread(
        [weakLifetime, operation, step] {
            const auto lifetime = weakLifetime.lock();
            auto* owner = lifetime
                ? lifetime->owner.load(std::memory_order_acquire)
                : nullptr;
            if (owner)
                owner->finishRenderOnMainThread(operation, step);
        });
}

void FrozenTrackManager::finishRenderOnMainThread(
    const std::shared_ptr<RenderOperation>& operation,
    OfflineTrackRenderStepResult step) {
    joinRenderThread();
    if (!operationIsCurrent(*operation)) {
        engine_.finishOfflineTrackRender(
            true,
            [this, &operation](OfflineTrackRenderResult&) {
                {
                    std::lock_guard lock(mutex_);
                    auto runtime = runtime_by_track_reference_.find(
                        operation->track_reference_id);
                    if (runtime != runtime_by_track_reference_.end()) {
                        runtime->second.state = RuntimeState::Live;
                        runtime->second.error_message.clear();
                    }
                }
                updatePlaybackState(operation->track_reference_id);
            });
        completeRenderOperation(operation);
        return;
    }

    if (step.state == OfflineTrackRenderStepState::Error) {
        engine_.finishOfflineTrackRender(
            false,
            [this, &operation, &step](OfflineTrackRenderResult& result) {
                if (result.errorMessage.empty())
                    result.errorMessage = std::move(step.errorMessage);
                failRender(operation, std::move(result.errorMessage));
            });
    } else {
        engine_.finishOfflineTrackRender(
            false,
            [this, &operation](OfflineTrackRenderResult& result) {
                finishRender(operation, std::move(result));
            });
    }
    completeRenderOperation(operation);
}

void FrozenTrackManager::completeRenderOperation(
    const std::shared_ptr<RenderOperation>& operation) {
    std::function<void()> startPlayback;
    {
        std::lock_guard lock(mutex_);
        if (active_render_ == operation)
            active_render_.reset();
        startPlayback = std::move(pending_playback_start_);
    }
    if (startPlayback) {
        // The operation was invalidated by an explicit Play/Resume request.
        // Its state has been restored and its output was not published.
        startPlayback();
        return;
    }
    startNextQueuedRender();
}

void FrozenTrackManager::startNextQueuedRender() {
    while (true) {
        std::string referenceId;
        {
            std::lock_guard lock(mutex_);
            if (active_render_ || queued_renders_.empty())
                return;
            referenceId = std::move(queued_renders_.front());
            queued_renders_.pop_front();
            if (!policies_by_track_reference_.contains(referenceId))
                continue;
        }
        beginRender(std::move(referenceId));
        return;
    }
}

void FrozenTrackManager::finishRender(
    const std::shared_ptr<RenderOperation>& operation,
    OfflineTrackRenderResult result) {
    if (!result.success) {
        if (!result.canceled)
            failRender(operation, std::move(result.errorMessage));
        return;
    }

    const auto trackIndex =
        trackIndexForReferenceId(operation->track_reference_id);
    if (trackIndex < 0)
        return;

    auto cachedAudio = std::move(operation->audio);
    std::string error;
    if (!cachedAudio ||
        !cachedAudio->finishWriting(
            result.startSample,
            result.busChannelCounts,
            result.busLatencyShifts,
            identityForTrack(engine_, trackIndex, result.busChannelCounts.size()),
            error)) {
        failRender(operation, std::move(error));
        return;
    }
    publishCachedAudio(operation->track_reference_id, operation->generation, trackIndex, std::move(cachedAudio));
}

void FrozenTrackManager::beginRestore(std::string trackReferenceId, std::string token, uint64_t generation) {
    const std::weak_ptr<AsyncLifetime> weakLifetime(async_lifetime_);
    remidy::EventLoop::enqueueTaskOnMainThread(
        [weakLifetime, trackReferenceId = std::move(trackReferenceId), token = std::move(token), generation] {
            const auto lifetime = weakLifetime.lock();
            auto* owner = lifetime
                ? lifetime->owner.load(std::memory_order_acquire)
                : nullptr;
            if (owner)
                owner->restoreCachedAudio(trackReferenceId, token, generation);
        });
}

void FrozenTrackManager::restoreCachedAudio(
    const std::string& trackReferenceId,
    const std::string& token,
    uint64_t generation) {
    if (stopping_.load(std::memory_order_acquire))
        return;
    {
        std::lock_guard lock(mutex_);
        const auto runtime = runtime_by_track_reference_.find(trackReferenceId);
        // Revoked meanwhile: whatever revoked it has taken care of rendering again.
        if (runtime == runtime_by_track_reference_.end() ||
            runtime->second.invalidation_generation != generation ||
            runtime->second.state != RuntimeState::Rendering ||
            !policies_by_track_reference_.contains(trackReferenceId))
            return;
    }
    const auto trackIndex = trackIndexForReferenceId(trackReferenceId);
    std::shared_ptr<CachedAudio> cachedAudio;
    if (trackIndex >= 0 && !playback_active_.load(std::memory_order_acquire) &&
        engine_.tailProcessManager().isTransportQuiet()) {
        std::string error;
        cachedAudio = FrozenTrackAudio::open(cachedAudioDirectory(), token, error);
        if (cachedAudio &&
            cachedAudio->identity() !=
                identityForTrack(engine_, trackIndex, cachedAudio->identity().busLatencies.size()))
            cachedAudio.reset();
    }
    if (!cachedAudio) {
        prepareRender(trackReferenceId);
        return;
    }
    publishCachedAudio(trackReferenceId, generation, trackIndex, std::move(cachedAudio));
}

void FrozenTrackManager::publishCachedAudio(
    const std::string& trackReferenceId,
    uint64_t generation,
    int32_t trackIndex,
    std::shared_ptr<CachedAudio> cachedAudio) {
    // Load the playhead's surroundings now, so that playback starts with them in memory.
    cachedAudio->playbackPosition(engine_.playbackPosition() - cachedAudio->startSample());
    while (cachedAudio->loadAhead()) {
    }

    // Clear live graph buffers and publish the immutable cache as one audio-
    // excluded transition. Otherwise a callback can refill an alignment or
    // pump buffer between the clear and the state change.
    engine_.resetTrackProcessingState(
        trackIndex,
        false,
        [this, &trackReferenceId, generation, &cachedAudio] {
            std::lock_guard lock(mutex_);
            if (playback_active_.load(std::memory_order_acquire))
                return;
            auto runtime = runtime_by_track_reference_.find(
                trackReferenceId);
            if (runtime == runtime_by_track_reference_.end() ||
                runtime->second.invalidation_generation != generation ||
                !policies_by_track_reference_.contains(
                    trackReferenceId))
                return;

            auto& playbackState =
                playback_states_by_track_reference_[trackReferenceId];
            if (!playbackState)
                playbackState = std::make_unique<PlaybackState>();
            auto* published = cachedAudio.get();
            retainCachedAudio(std::move(cachedAudio));
            playbackState->cached_audio.store(
                published, std::memory_order_release);
            runtime->second.state = RuntimeState::Frozen;
            runtime->second.error_message.clear();
            playbackState->policy.store(
                FreezePolicy::On, std::memory_order_release);
            playbackState->runtime_state.store(
                RuntimeState::Frozen, std::memory_order_release);
            releaseUnusedCachedAudio();
        });
}

void FrozenTrackManager::failRender(
    const std::shared_ptr<RenderOperation>& operation,
    std::string error) {
    std::lock_guard lock(mutex_);
    auto runtime =
        runtime_by_track_reference_.find(operation->track_reference_id);
    if (runtime == runtime_by_track_reference_.end() ||
        runtime->second.invalidation_generation != operation->generation ||
        !policies_by_track_reference_.contains(
            operation->track_reference_id))
        return;
    runtime->second.state = RuntimeState::Error;
    runtime->second.error_message =
        error.empty() ? "Track rendering failed." : std::move(error);
    auto& state =
        playback_states_by_track_reference_[operation->track_reference_id];
    if (!state)
        state = std::make_unique<PlaybackState>();
    state->cached_audio.store(nullptr, std::memory_order_release);
    state->policy.store(FreezePolicy::On, std::memory_order_release);
    state->runtime_state.store(
        RuntimeState::Error, std::memory_order_release);
}

bool FrozenTrackManager::operationIsCurrent(
    const RenderOperation& operation) const {
    if (stopping_.load(std::memory_order_acquire))
        return false;
    if (playback_active_.load(std::memory_order_acquire))
        return false;
    std::lock_guard lock(mutex_);
    const auto runtime =
        runtime_by_track_reference_.find(operation.track_reference_id);
    return runtime != runtime_by_track_reference_.end() &&
        runtime->second.invalidation_generation == operation.generation &&
        policies_by_track_reference_.contains(operation.track_reference_id);
}

void FrozenTrackManager::updatePlaybackState(
    std::string_view trackReferenceId) {
    std::lock_guard lock(mutex_);
    const std::string referenceId(trackReferenceId);
    auto& state = playback_states_by_track_reference_[referenceId];
    if (!state)
        state = std::make_unique<PlaybackState>();
    const auto policy = policies_by_track_reference_.contains(referenceId)
        ? FreezePolicy::On
        : FreezePolicy::Off;
    const auto runtime = runtime_by_track_reference_.contains(referenceId)
        ? runtime_by_track_reference_.at(referenceId).state
        : RuntimeState::Live;
    state->policy.store(policy, std::memory_order_release);
    state->runtime_state.store(runtime, std::memory_order_release);
    if (runtime != RuntimeState::Frozen)
        state->cached_audio.store(nullptr, std::memory_order_release);
    releaseUnusedCachedAudio();
}

void FrozenTrackManager::publishPlaybackSnapshot() {
    std::lock_guard lock(mutex_);
    auto snapshot = std::make_unique<PlaybackSnapshot>();
    const auto tracks = timeline_.tracks();
    snapshot->tracks.resize(tracks.size(), nullptr);
    for (size_t index = 0; index < tracks.size(); ++index) {
        if (!tracks[index])
            continue;
        const auto& referenceId = tracks[index]->referenceId();
        auto& state = playback_states_by_track_reference_[referenceId];
        if (!state)
            state = std::make_unique<PlaybackState>();
        snapshot->tracks[index] = state.get();
    }
    const auto* published = snapshot.get();
    playback_snapshots_.push_back(std::move(snapshot));
    active_playback_snapshot_.store(published, std::memory_order_release);
    releaseUnusedCachedAudio();
}

void FrozenTrackManager::releaseUnusedCachedAudio() {
    const auto inUse = [this](const CachedAudio* audio) {
        for (const auto& [_, state] : playback_states_by_track_reference_)
            if (state &&
                (state->cached_audio.load(std::memory_order_seq_cst) == audio ||
                 state->cached_audio_in_use.load(std::memory_order_seq_cst) == audio))
                return true;
        return false;
    };
    std::vector<std::shared_ptr<CachedAudio>> kept;
    std::vector<std::shared_ptr<CachedAudio>> released;
    for (auto& audio : retained_cached_audio_)
        (inUse(audio.get()) ? kept : released).push_back(std::move(audio));
    retained_cached_audio_ = std::move(kept);
    if (released.empty())
        return;
    std::lock_guard lock(loader_mutex_);
    std::erase_if(loader_cached_audio_, [&released](const auto& audio) {
        return std::ranges::find(released, audio) != released.end();
    });
}

void FrozenTrackManager::retainCachedAudio(std::shared_ptr<CachedAudio> audio) {
    retained_cached_audio_.push_back(audio);
    {
        std::lock_guard lock(loader_mutex_);
        loader_cached_audio_.push_back(std::move(audio));
        if (!loader_thread_.joinable())
            loader_thread_ = std::thread([this] { runCachedAudioLoader(); });
    }
    loader_wake_.notify_all();
}

void FrozenTrackManager::runCachedAudioLoader() {
    std::vector<std::shared_ptr<CachedAudio>> cachedAudio;
    std::unique_lock lock(loader_mutex_);
    while (!loader_stopping_) {
        cachedAudio = loader_cached_audio_;
        lock.unlock();
        bool loaded = false;
        for (const auto& audio : cachedAudio)
            loaded = audio->loadAhead() || loaded;
        // A released cache closes its file here, outside the lock.
        cachedAudio.clear();
        lock.lock();
        // Playback position is polled; the audio thread never signals.
        if (!loaded)
            loader_wake_.wait_for(lock, kLoaderPollInterval, [this] { return loader_stopping_; });
    }
}

std::filesystem::path FrozenTrackManager::cachedAudioDirectory() {
    const auto& cacheDirectory = uapmd_plugin_hosting::applicationCacheDirectory();
    if (!cacheDirectory.empty())
        return cacheDirectory / "frozen-tracks";
    const auto& dataDirectory = uapmd_plugin_hosting::applicationDataDirectory();
    if (!dataDirectory.empty())
        return dataDirectory / "frozen-tracks";
    std::error_code ec;
    auto directory = std::filesystem::temp_directory_path(ec);
    if (ec || directory.empty())
        directory = ".";
    return directory / "uapmd-frozen-tracks";
}

void FrozenTrackManager::clearAllPlaybackCaches() {
    {
        std::lock_guard lock(mutex_);
        for (auto& [referenceId, state] :
             playback_states_by_track_reference_) {
            state->cached_audio.store(nullptr, std::memory_order_release);
            const bool enabled =
                policies_by_track_reference_.contains(referenceId);
            state->policy.store(
                enabled ? FreezePolicy::On : FreezePolicy::Off,
                std::memory_order_release);
            state->runtime_state.store(
                enabled ? RuntimeState::Rendering : RuntimeState::Live,
                std::memory_order_release);
        }
    }
    publishPlaybackSnapshot();
}

} // namespace uapmd
