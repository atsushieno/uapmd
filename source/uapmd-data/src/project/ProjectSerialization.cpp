#include "uapmd-data/uapmd-data.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>

#include <choc/text/choc_JSON.h>
#include <umppi/umppi.hpp>

namespace uapmd::sequencer_detail {

    namespace {
        constexpr auto kOutputPannerFile = "tracks.json";
        constexpr uint8_t kTempoGroup = 0;
        constexpr uint8_t kTempoChannel = 0;

        struct ScheduledUmp {
            uint64_t tick{0};
            int priority{0};
            umppi::Ump message{};
        };

        struct GatheredClipEvents {
            std::vector<ScheduledUmp> events;
            uint64_t endTick{0};
        };

        bool isSafeRelativeExtensionPath(const std::filesystem::path& path) {
            if (path.empty() || path.is_absolute())
                return false;
            for (const auto& part : path)
                if (part == "..")
                    return false;
            return true;
        }

        std::string escapeExtensionPathComponent(std::string_view value) {
            std::string result;
            for (auto ch : value) {
                auto c = static_cast<unsigned char>(ch);
                if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
                    result.push_back(static_cast<char>(c));
                } else {
                    result += std::format("%{:02X}", c);
                }
            }
            if (result.empty())
                return "extension";
            return result;
        }

        std::string urlEscapeFilenameComponent(std::string_view value) {
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string escaped;
            escaped.reserve(value.size() * 3);
            for (unsigned char ch : value) {
                if ((ch >= 'A' && ch <= 'Z') ||
                    (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') ||
                    ch == '-' || ch == '_' || ch == '.' || ch == '~') {
                    escaped.push_back(static_cast<char>(ch));
                    continue;
                }
                escaped.push_back('%');
                escaped.push_back(kHex[(ch >> 4) & 0xF]);
                escaped.push_back(kHex[ch & 0xF]);
            }
            return escaped;
        }

        uint32_t bpmToTenNanoseconds(double bpm) {
            double clampedBpm = std::clamp(bpm, 0.0001, 960.0);
            double value = 6000000000.0 / clampedBpm;
            value = std::clamp(value, 1.0, static_cast<double>(std::numeric_limits<uint32_t>::max()));
            return static_cast<uint32_t>(value);
        }

        GatheredClipEvents gatherMidiClipEvents(const MidiClipSourceNode& node, bool includeTimelineMeta) {
            GatheredClipEvents result;
            const auto& eventWords = node.umpEvents();
            const auto& eventTicks = node.eventTimestampsTicks();
            const auto& tempoChanges = node.tempoChanges();
            const auto& timeSigChanges = node.timeSignatureChanges();

            auto priorityFor = [](const umppi::Ump& message) {
                // umppi's tempo/time-signature predicates ignore the status bank.
                if (((message.int1 >> 8) & 0xFFu) != umppi::FlexDataStatusBank::SETUP_AND_PERFORMANCE)
                    return 2;
                if (message.isTempo())
                    return 0;
                if (message.isTimeSignature())
                    return 1;
                return 2;
            };

            std::unordered_set<uint64_t> tempoTicks;
            std::unordered_set<uint64_t> timeSigTicks;

            size_t wordIndex = 0;
            auto readNextUmp = [&](umppi::Ump& message, uint64_t& eventTick) -> bool {
                if (wordIndex >= eventWords.size())
                    return false;
                const uint32_t word = eventWords[wordIndex];
                const auto messageType = static_cast<uint8_t>((word >> 28) & 0xF);
                const int wordCount = umppi::umpSizeInInts(messageType);
                if (wordCount <= 0)
                    return false;
                if (wordIndex + static_cast<size_t>(wordCount) > eventWords.size())
                    return false;

                switch (wordCount) {
                    case 1:
                        message = umppi::Ump(word);
                        break;
                    case 2:
                        message = umppi::Ump(word, eventWords[wordIndex + 1]);
                        break;
                    case 4:
                        message = umppi::Ump(
                            word,
                            eventWords[wordIndex + 1],
                            eventWords[wordIndex + 2],
                            eventWords[wordIndex + 3]);
                        break;
                    default:
                        return false;
                }

                eventTick = (!eventTicks.empty() && wordIndex < eventTicks.size())
                    ? eventTicks[wordIndex]
                    : 0;
                wordIndex += static_cast<size_t>(wordCount);
                return true;
            };

            bool reachedEnd = false;
            while (wordIndex < eventWords.size()) {
                umppi::Ump message;
                uint64_t absoluteTick = 0;
                if (!readNextUmp(message, absoluteTick))
                    break;

                if (message.isDeltaClockstamp() || message.isDCTPQ() || message.isStartOfClip())
                    continue;

                if (message.isEndOfClip()) {
                    result.endTick = std::max(result.endTick, absoluteTick);
                    reachedEnd = true;
                    break;
                }

                ScheduledUmp entry;
                entry.tick = absoluteTick;
                entry.priority = priorityFor(message);
                entry.message = message;
                result.events.push_back(entry);
                if (entry.tick > result.endTick)
                    result.endTick = entry.tick;

                if (entry.priority == 0)
                    tempoTicks.insert(entry.tick);
                else if (entry.priority == 1)
                    timeSigTicks.insert(entry.tick);
            }

            if (!reachedEnd && !eventTicks.empty())
                result.endTick = std::max(result.endTick, eventTicks.back());

            if (includeTimelineMeta) {
                for (const auto& tempo : tempoChanges) {
                    if (tempoTicks.contains(tempo.tickPosition))
                        continue;

                    ScheduledUmp entry;
                    entry.tick = tempo.tickPosition;
                    entry.priority = 0;
                    const double bpm = tempo.bpm > 0.0 ? tempo.bpm : 120.0;
                    entry.message = umppi::UmpFactory::tempo(
                        kTempoGroup,
                        kTempoChannel,
                        bpmToTenNanoseconds(bpm));
                    result.events.push_back(entry);
                    tempoTicks.insert(entry.tick);
                    if (entry.tick > result.endTick)
                        result.endTick = entry.tick;
                }

                for (const auto& sig : timeSigChanges) {
                    if (timeSigTicks.contains(sig.tickPosition))
                        continue;

                    ScheduledUmp entry;
                    entry.tick = sig.tickPosition;
                    entry.priority = 1;
                    entry.message = umppi::UmpFactory::timeSignatureDirect(
                        kTempoGroup,
                        kTempoChannel,
                        sig.numerator,
                        encodeMidiTimeSignatureDenominator(sig.denominator),
                        0);
                    result.events.push_back(entry);
                    timeSigTicks.insert(entry.tick);
                    if (entry.tick > result.endTick)
                        result.endTick = entry.tick;
                }
            }

            std::stable_sort(result.events.begin(), result.events.end(), [](const ScheduledUmp& a, const ScheduledUmp& b) {
                if (a.tick != b.tick)
                    return a.tick < b.tick;
                return a.priority < b.priority;
            });

            if (!result.events.empty() && result.events.back().tick > result.endTick)
                result.endTick = result.events.back().tick;

            return result;
        }

        std::vector<umppi::Ump> buildSmf2ClipFromMidiNode(const MidiClipSourceNode& node, bool includeTimelineMeta, const std::string& name) {
            std::vector<umppi::Ump> clip;
            clip.emplace_back(umppi::Ump(umppi::UmpFactory::deltaClockstamp(0)));
            clip.emplace_back(umppi::Ump(umppi::UmpFactory::dctpq(node.tickResolution())));
            clip.emplace_back(umppi::Ump(umppi::UmpFactory::deltaClockstamp(0)));
            clip.push_back(umppi::UmpFactory::startOfClip());

            // Persist the display name in standard MIDI2 metadata. Replace any
            // original name packets so a manual rename survives reloading.
            auto names = umppi::UmpFactory::metadataText(0, umppi::FlexDataAddress::GROUP, 0,
                umppi::MetadataTextStatus::MIDI_CLIP_NAME, name);
            if (names.empty())
                names = umppi::UmpFactory::metadataText(0, umppi::FlexDataAddress::GROUP, 0,
                    umppi::MetadataTextStatus::MIDI_CLIP_NAME, std::vector<uint8_t>{0});
            for (const auto& packet : names) {
                clip.emplace_back(umppi::UmpFactory::deltaClockstamp(0));
                clip.push_back(packet);
            }

            auto gathered = gatherMidiClipEvents(node, includeTimelineMeta);
            uint64_t previousTick = 0;
            for (const auto& entry : gathered.events) {
                const auto& packet = entry.message;
                if (packet.getMessageType() == umppi::MessageType::FLEX_DATA &&
                    ((packet.int1 >> 8) & 255) == umppi::FlexDataStatusBank::METADATA_TEXT &&
                    (packet.int1 & 255) == umppi::MetadataTextStatus::MIDI_CLIP_NAME)
                    continue;
                uint64_t delta = entry.tick >= previousTick ? entry.tick - previousTick : 0;
                clip.emplace_back(umppi::Ump(umppi::UmpFactory::deltaClockstamp(static_cast<uint32_t>(delta))));
                clip.push_back(entry.message);
                previousTick = entry.tick;
            }

            uint64_t tailDelta = gathered.endTick > previousTick ? gathered.endTick - previousTick : 0;
            clip.emplace_back(umppi::Ump(umppi::UmpFactory::deltaClockstamp(static_cast<uint32_t>(tailDelta))));
            clip.push_back(umppi::UmpFactory::endOfClip());

            return clip;
        }
    inline constexpr std::string_view kOutputPannerExtensionId = "output-panners";

    std::filesystem::path extensionDataRoot(
        const std::filesystem::path& projectDir, std::string_view extensionId) {
        return projectDir / "extensions" / escapeExtensionPathComponent(extensionId);
    }

    std::filesystem::path makeRelativePath(
        const std::filesystem::path& baseDir,
        const std::filesystem::path& target) {
        if (baseDir.empty() || target.empty())
            return target;

        std::error_code ec;
        auto rel = std::filesystem::relative(target, baseDir, ec);
        if (ec)
            return target;

        for (const auto& part : rel)
            if (part == "..")
                return target;
        return rel;
    }

    std::filesystem::path makeAbsolutePath(
        const std::filesystem::path& baseDir,
        const std::filesystem::path& target) {
        if (target.empty())
            return target;
        if (target.is_absolute() || baseDir.empty())
            return std::filesystem::absolute(target);
        return std::filesystem::absolute(baseDir / target);
    }

    std::vector<ClipData> sortedTrackClips(TimelineTrack& timelineTrack) {
        auto clips = timelineTrack.clipManager().getAllClips();
        std::sort(clips.begin(), clips.end(), [](const ClipData& a, const ClipData& b) {
            return a.clipId < b.clipId;
        });
        return clips;
    }

    std::string writePluginStateBlob(
        const std::filesystem::path& projectDir,
        const std::filesystem::path& pluginStateDir,
        const std::string& scopeLabel,
        size_t pluginOrder,
        int32_t instanceId,
        const std::vector<uint8_t>& stateData,
        std::string& error) {
        std::error_code createDirEc;
        std::filesystem::create_directories(pluginStateDir, createDirEc);
        if (createDirEc) {
            error = std::format("Failed to create plugin state directory: {} ({})",
                                pluginStateDir.string(),
                                createDirEc.message());
            return {};
        }

        auto filename = std::format("{}_plugin{}_instance{}.state",
                                    scopeLabel,
                                    pluginOrder,
                                    instanceId);
        auto targetPath = pluginStateDir / filename;

        try {
            std::ofstream out(targetPath, std::ios::binary);
            if (!out)
                throw std::runtime_error("Failed to open state file for writing");
            out.write(reinterpret_cast<const char*>(stateData.data()),
                      static_cast<std::streamsize>(stateData.size()));
        } catch (const std::exception& ex) {
            error = std::format("Failed to write plugin state to {}: {}",
                                targetPath.string(),
                                ex.what());
            return {};
        }

        auto recordedPath = targetPath;
        if (!projectDir.empty())
            recordedPath = makeRelativePath(projectDir, recordedPath);
        return recordedPath.generic_string();
    }

    std::filesystem::path writeProjectGraphFile(
        const std::filesystem::path& projectDir,
        const std::filesystem::path& graphDir,
        const std::string& scopeLabel,
        const std::vector<uint8_t>& graphBytes,
        std::string& error) {
        const auto path = graphDir / std::format("{}.graph.json", urlEscapeFilenameComponent(scopeLabel));
        std::error_code createDirEc;
        std::filesystem::create_directories(path.parent_path(), createDirEc);
        if (createDirEc) {
            error = std::format(
                "Failed to create directory for {}: {}",
                path.string(),
                createDirEc.message());
            return {};
        }

        std::ofstream out(path, std::ios::binary);
        if (!out) {
            error = std::format("Failed to open {} for writing", path.string());
            return {};
        }
        out.write(reinterpret_cast<const char*>(graphBytes.data()), static_cast<std::streamsize>(graphBytes.size()));
        if (!out) {
            error = std::format("Failed to write {}", path.string());
            return {};
        }
        return makeRelativePath(projectDir, path);
    }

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
        std::string& error) {
        auto projectClip = UapmdProjectClipData::create();
        projectClip->referenceId(clip.referenceId);
        projectClip->clipType(clip.clipType == ClipType::Midi ? "midi" : "audio");
        projectClip->tickResolution(clip.tickResolution);
        projectClip->nrpnToParameterMapping(clip.nrpnToParameterMapping);
        projectClip->markers(clip.markers);
        projectClip->audioWarps(clip.audioWarps);
        projectClip->durationSamples(clip.durationSamples);
        projectClip->sourceOffsetSamples(clip.sourceOffsetSamples);

        std::filesystem::path clipPath = clip.filepath;
        if (clip.clipType == ClipType::Midi) {
            bool needsExport = clip.needsFileSave || clipPath.empty() || !std::filesystem::exists(clipPath);
            if (needsExport) {
                std::filesystem::create_directories(clipDir);
                auto exportName = std::format("{}{}_{}.midi2",
                                              midiExportNamePrefix,
                                              clip.clipId,
                                              midiExportCounter++);
                auto exportPath = clipDir / exportName;

                auto sourceNode = timelineTrack.getSourceNode(clip.sourceNodeInstanceId);
                auto* midiNode = dynamic_cast<MidiClipSourceNode*>(sourceNode.get());
                if (!midiNode) {
                    error = std::format("{} is missing MIDI data", clipContextLabel);
                    return false;
                }

                std::string writeError;
                auto clipUmps = buildSmf2ClipFromMidiNode(*midiNode, includeTimelineMeta, clip.name);
                if (!Smf2ClipReaderWriter::write(exportPath, clipUmps, &writeError)) {
                    error = std::move(writeError);
                    return false;
                }
                clipPath = exportPath;
            } else {
                clipPath = std::filesystem::absolute(clipPath);
            }
        } else {
            if (recoveryAudioPath && !clipPath.empty()) {
                clipPath = recoveryAudioPath(clipPath, error);
                if (clipPath.empty())
                    return false;
            } else if (clip.needsFileSave) {
                if (!clipPath.empty()) {
                    auto sourcePath = std::filesystem::absolute(clipPath);
                    if (!std::filesystem::exists(sourcePath)) {
                        error = std::format("{} is missing its audio file", clipContextLabel);
                        return false;
                    }

                    std::error_code dirEc;
                    std::filesystem::create_directories(clipDir, dirEc);
                    if (dirEc) {
                        error = std::format("Failed to create clip directory: {}", dirEc.message());
                        return false;
                    }

                    auto originalName = sourcePath.filename().string();
                    if (originalName.empty())
                        originalName = std::format("clip{}_audio.wav", clip.clipId);
                    auto destPath = clipDir / std::format("{}{}", audioCopyNamePrefix, originalName);

                    std::error_code copyEc;
                    std::filesystem::copy_file(sourcePath, destPath, std::filesystem::copy_options::overwrite_existing, copyEc);
                    if (copyEc) {
                        error = std::format("Failed to store audio clip {}: {}", clip.clipId, copyEc.message());
                        return false;
                    }

                    clipPath = destPath;
                }
            } else if (!clipPath.empty()) {
                clipPath = std::filesystem::absolute(clipPath);
            }
        }

        if (!clipPath.empty() && !projectDir.empty()) {
            // Recovery generations share a sibling media directory.
            if (recoveryAudioPath && clip.clipType == ClipType::Audio)
                clipPath = clipPath.lexically_relative(projectDir);
            else
                clipPath = makeRelativePath(projectDir, clipPath);
        }

        projectClip->file(clipPath);
        serializedClipLookup[clip.referenceId] = projectClip.get();
        projectTrack.clips().push_back(std::move(projectClip));
        return true;
    }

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

    FilesystemProjectSerializationWriteContext::FilesystemProjectSerializationWriteContext(
        std::filesystem::path projectFile,
        std::filesystem::path projectDir)
        : project_file_(std::move(projectFile))
        , project_dir_(std::move(projectDir)) {
    }

    std::filesystem::path FilesystemProjectSerializationWriteContext::projectFile() const {
        return project_file_;
    }

    std::filesystem::path FilesystemProjectSerializationWriteContext::projectDirectory() const {
        return project_dir_;
    }

    bool FilesystemProjectSerializationWriteContext::writeExtensionFile(
        std::string_view extensionId,
        const std::filesystem::path& relativePath,
        const std::vector<uint8_t>& data,
        std::string& error) {
        if (!isSafeRelativeExtensionPath(relativePath)) {
            error = "Extension attempted to write an unsafe project-relative path.";
            return false;
        }

        auto root = extensionDataRoot(project_dir_, extensionId);
        auto target = (root / relativePath).lexically_normal();
        std::error_code ec;
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) {
            error = std::format("Failed to create extension data directory {}: {}",
                                target.parent_path().string(),
                                ec.message());
            return false;
        }

        std::ofstream out(target, std::ios::binary);
        if (!out) {
            error = "Failed to open extension data file for writing: " + target.string();
            return false;
        }
        if (!data.empty())
            out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!out) {
            error = "Failed to write extension data file: " + target.string();
            return false;
        }
        return true;
    }

    bool saveOutputPanners(
        UapmdProjectData& project, ProjectSerializationWriteContext& context, std::string& error) {
        auto tracks = project.tracks();
        if (auto* master = project.masterTrack())
            tracks.push_back(master);

        auto entries = choc::value::createObject("Tracks");
        for (const auto* track : tracks) {
            if (track->outputPanners().empty())
                continue;
            auto nodes = choc::value::createEmptyArray();
            for (const auto& [bus, panner] : track->outputPanners()) {
                auto entry = choc::value::createObject("Panner",
                    "bus", static_cast<int64_t>(bus),
                    "node_type", panner.node_type,
                    "parameters", choc::json::parse(panner.parameters_json));
                nodes.addArrayElement(entry);
            }
            entries.addMember(track->referenceId(), nodes);
        }
        if (entries.size() == 0) {
            // Saving over a project where the last panner was reset must clear its sidecar.
            std::error_code ec;
            const bool exists = std::filesystem::exists(
                extensionDataRoot(context.projectDirectory(), kOutputPannerExtensionId) / kOutputPannerFile, ec);
            if (ec) {
                error = ec.message();
                return false;
            }
            if (!exists)
                return true;
        }

        const auto json = choc::json::toString(
            choc::value::createObject("TrackOutputPanners", "version", 1, "tracks", entries), true);
        return context.writeExtensionFile(kOutputPannerExtensionId, kOutputPannerFile,
            std::vector<uint8_t>(json.begin(), json.end()), error);
    }

    bool loadOutputPanners(
        UapmdProjectData& project, ProjectSerializationReadContext& context, std::string& error) {
        std::error_code ec;
        const bool exists = std::filesystem::exists(
            extensionDataRoot(context.projectDirectory(), kOutputPannerExtensionId) / kOutputPannerFile, ec);
        if (ec) {
            error = ec.message();
            return false;
        }
        if (!exists)
            return true;
        const auto bytes = context.readExtensionFile(kOutputPannerExtensionId, kOutputPannerFile, error);
        if (!bytes)
            return false;

        try {
            const std::string text(bytes->begin(), bytes->end());
            checkJsonText(text);
            const auto root = choc::json::parse(text);
            if (!root.isObject()) {
                error = "Expected an output panner sidecar object.";
                return false;
            }
            const auto version = root["version"];
            const auto entries = root["tracks"];
            if (!version.isInt() || version.getInt64() != 1 || !entries.isObject()) {
                error = "Unsupported output panner sidecar format.";
                return false;
            }

            auto tracks = project.tracks();
            if (auto* master = project.masterTrack())
                tracks.push_back(master);
            for (auto* track : tracks) {
                const auto nodes = entries[track->referenceId()];
                TrackOutputPanners panners;
                if (nodes.isArray()) {
                    for (const auto& node : nodes) {
                        if (!node.isObject()) {
                            error = "Expected an output panner node object on " + track->referenceId();
                            return false;
                        }
                        const auto bus = node["bus"];
                        const auto type = node["node_type"];
                        const auto parameters = node["parameters"];
                        const auto index = bus.isInt() ? bus.getInt64() : -1;
                        if (index < 0 || index > std::numeric_limits<uint32_t>::max()
                            || !type.isString() || type.getString().empty() || !parameters.isObject()
                            || !panners.emplace(static_cast<uint32_t>(index), TrackOutputPanner{
                                std::string(type.getString()), choc::json::toString(parameters)
                            }).second) {
                            error = "Invalid output panner node on " + track->referenceId();
                            return false;
                        }
                    }
                } else if (entries.hasObjectMember(track->referenceId())) {
                    error = "Expected an output panner array on " + track->referenceId();
                    return false;
                }
                // A sidecar takes precedence over any legacy balance in the main document.
                track->outputPanners(std::move(panners));
            }
            return true;
        } catch (const std::exception& exception) {
            error = exception.what();
            return false;
        }
    }

    FilesystemProjectSerializationReadContext::FilesystemProjectSerializationReadContext(
        std::filesystem::path projectFile,
        std::filesystem::path projectDir)
        : project_file_(std::move(projectFile))
        , project_dir_(std::move(projectDir)) {
    }

    std::filesystem::path FilesystemProjectSerializationReadContext::projectFile() const {
        return project_file_;
    }

    std::filesystem::path FilesystemProjectSerializationReadContext::projectDirectory() const {
        return project_dir_;
    }

    std::optional<std::vector<uint8_t>> FilesystemProjectSerializationReadContext::readExtensionFile(
        std::string_view extensionId,
        const std::filesystem::path& relativePath,
        std::string& error) {
        if (!isSafeRelativeExtensionPath(relativePath)) {
            error = "Extension attempted to read an unsafe project-relative path.";
            return std::nullopt;
        }

        auto target = (extensionDataRoot(project_dir_, extensionId) / relativePath).lexically_normal();
        std::ifstream in(target, std::ios::binary);
        if (!in) {
            error = "Failed to open extension data file for reading: " + target.string();
            return std::nullopt;
        }

        std::vector<char> bytes{
            std::istreambuf_iterator<char>(in),
            std::istreambuf_iterator<char>()};
        // streambuf iterators reach EOF without setting the istream's eofbit.
        if (in.bad()) {
            error = "Failed to read extension data file: " + target.string();
            return std::nullopt;
        }
        return std::vector<uint8_t>(bytes.begin(), bytes.end());
    }

    } // namespace

    void checkJsonText(std::string_view text) {
        bool inString = false;
        bool escaped = false;
        for (size_t i = 0; i < text.size();) {
            const auto lead = static_cast<uint8_t>(text[i++]);
            const int extraBytes = lead < 0x80 ? 0
                : (lead >> 5) == 0x06 ? 1
                : (lead >> 4) == 0x0E ? 2
                : (lead >> 3) == 0x1E ? 3
                : -1;
            if (extraBytes < 0)
                throw std::runtime_error("Illegal UTF-8 data");
            uint32_t codePoint = lead & (0x3Fu >> extraBytes);
            for (int k = 0; k < extraBytes; ++k) {
                if (i == text.size() || (static_cast<uint8_t>(text[i]) >> 6) != 0x02)
                    throw std::runtime_error("Illegal UTF-8 data");
                codePoint = (codePoint << 6) | (static_cast<uint8_t>(text[i++]) & 0x3Fu);
            }
            if (extraBytes == 3 && codePoint > 0x10FFFF)
                throw std::runtime_error("Illegal UTF-8 data");

            if (escaped)
                escaped = false;
            else if (lead == '"')
                inString = !inString;
            else if (inString && lead == '\\')
                escaped = true;
        }
        if (inString)
            throw std::runtime_error("Unexpected end of file in a string");
    }

    bool writeProjectTrackGraph(
        UapmdProjectTrackData& track,
        const AudioGraphProvider* provider,
        UapmdProjectPluginGraphData* data,
        const std::filesystem::path& projectDir,
        const std::filesystem::path& graphDir,
        const std::string& scopeLabel,
        std::string& error) {
        if (!provider) {
            error = "The track's graph provider is unavailable";
            return false;
        }
        std::vector<uint8_t> graphBytes;
        if (!provider->saveProjectGraph(data, graphBytes)) {
            error = std::format("Failed to serialize the graph of {}", scopeLabel);
            return false;
        }
        const auto recordedPath = writeProjectGraphFile(projectDir, graphDir, scopeLabel, graphBytes, error);
        if (recordedPath.empty())
            return false;

        auto graph = UapmdProjectPluginGraphData::create();
        graph->graphType(provider->id());
        graph->externalFile(recordedPath);
        track.graph(std::move(graph));
        return true;
    }

    bool writeUnresolvedProjectGraph(
        UapmdProjectTrackData& track,
        const std::string& graphType,
        const std::vector<uint8_t>& payload,
        const std::filesystem::path& projectDir,
        const std::filesystem::path& graphDir,
        const std::string& scopeLabel,
        std::string& error) {
        const auto recordedPath = writeProjectGraphFile(projectDir, graphDir, scopeLabel, payload, error);
        if (recordedPath.empty())
            return false;
        auto graph = UapmdProjectPluginGraphData::create();
        graph->graphType(graphType);
        graph->externalFile(recordedPath);
        track.graph(std::move(graph));
        return true;
    }

    bool TrackPropertiesSerialization::saveProjectData(UapmdProjectData& project, std::string&) {
        saved_tracks_.clear();
        for (const auto* track : project.tracks())
            saved_tracks_.insert(track->referenceId());
        if (const auto* master = project.masterTrack())
            saved_tracks_.insert(master->referenceId());
        return true;
    }

    bool TrackPropertiesSerialization::saveProjectExtensionData(
        ProjectSerializationWriteContext& context, std::string& error) {
        auto root = choc::value::createObject("TrackMetadata");
        root.addMember("version", 1);
        auto entries = choc::value::createObject("Tracks");
        for (const auto* track : tracks_()) {
            if (!track || !saved_tracks_.contains(track->referenceId()))
                continue;
            const auto& properties = track->properties();
            auto entry = choc::value::createObject("TrackProperties");
            if (properties.color)
                entry.addMember("color", std::format("#{:06X}", *properties.color));
            entry.addMember("path", properties.path);
            entry.addMember("order", properties.order);
            entries.addMember(track->referenceId(), entry);
        }
        root.addMember("tracks", entries);
        const auto json = choc::json::toString(root, true);
        return context.writeExtensionFile(extensionId(), "tracks.json",
            std::vector<uint8_t>(json.begin(), json.end()), error);
    }

    namespace {
    // Updates the given properties, keyed by track reference id, and drops the tracks the file does not cover.
    bool readTrackProperties(
        ProjectSerializationReadContext& context,
        std::map<std::string, TrackProperties>& tracks,
        std::string& error) {
        // Absence is normal for older projects. Other read failures are reported.
        std::error_code ec;
        const auto file = extensionDataRoot(context.projectDirectory(), TrackPropertiesSerialization::kExtensionId) / "tracks.json";
        const bool exists = std::filesystem::exists(file, ec);
        if (ec) {
            error = ec.message();
            return false;
        }
        if (!exists) {
            tracks.clear();
            return true;
        }
        const auto bytes = context.readExtensionFile(TrackPropertiesSerialization::kExtensionId, "tracks.json", error);
        if (!bytes)
            return false;

        try {
            const std::string text(bytes->begin(), bytes->end());
            checkJsonText(text);
            const auto root = choc::json::parse(text);
            if (!root.isObject() || !root.hasObjectMember("version")
                || !root["version"].isInt() || root["version"].getInt64() != 1
                || !root.hasObjectMember("tracks") || !root["tracks"].isObject()) {
                error = "Unsupported track metadata format.";
                return false;
            }
            const auto entries = root["tracks"];
            std::erase_if(tracks, [&](const auto& track) { return !entries.hasObjectMember(track.first); });
            for (auto& [referenceId, properties] : tracks) {
                const auto entry = entries[referenceId];
                if (!entry.isObject())
                    throw std::runtime_error("Expected a track properties object.");
                if (entry.hasObjectMember("path")) {
                    if (!entry["path"].isString())
                        throw std::runtime_error("Track path must be a string.");
                    properties.path = entry["path"].getString();
                }
                if (entry.hasObjectMember("order")) {
                    if (!entry["order"].isInt() && !entry["order"].isFloat())
                        throw std::runtime_error("Track order must be a finite number.");
                    properties.order = entry["order"].get<double>();
                }
                if (entry.hasObjectMember("color")) {
                    if (!entry["color"].isString())
                        throw std::runtime_error("Track color must be #RRGGBB.");
                    const std::string color(entry["color"].getString());
                    uint32_t rgb{};
                    const auto result = color.size() == 7 && color[0] == '#'
                        ? std::from_chars(color.data() + 1, color.data() + color.size(), rgb, 16)
                        : std::from_chars_result{color.data(), std::errc::invalid_argument};
                    if (result.ec != std::errc{} || result.ptr != color.data() + color.size())
                        throw std::runtime_error("Track color must be #RRGGBB.");
                    properties.color = rgb;
                }
                if (!properties.valid())
                    throw std::runtime_error("Invalid track properties.");
            }
            return true;
        } catch (const std::exception& exception) {
            error = exception.what();
            return false;
        }
    }
    } // namespace

    bool TrackPropertiesSerialization::loadProjectExtensionData(
        ProjectSerializationReadContext& context, std::string& error) {
        const auto tracks = tracks_();
        std::map<std::string, TrackProperties> loaded;
        for (const auto* track : tracks)
            if (track)
                loaded.emplace(track->referenceId(), track->properties());
        if (!readTrackProperties(context, loaded, error))
            return false;
        for (auto* track : tracks)
            if (track)
                if (const auto it = loaded.find(track->referenceId()); it != loaded.end())
                    track->properties(it->second);
        return true;
    }

    bool ClipEnablementSerialization::saveProjectExtensionData(
        ProjectSerializationWriteContext& context, std::string& error) {
        std::string manifest{"uapmd-clip-enablement-v1\n"};
        for (const auto* track : tracks_()) {
            if (!track)
                continue;
            bool wroteTrack = false;
            for (const auto& clip : track->clipManager().getAllClips()) {
                if (clip.enabled)
                    continue;
                if (!wroteTrack) {
                    manifest += "track " + track->referenceId() + "\n";
                    wroteTrack = true;
                }
                manifest += "clip " + clip.referenceId + " disabled\n";
            }
        }
        return context.writeExtensionFile(extensionId(), "clip-enablement.txt",
            std::vector<uint8_t>(manifest.begin(), manifest.end()), error);
    }

    bool ClipEnablementSerialization::loadProjectExtensionData(
        ProjectSerializationReadContext& context, std::string& error) {
        std::string readError;
        const auto bytes = context.readExtensionFile(extensionId(), "clip-enablement.txt", readError);
        if (!bytes)
            return true; // Projects created before clip enablement have every clip enabled.
        std::istringstream input(std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size()));
        std::string line;
        if (!std::getline(input, line) || line != "uapmd-clip-enablement-v1") {
            error = "Unsupported clip enablement manifest version.";
            return false;
        }
        const auto tracks = tracks_();
        TimelineTrack* currentTrack = nullptr;
        while (std::getline(input, line)) {
            if (line.starts_with("track ")) {
                const auto id = line.substr(6);
                currentTrack = nullptr;
                for (auto* track : tracks)
                    if (track && track->referenceId() == id)
                        currentTrack = track;
            } else if (currentTrack && line.starts_with("clip ")) {
                const auto separator = line.rfind(" disabled");
                if (separator == std::string::npos)
                    continue;
                const auto clipReference = line.substr(5, separator - 5);
                // Not a command: those are refused when a load completes off the model thread.
                for (const auto& clip : currentTrack->clipManager().getAllClips())
                    if (clip.referenceId == clipReference && clip.enabled
                        && currentTrack->clipManager().setClipEnabled(clip.clipId, false) && clip_changed_)
                        clip_changed_(*currentTrack, clip.clipId);
            }
        }
        return true;
    }

    void ProjectExtensionStore::add(ProjectSerializationExtension& extension) {
        std::lock_guard lock(mutex_);
        if (std::find(extensions_.begin(), extensions_.end(), &extension) == extensions_.end())
            extensions_.push_back(&extension);
    }

    void ProjectExtensionStore::remove(ProjectSerializationExtension& extension) {
        std::lock_guard lock(mutex_);
        std::erase(extensions_, &extension);
    }

    std::vector<ProjectSerializationExtension*> ProjectExtensionStore::snapshot() const {
        std::lock_guard lock(mutex_);
        return extensions_;
    }

    void ProjectExtensionStore::clearPreserved() {
        preserved_settings_.clear();
        preserved_root_.clear();
    }

    bool ProjectExtensionStore::saveProjectData(UapmdProjectData& project, std::string& error) {
        for (auto* extension : snapshot()) {
            std::string extensionError;
            if (!extension->saveProjectData(project, extensionError)) {
                error = std::format("Failed to save project data for extension {}: {}",
                                    extension->extensionId(), extensionError);
                return false;
            }
        }
        return true;
    }

    bool ProjectExtensionStore::loadProjectData(UapmdProjectData& project, std::string& error) {
        preserved_settings_ = project.settings();
        for (auto* extension : snapshot()) {
            std::string extensionError;
            if (!extension->loadProjectData(project, extensionError)) {
                error = std::format("Failed to load project data for extension {}: {}",
                                    extension->extensionId(), extensionError);
                return false;
            }
        }
        return true;
    }

    bool ProjectExtensionStore::copyPreservedFiles(
        const std::filesystem::path& projectDir, std::string& error) const {
        // Save As and archive saves write into a fresh staging directory. Copy
        // opaque resources for unavailable providers. Active providers write
        // their current files themselves. Never follow links out of the tree.
        try {
            const auto destination = projectDir / "extensions";
            std::unordered_set<std::string> active;
            active.emplace(kOutputPannerExtensionId);
            for (auto* extension : snapshot())
                active.insert(extensionDataRoot({}, extension->extensionId()).filename().string());
            if (preserved_root_.empty() ||
                std::filesystem::weakly_canonical(preserved_root_) ==
                    std::filesystem::weakly_canonical(destination))
                return true;

            std::vector<std::filesystem::path> files;
            for (const auto& entry : std::filesystem::recursive_directory_iterator(preserved_root_)) {
                if (entry.is_symlink() || !entry.is_regular_file())
                    continue;
                const auto relative = entry.path().lexically_relative(preserved_root_);
                if (!active.contains(relative.begin()->string()))
                    files.push_back(relative);
            }
            // Enumerate before writing, even if Save As points inside the
            // previous resource directory.
            for (const auto& relative : files) {
                const auto target = destination / relative;
                std::filesystem::create_directories(target.parent_path());
                std::filesystem::copy_file(preserved_root_ / relative, target,
                    std::filesystem::copy_options::overwrite_existing);
            }
            return true;
        } catch (const std::exception& exception) {
            error = "Could not preserve project extension resources: " + std::string(exception.what());
            return false;
        }
    }

    bool ProjectExtensionStore::saveExtensionData(
        const std::filesystem::path& projectFile,
        const std::filesystem::path& projectDir,
        std::string& error) {
        if (!copyPreservedFiles(projectDir, error))
            return false;

        FilesystemProjectSerializationWriteContext context(projectFile, projectDir);
        for (auto* extension : snapshot()) {
            std::string extensionError;
            if (!extension->saveProjectExtensionData(context, extensionError)) {
                error = std::format("Failed to save project extension {}: {}",
                                    extension->extensionId(),
                                    extensionError);
                return false;
            }
        }
        return true;
    }

    bool ProjectExtensionStore::loadExtensionData(
        const std::filesystem::path& projectFile,
        const std::filesystem::path& projectDir,
        std::string& error) {
        std::error_code filesystemError;
        const auto root = projectDir / "extensions";
        if (std::filesystem::is_directory(root, filesystemError))
            preserved_root_ = root;

        FilesystemProjectSerializationReadContext context(projectFile, projectDir);
        for (auto* extension : snapshot()) {
            std::string extensionError;
            if (!extension->loadProjectExtensionData(context, extensionError)) {
                error = std::format("Failed to load project extension {}: {}",
                                    extension->extensionId(),
                                    extensionError);
                return false;
            }
        }
        return true;
    }

    // Filesystem work here can throw, which is reported as an ordinary failure.
    bool ProjectSaveSession::begin(std::string& error) {
        if (configuration_.project_file.empty()) {
            error = "Project path is empty";
            return false;
        }
        try {
            project_dir_ = configuration_.project_file.parent_path();
            if (!project_dir_.empty())
                std::filesystem::create_directories(project_dir_);
            clip_dir_ = project_dir_ / "clips";
            plugin_state_dir_ = project_dir_ / "plugin_states";
            graph_dir_ = project_dir_ / "graphs";
            project_ = UapmdProjectData::create();
            project_->settings() = configuration_.extensions.preservedSettings();
            return true;
        } catch (const std::exception& e) {
            error = e.what();
            return false;
        }
    }

    bool ProjectSaveSession::addTrack(
        int32_t trackIndex,
        TimelineTrack& track,
        const ProjectTrackSaveState* state,
        std::string& error) {
        try {
            auto projectTrack = UapmdProjectTrackData::create();
            projectTrack->referenceId(track.referenceId());

            for (auto& clip : sortedTrackClips(track)) {
                saved_clips_.push_back(clip);
                if (configuration_.copy_media_files)
                    clip.needsFileSave = true;
                if (!serializeProjectClip(
                        track,
                        clip,
                        *projectTrack,
                        clip_lookup_,
                        clip_dir_,
                        project_dir_,
                        std::format("track{}_clip_", trackIndex),
                        configuration_.copy_media_files
                            ? std::format("track{}_clip{}_", trackIndex, clip.clipId)
                            : std::format("track{}_", trackIndex),
                        std::format("Clip {} on track {}", clip.clipId, trackIndex),
                        false,
                        midi_export_counter_,
                        configuration_.recovery_audio_path,
                        error))
                    return false;
            }

            if (state) {
                projectTrack->volume(state->volume);
                projectTrack->outputPanners(state->output_panners);
                projectTrack->muted(state->muted);
                projectTrack->solo(state->solo);
            }

            // Empty tracks can still carry authored mixer or presentation state.
            const bool hasClips = !projectTrack->clips().empty();
            const bool hasPlugins = state && !state->instance_ids.empty();
            const bool hasMixerState = state
                && (state->volume != 1.0
                    || !projectTrack->outputPanners().empty()
                    || state->muted
                    || state->solo);
            const auto& properties = track.properties();
            const bool hasProperties = properties.color || !properties.path.empty()
                || properties.order != static_cast<double>(trackIndex);
            // A track holding a graph this build could not construct looks
            // empty -- its plug-ins were never instantiated -- but dropping it
            // would discard the very graph we are preserving.
            const bool hasUnresolvedGraph = state && !state->unresolved_graph.empty();
            if (!configuration_.preserve_empty_tracks && !hasClips && !hasPlugins && !hasMixerState
                && !hasProperties && !hasUnresolvedGraph)
                return true;

            if (state)
                queueGraph(*state, *projectTrack, std::format("track{}", trackIndex));
            project_->addTrack(std::move(projectTrack));
            return true;
        } catch (const std::exception& e) {
            error = e.what();
            return false;
        }
    }

    // The master track carries the tempo/time-signature map and project-wide
    // markers. Only its MIDI clips are meaningful.
    bool ProjectSaveSession::setMasterTrack(
        TimelineTrack* track,
        const ProjectTrackSaveState* state,
        std::vector<ClipMarker> markers,
        std::string& error) {
        try {
            auto* masterTrack = project_->masterTrack();
            if (!masterTrack)
                return true;

            masterTrack->clips().clear();
            masterTrack->markers(std::move(markers));
            if (state) {
                masterTrack->volume(state->volume);
                masterTrack->outputPanners(state->output_panners);
            }

            if (track)
                for (auto& clip : sortedTrackClips(*track)) {
                    saved_clips_.push_back(clip);
                    if (clip.clipType != ClipType::Midi)
                        continue;
                    if (configuration_.copy_media_files)
                        clip.needsFileSave = true;
                    if (!serializeProjectClip(
                            *track,
                            clip,
                            *masterTrack,
                            clip_lookup_,
                            clip_dir_,
                            project_dir_,
                            "master_clip_",
                            "",
                            "Master clip",
                            true,
                            midi_export_counter_,
                            {},
                            error))
                        return false;
                }

            if (state)
                queueGraph(*state, *masterTrack, "master");
            return true;
        } catch (const std::exception& e) {
            error = e.what();
            return false;
        }
    }

    void ProjectSaveSession::queueGraph(
        const ProjectTrackSaveState& state,
        UapmdProjectTrackData& projectTrack,
        const std::string& scopeLabel) {
        std::string error;
        if (state.captured_graph) {
            const auto& captured = *state.captured_graph;
            for (size_t order = 0; order < captured.plugins.size(); ++order) {
                const auto& plugin = captured.plugins[order];
                const auto stateFile = writePluginStateBlob(
                    project_dir_, plugin_state_dir_, scopeLabel, order,
                    plugin.instance_id, plugin.state, error);
                if (!error.empty())
                    throw std::runtime_error(error);
                plugin.set_state_file(stateFile);
            }
            // Write this snapshot now, before another save can set its sidecar paths.
            const bool written = state.unresolved_graph.empty()
                ? writeProjectTrackGraph(
                    projectTrack, configuration_.graph_providers.get(captured.data->graphType()),
                    captured.data, project_dir_, graph_dir_, scopeLabel, error)
                : writeUnresolvedProjectGraph(
                    projectTrack, state.unresolved_graph_type, state.unresolved_graph,
                    project_dir_, graph_dir_, scopeLabel, error);
            if (!written)
                throw std::runtime_error(error);
            return;
        }

        // A graph whose provider was unavailable at load time is carried
        // through as-is. Re-serializing it from the substitute runtime graph
        // would write it back as something less than it is.
        if (!state.unresolved_graph.empty()) {
            auto graphData = UapmdProjectPluginGraphData::create();
            graphData->graphType(state.unresolved_graph_type);
            projectTrack.graph(std::move(graphData));
            pending_graphs_.push_back({&projectTrack, scopeLabel, state.unresolved_graph});
            return;
        }

        const auto* provider = state.graph ? configuration_.graph_providers.get(*state.graph) : nullptr;
        if (!provider)
            return;
        auto graphData = createSerializedProjectGraph(
            *provider,
            state.instance_ids,
            *state.graph,
            configuration_.resolve_instance,
            [this, &scopeLabel](int32_t instanceId, size_t pluginOrder,
                                uapmd_plugin_hosting::AudioPluginInstanceAPI* instance,
                                const std::function<void(const std::string& relativePath)>& setStateFile) {
                if (setStateFile)
                    setStateFile({});
                pending_states_.push_back({
                    .instance_id = instanceId,
                    .plugin_order = pluginOrder,
                    .instance = instance,
                    .display_name = instance->displayName(),
                    .set_state_file = setStateFile,
                    .scope_label = scopeLabel
                });
            },
            configuration_.resolve_group);
        if (!graphData)
            return;
        projectTrack.graph(std::move(graphData));
        pending_graphs_.push_back({&projectTrack, scopeLabel, {}});
    }

    // A clip's position may be expressed relative to another clip, so anchors
    // are linked only once every clip has been written to the document.
    void ProjectSaveSession::linkClipAnchors() {
        for (const auto& clip : saved_clips_) {
            auto clipIt = clip_lookup_.find(clip.referenceId);
            if (clipIt == clip_lookup_.end())
                continue;

            const auto timeReference = clip.timeReference(configuration_.sample_rate);
            UapmdTimelinePosition pos{};
            if (!timeReference.referenceId.empty()) {
                auto anchorIt = clip_lookup_.find(timeReference.referenceId);
                if (anchorIt != clip_lookup_.end())
                    pos.anchor = anchorIt->second;
            }
            pos.origin = timeReference.type == TimeReferenceType::ContainerEnd
                ? UapmdAnchorOrigin::End
                : UapmdAnchorOrigin::Start;
            pos.samples = static_cast<uint64_t>(std::max<int64_t>(0,
                TimelinePosition::fromSeconds(
                    timeReference.offset, configuration_.sample_rate).samples));
            clipIt->second->position(pos);
        }
    }

    void ProjectSaveSession::write(Completion completion) {
        linkClipAnchors();
        captureNextPluginState(std::move(completion));
    }

    // Walks the queued plug-ins one at a time, writing each one's opaque state
    // to its own file. Plug-ins report state asynchronously, so this drives
    // itself forward from each callback and hands over to the final write when
    // the queue is exhausted.
    void ProjectSaveSession::captureNextPluginState(Completion completion) {
        // Queued captures contain references to live plug-ins and tracks.
        // An edit may have replaced them while a plug-in was responding.
        if (configuration_.still_current && !configuration_.still_current()) {
            completion(false, "Project changed while capturing autosave state");
            return;
        }
        if (next_pending_state_ >= pending_states_.size()) {
            std::string error;
            const bool written = writeFiles(error);
            completion(written, std::move(error));
            return;
        }

        auto received = [self = shared_from_this(), completion = std::move(completion)](
                std::vector<uint8_t> state, std::string error) {
            const bool needsKnownState = !error.empty() && state.empty();
            if (!self->configuration_.still_current && !needsKnownState) {
                self->storePluginState(std::move(state), std::move(error), completion);
                return;
            }
            self->configuration_.dispatch_to_model_thread(
                [self, completion, state = std::move(state), error = std::move(error)]() mutable {
                    self->storePluginState(std::move(state), std::move(error), std::move(completion));
                });
        };
        configuration_.request_plugin_state(
            *pending_states_[next_pending_state_].instance, std::move(received));
    }

    void ProjectSaveSession::storePluginState(
        std::vector<uint8_t> state, std::string error, Completion completion) {
        const auto& pending = pending_states_[next_pending_state_];
        if (!error.empty()) {
            // A dead or frozen plug-in must not keep the rest of the project from being saved.
            if (state.empty())
                state = configuration_.last_known_plugin_state(pending.instance_id);
            const auto warning = std::format("{} ({}) {}", pending.display_name, pending.scope_label,
                state.empty()
                    ? "could not report its settings, and they were not saved."
                    : "could not report its settings. The last known ones were saved.");
            remidy::Logger::global()->logWarning("Project save: %s %s", warning.c_str(), error.c_str());
            if (!warning_.empty())
                warning_ += '\n';
            warning_ += warning;
            if (state.empty()) {
                ++next_pending_state_;
                captureNextPluginState(std::move(completion));
                return;
            }
        }

        std::string writeError;
        const auto relativePath = writePluginStateBlob(
            project_dir_, plugin_state_dir_, pending.scope_label,
            pending.plugin_order, pending.instance_id, state, writeError);
        if (!writeError.empty()) {
            completion(false, std::move(writeError));
            return;
        }
        if (pending.set_state_file)
            pending.set_state_file(relativePath);
        ++next_pending_state_;
        captureNextPluginState(std::move(completion));
    }

    // Everything that can only happen once every plug-in has reported its
    // state: the graphs, the extension sidecars, and the project file itself.
    bool ProjectSaveSession::writeFiles(std::string& error) {
        for (const auto& pending : pending_graphs_) {
            auto* data = pending.track->graph();
            if (!data)
                continue;
            const bool written = pending.unresolved_graph.empty()
                ? writeProjectTrackGraph(
                    *pending.track, configuration_.graph_providers.get(data->graphType()), data,
                    project_dir_, graph_dir_, pending.scope_label, error)
                : writeUnresolvedProjectGraph(
                    *pending.track, data->graphType(), pending.unresolved_graph,
                    project_dir_, graph_dir_, pending.scope_label, error);
            if (!written)
                return false;
        }

        if (!configuration_.extensions.saveProjectData(*project_, error))
            return false;
        if (!UapmdProjectDataWriter::write(project_.get(), configuration_.project_file)) {
            error = "Failed to write project file";
            return false;
        }
        FilesystemProjectSerializationWriteContext pannerContext(configuration_.project_file, project_dir_);
        if (!saveOutputPanners(*project_, pannerContext, error)) {
            error = "Failed to save output panners: " + error;
            return false;
        }
        return configuration_.extensions.saveExtensionData(configuration_.project_file, project_dir_, error);
    }

    std::optional<std::vector<uint8_t>> readPluginStateFile(const std::filesystem::path& file) {
        std::ifstream input(file, std::ios::binary);
        if (!input)
            return std::nullopt;
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(input), {});
    }

    bool ProjectLoadSession::read(
        const std::filesystem::path& projectFile,
        const AudioGraphProviderRegistry& providers,
        std::string& error) {
        if (projectFile.empty()) {
            error = "Project path is empty";
            return false;
        }
        try {
            project_ = UapmdProjectDataReader::read(projectFile);
        } catch (const std::exception& e) {
            error = std::format("Failed to parse project file: {}", e.what());
            return false;
        }
        if (!project_) {
            error = "Failed to parse project file";
            return false;
        }
        project_file_ = projectFile;
        project_dir_ = projectFile.parent_path();
        FilesystemProjectSerializationReadContext context(project_file_, project_dir_);
        std::string sidecarError;
        if (!loadOutputPanners(*project_, context, sidecarError)) {
            error = "Failed to load output panners: " + sidecarError;
            return false;
        }
        // Only validated here: the extension applies them once the live tracks exist.
        std::map<std::string, TrackProperties> trackProperties;
        for (const auto* track : project_->tracks())
            trackProperties.emplace(track->referenceId(), TrackProperties{});
        if (const auto* masterTrack = project_->masterTrack())
            trackProperties.emplace(masterTrack->referenceId(), TrackProperties{});
        if (!readTrackProperties(context, trackProperties, sidecarError)) {
            error = "Failed to load track properties: " + sidecarError;
            return false;
        }
        for (auto* track : project_->tracks())
            if (!planTrackGraph(*track, providers, error))
                return false;
        if (auto* masterTrack = project_->masterTrack()) {
            has_master_track_clips_ = !masterTrack->clips().empty();
            return planTrackGraph(*masterTrack, providers, error);
        }
        return true;
    }

    ProjectTrackGraphPlan ProjectLoadSession::takeGraphPlan(UapmdProjectTrackData& track) {
        auto plan = graph_plans_.extract(&track);
        return plan.empty() ? ProjectTrackGraphPlan{} : std::move(plan.mapped());
    }

    bool ProjectLoadSession::planTrackGraph(
        UapmdProjectTrackData& track,
        const AudioGraphProviderRegistry& providers,
        std::string& error) {
        auto* graphData = track.graph();
        if (!graphData)
            return true;
        auto& plan = graph_plans_[&track];
        const auto externalGraphFile = graphData->externalFile();
        const AudioGraphProvider* provider = nullptr;

        if (externalGraphFile.empty())
            // Nothing to try-load: the graph came inline with the project file
            // and the reader already parsed it. The recorded type is all we
            // have to go on.
            provider = providers.get(graphData->graphType());
        else {
            const auto graphFile = makeAbsolutePath(project_dir_, externalGraphFile);
            std::vector<uint8_t> graphBytes;
            std::ifstream graphInput(graphFile, std::ios::binary);
            if (graphInput) {
                graphBytes.assign(std::istreambuf_iterator<char>(graphInput), {});
                if (graphBytes.empty()) {
                    error = std::format("Graph file {} is damaged: it is empty", graphFile.string());
                    return false;
                }
            }

            // Which provider can load this is decided by asking them, not by
            // matching the recorded graph type: a graph written by one provider
            // is often loadable by another, and the one that wrote it may not
            // exist in this build.
            auto loaded = graphBytes.empty()
                ? LoadedProjectGraph{}
                : providers.loadWithAnyProvider(*graphData, graphBytes);
            if (!loaded.error.empty()) {
                error = std::format("Graph file {} is damaged: {}", graphFile.string(), loaded.error);
                return false;
            }

            if (loaded.provider) {
                provider = loaded.provider;
                // Record who actually loaded it, so that materializing the
                // runtime graph and saving it again both use the same provider
                // rather than re-deriving from a type nothing here can serve.
                loaded.data->graphType(provider->id());
                track.graph(std::move(loaded.data));
                graphData = track.graph();
            } else if (!graphBytes.empty()) {
                // No provider could load it -- typically an addin that supplied
                // this graph type is absent or disabled. The project data is
                // rebuilt from scratch on save, so the live track has to carry
                // the bytes for saving to write them back untouched.
                plan.warnings.push_back(std::format(
                    "No audio graph provider could load graph type \"{}\". The track runs with the "
                    "default graph; its saved graph is preserved unchanged.", graphData->graphType()));
                plan.unresolved_graph_type = graphData->graphType();
                plan.unresolved_graph = std::move(graphBytes);
                return true;
            } else {
                plan.warnings.push_back(std::format(
                    "Failed to read external graph file \"{}\". Falling back to embedded graph data.",
                    graphFile.string()));
                provider = providers.get(graphData->graphType());
            }
        }

        if (!provider)
            return true;
        for (auto& node : provider->getPluginNodeDataListFrom(graphData)) {
            if (node.format.empty()) {
                plan.warnings.push_back("Skipping plugin node with missing format while loading project.");
                continue;
            }
            auto stateFile = node.state_file.empty()
                ? std::filesystem::path{}
                : makeAbsolutePath(project_dir_, node.state_file);
            plan.plugins.push_back({std::move(node), std::move(stateFile)});
        }
        return true;
    }

    std::filesystem::path ProjectLoadSession::clipFile(UapmdProjectClipData& clip) const {
        return makeAbsolutePath(project_dir_, clip.file());
    }

    std::unique_ptr<AudioFileReader> ProjectLoadSession::openAudioClip(
        UapmdProjectClipData& clip,
        uint32_t channelCount,
        double sampleRate,
        std::string& error) const {
        const auto file = clipFile(clip);
        if (file.empty()) {
            // A missing audio file is replaced by silence of the recorded
            // length, so the rest of the project still loads.
            const int64_t durationSamples = std::max<int64_t>(
                1,
                clip.durationSamples() > 0 ? clip.durationSamples() : static_cast<int64_t>(sampleRate));
            return std::make_unique<SilentAudioFileReader>(
                static_cast<uint64_t>(durationSamples),
                std::max<uint32_t>(1, channelCount),
                static_cast<uint32_t>(sampleRate));
        }
        auto reader = createAudioFileReaderFromPath(file.string());
        if (!reader)
            error = std::format("Failed to open audio clip {}", file.string());
        return reader;
    }

    MidiClipReader::ClipInfo ProjectLoadSession::readMidiClip(UapmdProjectClipData& clip) const {
        MidiClipReader::ClipInfo info;
        const auto file = clipFile(clip);
        if (file.empty())
            info.error = "MIDI clip is missing file path";
        else
            info = MidiClipReader::readAnyFormat(file);
        if (!info.success && info.error.empty())
            info.error = "Failed to parse MIDI clip";
        return info;
    }

    void ProjectLoadSession::clipLoaded(UapmdProjectClipData& clip, TimelineTrack& track, int32_t clipId) {
        const auto* loaded = track.clipManager().getClip(clipId);
        loaded_clips_[&clip] = {&track, clipId, loaded ? loaded->referenceId : std::string{}};
    }

    void ProjectLoadSession::restoreMidiClipMetadata(
        UapmdProjectClipData& clip, const std::optional<std::string>& name) {
        const auto it = loaded_clips_.find(&clip);
        if (it == loaded_clips_.end())
            return;
        const auto clipId = it->second.clip_id;
        auto& manager = it->second.track->clipManager();
        // Clip creation supplies a default for an empty name; an explicit
        // empty metadata value must survive a round-trip as well.
        if (name && name->empty()) {
            const bool needsSave = manager.clipNeedsFileSave(clipId);
            manager.setClipName(clipId, "");
            manager.setClipNeedsFileSave(clipId, needsSave);
        }
        if (auto* loaded = manager.getClip(clipId)) {
            loaded->markers = clip.markers();
            loaded->audioWarps = clip.audioWarps();
        }
    }

    // The clip's own source offset and length. Loading a clip gives it its
    // source's full length from the beginning; a trimmed or resized clip was
    // saved with something else.
    void ProjectLoadSession::restoreClipExtent(UapmdProjectClipData& clip) {
        const auto it = loaded_clips_.find(&clip);
        if (it == loaded_clips_.end())
            return;
        const auto clipId = it->second.clip_id;
        auto& manager = it->second.track->clipManager();
        const auto* loaded = manager.getClip(clipId);
        if (!loaded)
            return;
        if (clip.sourceOffsetSamples() > 0)
            manager.setClipSourceOffset(clipId, clip.sourceOffsetSamples());
        if (clip.durationSamples() > 0 && clip.durationSamples() != loaded->durationSamples)
            manager.resizeClip(clipId, clip.durationSamples());
    }

    std::string ProjectLoadSession::loadedReferenceId(UapmdProjectClipData& clip) const {
        const auto it = loaded_clips_.find(&clip);
        return it == loaded_clips_.end() ? std::string{} : it->second.reference_id;
    }

    void ProjectLoadSession::linkClipAnchors(double sampleRate) {
        const auto link = [this, sampleRate](UapmdProjectClipData* clip) {
            const auto loadedIt = loaded_clips_.find(clip);
            if (loadedIt == loaded_clips_.end())
                return;

            const auto pos = clip->position();
            TimeReference anchor = TimeReference::fromContainerStart();
            if (auto* anchorClip = dynamic_cast<UapmdProjectClipData*>(pos.anchor))
                anchor.referenceId = loadedReferenceId(*anchorClip);
            anchor.type = pos.origin == UapmdAnchorOrigin::End
                ? TimeReferenceType::ContainerEnd
                : TimeReferenceType::ContainerStart;
            anchor.offset = TimelinePosition(static_cast<int64_t>(pos.samples)).toSeconds(sampleRate);
            auto& manager = loadedIt->second.track->clipManager();
            manager.setClipAnchor(loadedIt->second.clip_id, anchor, sampleRate);
            manager.setClipPosition(
                loadedIt->second.clip_id,
                TimelinePosition(static_cast<int64_t>(clip->absolutePositionInSamples())));
        };

        for (auto* track : project_->tracks())
            for (auto& clip : track->clips())
                link(clip.get());
        if (auto* masterTrack = project_->masterTrack())
            for (auto& clip : masterTrack->clips())
                link(clip.get());
    }

} // namespace uapmd::sequencer_detail
