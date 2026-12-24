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

#include "ProjectSerializationExtension.hpp"
#include "UapmdProjectFile.hpp"
#include "../timeline/TimelineTrack.hpp"

namespace uapmd {

    // Maps an audio source to its path in recovery storage. The caller must
    // make every returned file durable before publishing the saved project.
    using ProjectAudioSavePath = std::function<std::filesystem::path(
        const std::filesystem::path&, std::string& error)>;

}

namespace uapmd::sequencer_detail {

    std::filesystem::path extensionDataRoot(
        const std::filesystem::path& projectDir, std::string_view extensionId);

    inline constexpr std::string_view kOutputPannerExtensionId = "output-panners";

    bool saveOutputPanners(UapmdProjectData& project, ProjectSerializationWriteContext& context, std::string& error);
    bool loadOutputPanners(UapmdProjectData& project, ProjectSerializationReadContext& context, std::string& error);

    std::filesystem::path makeRelativePath(
        const std::filesystem::path& baseDir,
        const std::filesystem::path& target);

    std::filesystem::path makeAbsolutePath(
        const std::filesystem::path& baseDir,
        const std::filesystem::path& target);

    std::vector<ClipData> sortedTrackClips(TimelineTrack& timelineTrack);

    std::string writePluginStateBlob(
        const std::filesystem::path& projectDir,
        const std::filesystem::path& pluginStateDir,
        const std::string& scopeLabel,
        size_t pluginOrder,
        int32_t instanceId,
        const std::vector<uint8_t>& stateData,
        std::string& error);

    // Returns the path to record in the project, or an empty one with `error` set.
    std::filesystem::path writeProjectGraphFile(
        const std::filesystem::path& projectDir,
        const std::filesystem::path& graphDir,
        const std::string& scopeLabel,
        const std::vector<uint8_t>& graphBytes,
        std::string& error);

    bool serializeProjectClip(
        TimelineTrack& timelineTrack,
        const ClipData& clip,
        UapmdProjectTrackData& projectTrack,
        std::unordered_map<std::string, UapmdProjectClipData*>& serializedClipLookup,
        const std::filesystem::path& clipDir,
        const std::filesystem::path& projectDir,
        const std::string& midiExportNamePrefix,
        const std::string& audioCopyNamePrefix,
        const std::string& clipContextLabel,
        bool includeTimelineMeta,
        size_t& midiExportCounter,
        const ProjectAudioSavePath& recoveryAudioPath,
        std::string& error);

    class FilesystemProjectSerializationWriteContext final : public ProjectSerializationWriteContext {
        std::filesystem::path project_file_;
        std::filesystem::path project_dir_;

    public:
        FilesystemProjectSerializationWriteContext(std::filesystem::path projectFile, std::filesystem::path projectDir);

        std::filesystem::path projectFile() const override;
        std::filesystem::path projectDirectory() const override;

        bool writeExtensionFile(
            std::string_view extensionId,
            const std::filesystem::path& relativePath,
            const std::vector<uint8_t>& data,
            std::string& error) override;
    };

    class FilesystemProjectSerializationReadContext final : public ProjectSerializationReadContext {
        std::filesystem::path project_file_;
        std::filesystem::path project_dir_;

    public:
        FilesystemProjectSerializationReadContext(std::filesystem::path projectFile, std::filesystem::path projectDir);

        std::filesystem::path projectFile() const override;
        std::filesystem::path projectDirectory() const override;

        std::optional<std::vector<uint8_t>> readExtensionFile(
            std::string_view extensionId,
            const std::filesystem::path& relativePath,
            std::string& error) override;
    };

    // Lists the live tracks, the master track last.
    using TimelineTrackSource = std::function<std::vector<TimelineTrack*>()>;

    // Kept outside the MIDI/container document, using the package's extension API.
    class TrackPropertiesSerialization final : public ProjectSerializationExtension {
        TimelineTrackSource tracks_;
        std::unordered_set<std::string> saved_tracks_;

    public:
        explicit TrackPropertiesSerialization(TimelineTrackSource tracks) : tracks_(std::move(tracks)) {}

        std::string_view extensionId() const override { return "track-properties"; }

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

} // namespace uapmd::sequencer_detail
