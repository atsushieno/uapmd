#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AudioGraphProvider.hpp"
#include "MidiClipReader.hpp"
#include "ProjectSerializationExtension.hpp"
#include "UapmdProjectFile.hpp"
#include "../audio/AudioFileReader.hpp"
#include "../command/ProjectUndo.hpp"
#include "../timeline/TimelineTrack.hpp"

namespace uapmd {

    // Maps an audio source to its path in recovery storage. The caller must
    // make every returned file durable before publishing the saved project.
    using ProjectAudioSavePath = std::function<std::filesystem::path(
        const std::filesystem::path&, std::string& error)>;

}

namespace uapmd::sequencer_detail {

    // Throws on malformed UTF-8 and unterminated strings, which choc's JSON parser reads past instead of reporting.
    void checkJsonText(std::string_view text);

    // Lists the live tracks, the master track last.
    using TimelineTrackSource = std::function<std::vector<TimelineTrack*>()>;

    // Kept outside the MIDI/container document, using the package's extension API.
    class TrackPropertiesSerialization final : public ProjectSerializationExtension {
        TimelineTrackSource tracks_;
        std::unordered_set<std::string> saved_tracks_;

    public:
        static constexpr std::string_view kExtensionId{"track-properties"};

        explicit TrackPropertiesSerialization(TimelineTrackSource tracks) : tracks_(std::move(tracks)) {}

        std::string_view extensionId() const override { return kExtensionId; }

        bool saveProjectData(UapmdProjectData& project, std::string& error) override;
        bool saveProjectExtensionData(ProjectSerializationWriteContext& context, std::string& error) override;
        bool loadProjectExtensionData(ProjectSerializationReadContext& context, std::string& error) override;
    };

    class ClipEnablementSerialization final : public ProjectSerializationExtension {
    public:
        using ClipChangedCallback = std::function<void(TimelineTrack& track, int32_t clipId)>;

    private:
        TimelineTrackSource tracks_;
        ClipChangedCallback clip_changed_;

    public:
        ClipEnablementSerialization(TimelineTrackSource tracks, ClipChangedCallback clipChanged)
            : tracks_(std::move(tracks))
            , clip_changed_(std::move(clipChanged)) {
        }

        std::string_view extensionId() const override { return "clip-enablement"; }

        bool saveProjectExtensionData(ProjectSerializationWriteContext& context, std::string& error) override;
        bool loadProjectExtensionData(ProjectSerializationReadContext& context, std::string& error) override;
    };

    // The registered extensions, plus the data of absent ones that a save must carry over.
    class ProjectExtensionStore {
        mutable std::mutex mutex_{};
        std::vector<ProjectSerializationExtension*> extensions_{};
        // Preserve opaque addin data when its provider is not installed.
        std::map<std::string, std::string> preserved_settings_{};
        std::filesystem::path preserved_root_{};

        bool copyPreservedFiles(const std::filesystem::path& projectDir, std::string& error) const;

    public:
        // Extensions are not owned; unregister one before destroying it.
        void add(ProjectSerializationExtension& extension);
        void remove(ProjectSerializationExtension& extension);
        // Copied under the lock so that an extension may register or unregister another.
        std::vector<ProjectSerializationExtension*> snapshot() const;

        const std::map<std::string, std::string>& preservedSettings() const { return preserved_settings_; }
        void clearPreserved();

        bool saveProjectData(UapmdProjectData& project, std::string& error);
        bool loadProjectData(UapmdProjectData& project, std::string& error);
        bool saveExtensionData(
            const std::filesystem::path& projectFile,
            const std::filesystem::path& projectDir,
            std::string& error);
        bool loadExtensionData(
            const std::filesystem::path& projectFile,
            const std::filesystem::path& projectDir,
            std::string& error);
    };

    bool writeProjectTrackGraph(
        UapmdProjectTrackData& track,
        const AudioGraphProvider* provider,
        UapmdProjectPluginGraphData* data,
        const std::filesystem::path& projectDir,
        const std::filesystem::path& graphDir,
        const std::string& scopeLabel,
        std::string& error);

    // Writes a graph no provider could load back under the type it came with, so
    // that a build which does have the provider still opens the project intact.
    bool writeUnresolvedProjectGraph(
        UapmdProjectTrackData& track,
        const std::string& graphType,
        const std::vector<uint8_t>& payload,
        const std::filesystem::path& projectDir,
        const std::filesystem::path& graphDir,
        const std::string& scopeLabel,
        std::string& error);

    // What a live track contributes to a save, beyond its authored TimelineTrack.
    struct ProjectTrackSaveState {
        // A graph captured before its plug-ins were unloaded, saved in place of the live one.
        struct CapturedGraph {
            struct Plugin {
                int32_t instance_id{-1};
                std::vector<uint8_t> state{};
                std::function<void(const std::string& relativePath)> set_state_file{};
            };
            UapmdProjectPluginGraphData* data{};
            std::vector<Plugin> plugins{};
        };

        double volume{1.0};
        TrackOutputPanners output_panners{};
        bool muted{false};
        bool solo{false};
        uapmd_graph::AudioPluginGraph* graph{};
        std::vector<int32_t> instance_ids{};
        std::string unresolved_graph_type{};
        std::vector<uint8_t> unresolved_graph{};
        std::optional<CapturedGraph> captured_graph{};
    };

    // One project save. Add the tracks on the model thread, then call write():
    // plug-ins report their state asynchronously, and the files follow the last one.
    class ProjectSaveSession final : public std::enable_shared_from_this<ProjectSaveSession> {
    public:
        using PluginStateReceiver = std::function<void(std::vector<uint8_t> state, std::string error)>;
        // Called once, potentially on another thread.
        using Completion = std::function<void(bool success, std::string error)>;

        // The referenced objects must outlive the session.
        struct Configuration {
            std::filesystem::path project_file;
            double sample_rate{0.0};
            bool copy_media_files{false};
            bool preserve_empty_tracks{false};
            ProjectAudioSavePath recovery_audio_path{};
            const AudioGraphProviderRegistry& graph_providers;
            ProjectExtensionStore& extensions;
            std::function<uapmd_plugin_hosting::AudioPluginInstanceAPI*(int32_t instanceId)> resolve_instance;
            // Returns 0xFF for an instance without a UMP group.
            std::function<uint8_t(int32_t instanceId)> resolve_group;
            // Calls the receiver once, potentially on another thread.
            std::function<void(
                uapmd_plugin_hosting::AudioPluginInstanceAPI& instance,
                PluginStateReceiver receiver)> request_plugin_state;
            // Model thread only; empty when no state is known.
            std::function<std::vector<uint8_t>(int32_t instanceId)> last_known_plugin_state;
            ProjectModelThreadDispatcher dispatch_to_model_thread;
            // Model thread only. When set, the save fails once this returns false.
            std::function<bool()> still_current{};
        };

    private:
        struct PendingPluginState {
            int32_t instance_id{-1};
            size_t plugin_order{0};
            uapmd_plugin_hosting::AudioPluginInstanceAPI* instance{};
            std::string display_name;
            std::function<void(const std::string& relativePath)> set_state_file{};
            std::string scope_label;
        };

        struct PendingGraph {
            UapmdProjectTrackData* track{};
            std::string scope_label;
            // Empty unless the track holds a graph no provider could load.
            std::vector<uint8_t> unresolved_graph{};
        };

        Configuration configuration_;
        std::filesystem::path project_dir_{};
        std::filesystem::path clip_dir_{};
        std::filesystem::path plugin_state_dir_{};
        std::filesystem::path graph_dir_{};
        std::unique_ptr<UapmdProjectData> project_{};
        // Keyed by reference id, to link anchors once every clip is in the document.
        std::unordered_map<std::string, UapmdProjectClipData*> clip_lookup_{};
        std::vector<ClipData> saved_clips_{};
        size_t midi_export_counter_{0};
        std::vector<PendingPluginState> pending_states_{};
        std::vector<PendingGraph> pending_graphs_{};
        size_t next_pending_state_{0};
        std::string warning_{};

        void queueGraph(
            const ProjectTrackSaveState& state,
            UapmdProjectTrackData& projectTrack,
            const std::string& scopeLabel);
        void linkClipAnchors();
        void captureNextPluginState(Completion completion);
        void storePluginState(std::vector<uint8_t> state, std::string error, Completion completion);
        bool writeFiles(std::string& error);

    public:
        explicit ProjectSaveSession(Configuration configuration) : configuration_(std::move(configuration)) {}

        // Creates the project directory and an empty document.
        bool begin(std::string& error);
        // `state` is null when the track has no live counterpart. Empty tracks may be left out.
        bool addTrack(
            int32_t trackIndex,
            TimelineTrack& track,
            const ProjectTrackSaveState* state,
            std::string& error);
        bool setMasterTrack(
            TimelineTrack* track,
            const ProjectTrackSaveState* state,
            std::vector<ClipMarker> markers,
            std::string& error);
        void write(Completion completion);

        // One line for each plug-in saved without its current state. Complete once write() is.
        const std::string& warning() const { return warning_; }
    };

    struct ProjectPluginLoad {
        UapmdProjectPluginNodeData node{};
        // Absolute; empty when no state was saved.
        std::filesystem::path state_file{};
    };

    struct ProjectTrackGraphPlan {
        std::vector<ProjectPluginLoad> plugins{};
        // Set when no provider could load the graph; the track must carry it to the next save.
        std::string unresolved_graph_type{};
        std::vector<uint8_t> unresolved_graph{};
        std::vector<std::string> warnings{};
    };

    std::optional<std::vector<uint8_t>> readPluginStateFile(const std::filesystem::path& file);

    // A project read from disk, and the live clip each of its saved clips became.
    class ProjectLoadSession {
        struct LoadedClip {
            TimelineTrack* track{nullptr};
            int32_t clip_id{-1};
            std::string reference_id;
        };

        std::filesystem::path project_file_{};
        std::filesystem::path project_dir_{};
        std::unique_ptr<UapmdProjectData> project_{};
        bool has_master_track_clips_{false};
        std::unordered_map<UapmdProjectTrackData*, ProjectTrackGraphPlan> graph_plans_{};
        std::unordered_map<UapmdProjectClipData*, LoadedClip> loaded_clips_{};

        // Loads the track's graph with whichever provider can, and lists its plug-ins.
        bool planTrackGraph(
            UapmdProjectTrackData& track,
            const AudioGraphProviderRegistry& providers,
            std::string& error);

    public:
        // Reads the project, its graph files and track sidecars, touching nothing live. Fails when any is damaged.
        bool read(
            const std::filesystem::path& projectFile,
            const AudioGraphProviderRegistry& providers,
            std::string& error);

        const std::filesystem::path& projectFile() const { return project_file_; }
        const std::filesystem::path& projectDirectory() const { return project_dir_; }
        UapmdProjectData& project() { return *project_; }
        // When false, tempo and time signatures come from the tracks' MIDI clips.
        bool hasMasterTrackClips() const { return has_master_track_clips_; }

        // Empty for a track without a graph.
        ProjectTrackGraphPlan takeGraphPlan(UapmdProjectTrackData& track);

        // Absolute; empty when the clip has no file.
        std::filesystem::path clipFile(UapmdProjectClipData& clip) const;
        std::unique_ptr<AudioFileReader> openAudioClip(
            UapmdProjectClipData& clip,
            uint32_t channelCount,
            double sampleRate,
            std::string& error) const;
        MidiClipReader::ClipInfo readMidiClip(UapmdProjectClipData& clip) const;

        // Records what a saved clip was loaded as, which the calls below rely on.
        void clipLoaded(UapmdProjectClipData& clip, TimelineTrack& track, int32_t clipId);
        // Restores what creating a MIDI clip does not take. `name` is the one stored in its file.
        void restoreMidiClipMetadata(UapmdProjectClipData& clip, const std::optional<std::string>& name);
        void restoreClipExtent(UapmdProjectClipData& clip);
        // Empty when the clip was not loaded.
        std::string loadedReferenceId(UapmdProjectClipData& clip) const;
        // Anchors may reference any clip, so call this after the last one is loaded.
        void linkClipAnchors(double sampleRate);
    };

} // namespace uapmd::sequencer_detail
