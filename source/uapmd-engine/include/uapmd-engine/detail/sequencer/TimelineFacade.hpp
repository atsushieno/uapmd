#pragma once
#include <algorithm>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <uapmd-midi-service/uapmd-midi-service.hpp>
#include <remidy/remidy.hpp>
#include <uapmd-data/uapmd-data.hpp>
#include "SequenceProcessContext.hpp"
#include "ProjectCommands.hpp"
#include "LatencyCompensationTypes.hpp"

namespace uapmd {

class SequencerEngine;

// Facade for timeline clip management and project loading.
// Owned by SequencerEngineImpl; accessed via SequencerEngine::timeline().
class TimelineFacade {
protected:
    TimelineFacade() = default;

public:
    virtual ~TimelineFacade() = default;

    // Global timeline state (tempo, time signature, playhead); the loop is loopRegion() below.
    virtual TimelineState& state() = 0;

    // Playback returns from endSamples to startSamples while enabled; a region with end <= start is never enabled.
    struct LoopRegion {
        bool enabled{false};
        int64_t startSamples{0};
        int64_t endSamples{0};
    };
    // Model thread. Not part of the project: a load clears it.
    virtual void loopRegion(const LoopRegion& region) = 0;
    virtual LoopRegion loopRegion() const = 0;
    // Audio thread: where a transport position plays from once the loop is applied.
    virtual int64_t wrapToLoopRT(int64_t transportSamples) const = 0;

    // One TimelineTrack* per SequencerTrack, at the same index
    virtual std::vector<TimelineTrack*> tracks() = 0;
    virtual TimelineTrack* masterTimelineTrack() = 0;
    virtual int32_t trackIndexForReferenceId(std::string_view trackId) const = 0;

    // Clip management
    struct ClipAddResult {
        int32_t clipId{-1};
        int32_t sourceNodeId{-1};
        bool success{false};
        std::string error;
    };

    virtual ClipAddResult addAudioClipToTrack(
        int32_t trackIndex,
        const TimelinePosition& position,
        std::unique_ptr<AudioFileReader> reader,
        const std::string& filepath = "",
        ProjectMutationOrigin origin = ProjectMutationOrigin::User) = 0;

    virtual ClipAddResult addMidiClipToTrack(
        int32_t trackIndex,
        const TimelinePosition& position,
        const std::string& filepath,
        bool nrpnToParameterMapping = false,
        ProjectMutationOrigin origin = ProjectMutationOrigin::User) = 0;

    virtual ClipAddResult addMidiClipToTrack(
        int32_t trackIndex,
        const TimelinePosition& position,
        std::vector<uapmd_ump_t> umpEvents,
        std::vector<uint64_t> umpTickTimestamps,
        uint32_t tickResolution,
        double clipTempo,
        std::vector<MidiTempoChange> tempoChanges,
        std::vector<MidiTimeSignatureChange> timeSignatureChanges,
        const std::string& clipName = "",
        bool nrpnToParameterMapping = false,
        bool needsFileSave = false,
        ProjectMutationOrigin origin = ProjectMutationOrigin::User) = 0;

    virtual ClipAddResult addMasterMidiClip(
        const TimelinePosition& position,
        std::vector<uapmd_ump_t> umpEvents,
        std::vector<uint64_t> umpTickTimestamps,
        uint32_t tickResolution,
        double clipTempo,
        std::vector<MidiTempoChange> tempoChanges,
        std::vector<MidiTimeSignatureChange> timeSignatureChanges,
        const std::string& clipName = "",
        bool needsFileSave = false,
        const std::string& filepath = "",
        ProjectMutationOrigin origin = ProjectMutationOrigin::User) = 0;

    virtual bool removeClipFromTrack(
        int32_t trackIndex,
        int32_t clipId,
        ProjectMutationOrigin origin = ProjectMutationOrigin::User) = 0;
    // Removes every clip on the track. Returns true when at least one was removed.
    virtual bool clearClipsFromTrack(
        int32_t trackIndex,
        ProjectMutationOrigin origin = ProjectMutationOrigin::User) = 0;
    virtual bool notifyClipChanged(int32_t trackIndex, int32_t clipId, std::string type = "clip-changed") = 0;

    // Clip mutations.
    //
    // These are the only supported way to change a clip: each applies the
    // change and emits the matching document event as one step, so that an
    // observer can never miss a mutation. Callers must not reach into
    // TimelineTrack::clipManager() to mutate a clip directly -- doing so
    // leaves observers, and eventually the undo stack, out of sync.
    // Read-only access through clipManager() remains fine.
    //
    // Each returns false when the track or clip does not exist, or when the
    // underlying change was rejected.

    virtual bool clipEnabled(int32_t trackIndex, int32_t clipId) const = 0;

    // Rebuilds an audio clip's source from its file with the given markers and
    // warp points, resolving warp references against the whole project.
    //
    // A non-empty `filepath` switches the clip to that file and adopts its
    // length; otherwise the clip keeps its length, because a warp rebuild
    // changes what plays rather than how long the clip is.
    //
    // `masterTrackMarkers` is supplied from the engine-owned master-track
    // project state because markers and warps may reference it.
    virtual bool replaceAudioClipContent(
        int32_t trackIndex,
        int32_t clipId,
        const std::string& filepath,
        std::vector<ClipMarker> markers,
        std::vector<AudioWarpPoint> audioWarps,
        const std::vector<ClipMarker>& masterTrackMarkers,
        ProjectMutationOrigin origin = ProjectMutationOrigin::User) = 0;

    // Replaces a MIDI clip's authored content, resizing the clip to match the
    // new content's length. Emits one document event for the whole change.
    virtual bool replaceMidiClipContent(
        int32_t trackIndex,
        int32_t clipId,
        std::vector<uapmd_ump_t> umpEvents,
        std::vector<uint64_t> umpTickTimestamps,
        ProjectMutationOrigin origin = ProjectMutationOrigin::User,
        const MidiClipContentSnapshot* content = nullptr) = 0;

    // Reimport including tempo/signature metadata. Incoming ticks are normalized
    // to the existing clip resolution; its document identity is retained.
    virtual bool replaceMidiClipData(
        int32_t trackIndex, int32_t clipId, MidiClipReader::ClipInfo content,
        ProjectMutationOrigin origin = ProjectMutationOrigin::User) = 0;

    // Captures a clip without modifying it; returns nullopt on failure.
    // Must be called outside a document transaction.
    virtual std::optional<ProjectClipFragment> captureClipFragment(
        int32_t trackIndex,
        int32_t clipId) const = 0;

    // Recreates a captured clip. Restore preserves identifiers; Mint creates fresh ones.
    virtual ClipAddResult attachClipFragment(
        int32_t trackIndex,
        const ProjectClipFragment& fragment,
        ProjectObjectIdPolicy idPolicy) = 0;

    // Pastes a clip with fresh identifiers as an undoable edit.
    // Must be called outside a document transaction.
    virtual ClipAddResult pasteClipFragment(
        int32_t trackIndex,
        const ProjectClipFragment& fragment) = 0;

    using TrackFragmentCallback =
        std::function<void(std::optional<ProjectTrackFragment> fragment, std::string error)>;
    // Captures a track without modifying it. Call outside a document transaction.
    // Calls back once, potentially on another thread, with the fragment or an error.
    virtual void captureTrackFragment(int32_t trackIndex, TrackFragmentCallback callback) = 0;

    using TrackAttachCallback = std::function<void(int32_t trackIndex, std::string error)>;
    // Creates a track from a captured one. Calls back once, potentially on another
    // thread, with the new track index or -1 and an error on failure.
    virtual void attachTrackFragment(
        const ProjectTrackFragment& fragment,
        ProjectTrackAttachOptions options,
        TrackAttachCallback callback) = 0;

    // Adds an empty track; reports its index or -1 and an error via the callback.
    virtual void addEmptyTrack(
        ProjectMutationOrigin origin,
        TrackAttachCallback callback) = 0;
    // Records an already-published, fully constructed track as one addition.
    // If capture or history registration fails, the track is removed again.
    virtual void recordTrackAddition(
        int32_t trackIndex,
        ProjectMutationOrigin origin,
        TrackAttachCallback callback) = 0;
    virtual void removeTrack(
        int32_t trackIndex,
        ProjectMutationOrigin origin,
        TrackAttachCallback callback) = 0;

    // Persistent mixer properties. These address tracks by their stable
    // document identity during replay, so inserting or removing another track
    // does not redirect an undo operation to the wrong track.

    // Project-wide markers, owned by the engine alongside the master track.
    // Callers are responsible for validating marker identity and reference
    // cycles before submitting; this records the change and applies it.

    // Changes a parameter in a per-note controller context.  Per-note edits
    // use the same persistent plug-in identity and gesture history as global
    // parameter edits, so changing the selected key/channel/group does not
    // silently bypass undo.
    virtual void setPluginState(
        int32_t instanceId,
        std::vector<uint8_t> state,
        ProjectMutationOrigin origin,
        ProjectUndoCompletion completion) = 0;
    // Loads a plug-in preset and records the resulting opaque state as one
    // asynchronous history operation.
    virtual void loadPluginPreset(
        int32_t instanceId,
        int32_t presetIndex,
        ProjectMutationOrigin origin,
        ProjectUndoCompletion completion) = 0;
    // Records a plug-in that has already been instantiated, capturing its
    // opaque project state before publishing the history entry.
    virtual void recordPluginInstanceAddition(
        int32_t instanceId,
        ProjectMutationOrigin origin,
        ProjectUndoCompletion completion) = 0;
    // Captures state, removes the instance, and records the removal as one
    // asynchronous history operation.
    virtual void removePluginInstance(
        int32_t instanceId,
        ProjectMutationOrigin origin,
        ProjectUndoCompletion completion) = 0;
    virtual bool hasPendingPluginMutations() const = 0;
    virtual bool hasActiveProjectIO() const = 0;

    virtual bool appendMidiEventsToClip(int32_t trackIndex, int32_t clipId,
        std::vector<uapmd_ump_t> words, std::vector<uint64_t> ticks) = 0;

    // Project loading (synchronous; blocks until all plugin instantiations complete)
    struct ProjectResult {
        bool success{false};
        std::string error;
    };
    // Maps an audio source to its path in recovery storage. The caller must
    // make every returned file durable before publishing the saved project.
    using ProjectAudioSavePath = std::function<std::filesystem::path(
        const std::filesystem::path&, std::string& error)>;
    struct ProjectSaveOptions {
        std::vector<int32_t> excludedTrackIndexes;
        // Internal snapshots (for example track-freeze renders) must not look like
        // a user project save to document observers.
        bool emitDocumentEvent{true};
        // A document provider may stage the project before committing it to its
        // final storage. Such callers mark the captured history node only after
        // the provider confirms the final write.
        bool markHistorySaved{true};
        // Recovery snapshots must survive removal of temporary/imported media.
        bool copy_media_files{false};
        bool preserve_empty_tracks{false};
        ProjectAudioSavePath recovery_audio_path;
    };
    using ProjectSaveCallback = std::function<void(ProjectResult)>;
    using ProjectLoadCallback = std::function<void(ProjectResult)>;

    virtual void saveProject(
        const std::filesystem::path& file,
        ProjectSaveOptions options,
        ProjectSaveCallback callback) = 0;
    virtual void loadProject(const std::filesystem::path& file, ProjectLoadCallback callback) = 0;
    // Discards the current document and starts an empty one: no tracks, a
    // fresh master track, no undo history, and nothing dirty. Observers see
    // the same ProjectClosing/ProjectLoaded pair a load emits, so state owned
    // outside the timeline is dropped the same way. Whether unsaved changes
    // may be discarded is the caller's decision, not this one.
    virtual void newProject(ProjectLoadCallback callback) = 0;
    virtual AudioGraphProviderRegistry& audioGraphProviderRegistry() = 0;
    virtual const AudioGraphProviderRegistry& audioGraphProviderRegistry() const = 0;
    // Groups the document events produced by everything between the two calls
    // into a single batch, delivered when the outermost transaction ends.
    // Prefer the scoped form below. Calls nest.
    //
    // Use this whenever one user-visible action performs several mutations:
    // without it each mutation is delivered separately and observers can see
    // the action half-applied.
    virtual void beginDocumentTransaction() = 0;
    virtual void endDocumentTransaction() = 0;

    virtual ProjectDocument& document() = 0;
    virtual const ProjectDocument& document() const = 0;

    virtual ProjectDocumentEventSource& projectDocumentEvents() = 0;
    virtual ProjectDocumentView& projectDocumentView() = 0;
    // Translation between persistent document identities and runtime indexes.
    // Anything that records a change for later replay must address its target
    // through here rather than by index.
    virtual ProjectAddressBook& addresses() = 0;
    // The undoable edits this project supports, and the history they record
    // into. Everything that changes the document goes through here.
    virtual ProjectCommands& commands() = 0;
    virtual AudioSourceRepository& audioSourceRepository() = 0;
    virtual void setAudioSourceRepository(std::shared_ptr<AudioSourceRepository> repository) = 0;
    virtual bool materializeProjectGraph(
        UapmdProjectTrackData* projectTrack,
        SequencerTrack* sequencerTrack,
        size_t eventBufferSizeInBytes) = 0;
    virtual bool saveProjectGraph(
        UapmdProjectTrackData* projectTrack,
        SequencerTrack* sequencerTrack,
        const std::filesystem::path& projectDir,
        const std::filesystem::path& graphDir,
        const std::string& scopeLabel,
        std::string& error) = 0;
    // The timeline does not own registered extensions. Callers must unregister an
    // extension before destroying it.
    virtual void addProjectSerializationExtension(ProjectSerializationExtension& extension) = 0;
    virtual void removeProjectSerializationExtension(ProjectSerializationExtension& extension) = 0;
    virtual bool saveProjectDataExtensions(
        UapmdProjectData& project,
        std::string& error) = 0;
    virtual bool loadProjectDataExtensions(
        UapmdProjectData& project,
        std::string& error) = 0;
    virtual bool saveProjectExtensionData(
        const std::filesystem::path& projectFile,
        const std::filesystem::path& projectDir,
        std::string& error) = 0;
    virtual bool loadProjectExtensionData(
        const std::filesystem::path& projectFile,
        const std::filesystem::path& projectDir,
        std::string& error) = 0;

    // Tempo map and time-signature metadata extracted from master track MIDI clips
    using MasterTrackSnapshot = ProjectMasterTrackSnapshot;

    virtual MasterTrackSnapshot buildMasterTrackSnapshot() = 0;

    // The project's seconds<->beats curve, owned by the master track. Model thread only: the
    // audio thread reads the tempo/time-signature points above instead, and never converts.
    virtual const uapmd::TempoMap& masterTempoMap() const = 0;

    struct ContentBounds {
        bool hasContent{false};
        int64_t firstSample{0};
        int64_t lastSample{0};
        double firstSeconds{0.0};
        double lastSeconds{0.0};

        double durationSeconds() const {
            return hasContent ? std::max(0.0, lastSeconds - firstSeconds) : 0.0;
        }
    };

    virtual ContentBounds calculateContentBounds() const = 0;
    virtual ContentBounds calculateTrackContentBounds(int32_t trackIndex) const = 0;

    // Preview note data for a MIDI clip. Returns empty optional if track/clip not found or not MIDI.
    struct MidiNotePreview {
        double startSeconds{0.0};
        double durationSeconds{0.0};
        float  velocity{0.0f};   // 0.0–1.0
        uint8_t note{0};
    };
    virtual std::optional<std::vector<MidiNotePreview>> getMidiClipNotes(int32_t trackIndex, int32_t clipId) const = 0;

    // Fired on the calling thread after every clip add/remove and after loadProject() completes.
    // Pass nullptr to clear.
    virtual void setTimelineChangedCallback(std::function<void()> callback) = 0;

    virtual uint32_t maxTrackLatencyInSamples() = 0;
    virtual uint32_t trackRenderOffsetInSamples(int32_t trackIndex) = 0;
    virtual uint32_t masterTrackRenderOffsetInSamples() = 0;
    virtual bool trackHasLiveInput(int32_t trackIndex) = 0;

    // Audio preprocess callback — feeds clip source nodes into track input buffers.
    // Called by SequencerEngineImpl via the registered AudioPreprocessCallback.
    // Writes into targetSequence.tracks[i], typically pump ring-buffer slots.
    // An explicit offline transport feeds raw track inputs without changing the
    // public transport or applying realtime track/master latency offsets.
    virtual void processTracksAudio(AudioProcessContext& process, SequenceProcessContext& targetSequence,
                                    const TimelineState* offlineTransport = nullptr) = 0;

    // Lifecycle hooks called by SequencerEngineImpl when tracks are added/removed
    virtual void onTrackAdded(uint32_t outputChannels,
                              double sampleRate,
                              uint32_t bufferSizeInFrames,
                              int32_t insertionIndex) = 0;
    virtual void onTrackRemoved(size_t trackIndex) = 0;
    virtual void onTrackGraphChanged(int32_t trackIndex) = 0;

    // `historyFactory` chooses which history the project records into; an
    // empty one means the default. See uapmd-data's ProjectHistory.
    static std::unique_ptr<TimelineFacade> create(
        SequencerEngine& engine,
        ProjectHistoryFactory historyFactory = {});
};

// Scoped form of TimelineFacade::beginDocumentTransaction(). Declare one for
// the whole of a multi-step edit so that observers see it applied at once.
class ScopedDocumentTransaction {
    TimelineFacade* facade_;

public:
    explicit ScopedDocumentTransaction(TimelineFacade& facade)
        : facade_(&facade) {
        facade_->beginDocumentTransaction();
    }

    ~ScopedDocumentTransaction() {
        facade_->endDocumentTransaction();
    }

    ScopedDocumentTransaction(const ScopedDocumentTransaction&) = delete;
    ScopedDocumentTransaction& operator=(const ScopedDocumentTransaction&) = delete;
};

} // namespace uapmd
