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
    } // namespace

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
            const auto root = choc::json::parse(std::string(bytes->begin(), bytes->end()));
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
        } catch (const choc::json::ParseError& exception) {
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

    bool TrackPropertiesSerialization::loadProjectExtensionData(
        ProjectSerializationReadContext& context, std::string& error) {
        // Absence is normal for older projects. Other read failures are reported.
        std::error_code ec;
        const auto file = context.projectDirectory() / "extensions" / "track-properties" / "tracks.json";
        const bool exists = std::filesystem::exists(file, ec);
        if (ec) {
            error = ec.message();
            return false;
        }
        if (!exists)
            return true;
        const auto bytes = context.readExtensionFile(extensionId(), "tracks.json", error);
        if (!bytes)
            return false;

        try {
            const auto root = choc::json::parse(std::string(bytes->begin(), bytes->end()));
            if (!root.isObject() || !root.hasObjectMember("version")
                || !root["version"].isInt() || root["version"].getInt64() != 1
                || !root.hasObjectMember("tracks") || !root["tracks"].isObject()) {
                error = "Unsupported track metadata format.";
                return false;
            }
            const auto entries = root["tracks"];
            std::map<TimelineTrack*, TrackProperties> parsed;
            for (auto* track : tracks_()) {
                if (!track || !entries.hasObjectMember(track->referenceId()))
                    continue;
                const auto entry = entries[track->referenceId()];
                auto properties = track->properties();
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
                parsed.emplace(track, std::move(properties));
            }
            for (const auto& [track, properties] : parsed)
                track->properties(properties);
            return true;
        } catch (const std::exception& exception) {
            error = exception.what();
            return false;
        }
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

} // namespace uapmd::sequencer_detail
