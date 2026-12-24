#include "TimelineProjectSerializer.hpp"

#include <algorithm>
#include <iostream>

#include "PluginReloadGraph.hpp"
#include "uapmd-plugin-hosting/uapmd-plugin-hosting.hpp"

// The live half of project loading and saving: describing tracks and plug-ins to
// a save, and recreating them on a load. uapmd-data owns the files themselves.

using namespace uapmd_plugin_hosting;

namespace uapmd::timeline_detail {

    namespace {
        void runOnMainThread(std::function<void()> task) {
            if (remidy::EventLoop::runningOnMainThread())
                task();
            else
                remidy::EventLoop::enqueueTaskOnMainThread(std::move(task));
        }
    }

    void TimelineProjectSerializer::saveProject(
        const std::filesystem::path& projectFile,
        TimelineFacade::ProjectSaveOptions options,
        TimelineFacade::ProjectSaveCallback callback) {
        const auto historyStateId = facade_.commands().history().state().currentStateId;
        sequencer_detail::ProjectSaveSession::Configuration configuration{
            .project_file = projectFile,
            .sample_rate = host_.sampleRate(),
            .copy_media_files = options.copy_media_files,
            .preserve_empty_tracks = options.preserve_empty_tracks,
            .recovery_audio_path = options.recovery_audio_path,
            .graph_providers = facade_.audioGraphProviderRegistry(),
            .extensions = host_.projectExtensions(),
            .resolve_instance = [this](int32_t instanceId) {
                return engine_.getPluginInstance(instanceId);
            },
            .resolve_group = [this](int32_t instanceId) {
                return engine_.getInstanceGroup(instanceId);
            },
            .request_plugin_state = [](AudioPluginInstanceAPI& instance, auto receiver) {
                instance.requestState(StateContextType::Project, false, nullptr,
                    [receiver = std::move(receiver)](std::vector<uint8_t> state, std::string error, void*) {
                        receiver(std::move(state), std::move(error));
                    });
            },
            .last_known_plugin_state = [this](int32_t instanceId) {
                return host_.lastKnownPluginState(instanceId);
            },
            .dispatch_to_model_thread = runOnMainThread
        };
        if (options.recovery_audio_path)
            configuration.still_current = [this, historyStateId,
                                           revision = facade_.projectDocumentEvents().currentRevision()] {
                const auto history = facade_.commands().history().state();
                return revision == facade_.projectDocumentEvents().currentRevision()
                    && history.currentStateId == historyStateId && !history.busy
                    && !history.compoundOpen && !history.gestureOpen && !facade_.hasPendingPluginMutations();
            };

        auto session = std::make_shared<sequencer_detail::ProjectSaveSession>(std::move(configuration));
        active_saves_.fetch_add(1, std::memory_order_acq_rel);
        const auto complete = [this, callback = std::move(callback)](TimelineFacade::ProjectResult result) {
            active_saves_.fetch_sub(1, std::memory_order_acq_rel);
            if (callback)
                callback(std::move(result));
        };

        std::string error;
        if (!canSaveProject(error) || !session->begin(error)
            || !addTracksToSave(*session, options.excludedTrackIndexes, error)) {
            complete({false, std::move(error)});
            return;
        }
        session->write([this, session = session.get(), projectFile, historyStateId, complete,
                        markHistorySaved = options.markHistorySaved,
                        emitDocumentEvent = options.emitDocumentEvent](bool success, std::string error) {
            if (!success) {
                complete({false, std::move(error)});
                return;
            }
            // Marking history and announcing the save touch the document, so they
            // run on the model thread even when the last plug-in reported from
            // another one.
            runOnMainThread([this, projectFile, historyStateId, complete, markHistorySaved,
                             emitDocumentEvent, warning = session->warning()] {
                if (markHistorySaved)
                    facade_.commands().history().markStateSaved(historyStateId);
                if (emitDocumentEvent) {
                    ProjectDocumentEvent savedEvent(
                        ProjectDocumentEventKind::ProjectSaved, "project-saved");
                    savedEvent.setProjectId(projectFile.string())
                        .setDetail("source.file", projectFile.string());
                    if (!warning.empty())
                        savedEvent.setDetail("warning", warning);
                    host_.emitProjectDocumentEvent(std::move(savedEvent));
                }
                complete({true, {}});
            });
        });
    }

    // Rejects a save that cannot start. Nothing has been written at this point.
    bool TimelineProjectSerializer::canSaveProject(std::string& error) const {
        if (engine_.isReloadingPlugins()) {
            error = "Wait for plugin reload to finish before saving the project";
            return false;
        }
        if (engine_.frozenTrackManager().hasBusyTrack()) {
            error = "Unfreeze the busy track before saving the project";
            return false;
        }
        if (facade_.commands().history().state().busy) {
            error = "Wait for the pending undo operation before saving the project";
            return false;
        }
        return true;
    }

    bool TimelineProjectSerializer::addTracksToSave(
        sequencer_detail::ProjectSaveSession& session,
        const std::vector<int32_t>& excludedTrackIndexes,
        std::string& error) {
        auto sequencerTracks = engine_.tracks();
        auto timelineTracks = facade_.tracks();
        for (size_t i = 0; i < timelineTracks.size(); ++i) {
            const auto trackIndex = static_cast<int32_t>(i);
            if (!timelineTracks[i] || std::ranges::find(excludedTrackIndexes, trackIndex) != excludedTrackIndexes.end())
                continue;
            const auto state = captureTrackSaveState(i < sequencerTracks.size() ? sequencerTracks[i] : nullptr);
            if (!session.addTrack(trackIndex, *timelineTracks[i], state ? &*state : nullptr, error))
                return false;
        }
        const auto masterState = captureTrackSaveState(engine_.masterTrack());
        return session.setMasterTrack(facade_.masterTimelineTrack(),
            masterState ? &*masterState : nullptr, engine_.masterTrackMarkers(), error);
    }

    std::optional<sequencer_detail::ProjectTrackSaveState>
    TimelineProjectSerializer::captureTrackSaveState(SequencerTrack* track) const {
        if (!track)
            return std::nullopt;
        sequencer_detail::ProjectTrackSaveState state{
            .volume = track->trackGain(),
            .output_panners = track->outputPanners(),
            .muted = track->muted(),
            .solo = track->solo(),
            .graph = &track->graph(),
            .instance_ids = track->orderedInstanceIds(),
            .unresolved_graph_type = track->unresolvedGraphType(),
            .unresolved_graph = track->unresolvedGraphPayload()
        };
        if (const auto* snapshot = pendingPluginReloadGraph(engine_, *track)) {
            auto& captured = state.captured_graph.emplace();
            captured.data = snapshot->data.get();
            for (const auto& plugin : snapshot->plugins)
                captured.plugins.push_back({plugin.id, plugin.fragment.state, plugin.set_state_file});
        }
        return state;
    }

    // One asynchronous plug-in instantiation, queued during setup and run in
    // order afterwards.
    using ProjectPluginLoadStep = std::function<void(std::function<void()>)>;

    // State shared by the phases of one project load.
    //
    // A load outlives its synchronous setup: plug-ins are instantiated through
    // callbacks, so the parts a callback touches are held by shared_ptr. The
    // sentinel in pendingPlugins starts at 1 for the setup phase itself, and
    // releasing it at the end fires completion when no plug-in is still
    // outstanding.
    struct ProjectLoadRun {
        std::shared_ptr<sequencer_detail::ProjectLoadSession> session{
            std::make_shared<sequencer_detail::ProjectLoadSession>()};

        std::shared_ptr<std::vector<ProjectPluginLoadStep>> pluginSteps{
            std::make_shared<std::vector<ProjectPluginLoadStep>>()};
        std::shared_ptr<std::atomic<int>> pendingPlugins{
            std::make_shared<std::atomic<int>>(1)};
        std::shared_ptr<std::function<void()>> finish{
            std::make_shared<std::function<void()>>()};

        std::string error;
        TimelineFacade::ProjectLoadCallback callback;
    };

    void TimelineProjectSerializer::loadProject(
        const std::filesystem::path& projectFile,
        TimelineFacade::ProjectLoadCallback callback) {
        ProjectLoadRun run;
        // Until the reset below, a failure leaves the current document untouched.
        if (!canReplaceDocument("loading a project", run.error)
            || !run.session->read(projectFile, facade_.audioGraphProviderRegistry(), run.error)) {
            callback({false, std::move(run.error)});
            return;
        }
        run.callback = std::move(callback);

        resetDocument(projectFile);
        restoreProjectTracks(run);
        restoreMasterTrackClips(run);
        if (run.error.empty())
            run.session->linkClipAnchors(host_.sampleRate());
        installLoadCompletion(run);
        runQueuedPluginLoads(run);

        // Release the setup sentinel. If no plug-in is pending, completion
        // fires here rather than from a plug-in callback.
        if (run.pendingPlugins->fetch_sub(1, std::memory_order_acq_rel) == 1)
            (*run.finish)();
    }

    // A new project is a load with nothing to read: the same document reset,
    // followed by the completion an empty project would reach anyway. Nothing
    // has to be instantiated, so it finishes synchronously, but it reports
    // through the load callback so that callers can treat the two alike.
    void TimelineProjectSerializer::newProject(TimelineFacade::ProjectLoadCallback callback) {
        std::string replaceError;
        if (!canReplaceDocument("starting a new project", replaceError)) {
            callback({false, std::move(replaceError)});
            return;
        }

        resetDocument({});
        host_.setLoadInProgress(false);

        ProjectDocumentEvent loadedEvent(
            ProjectDocumentEventKind::ProjectLoaded, "project-loaded");
        loadedEvent.setFullResyncRecommended(true);
        host_.emitProjectDocumentEvent(std::move(loadedEvent));
        host_.emitMasterTrackChanged("master-track-content-changed");

        // The empty document is the history root, and it is not dirty: there
        // is nothing in it left to save.
        facade_.commands().history().clear(true);
        host_.notifyTimelineChanged();
        engine_.setMasterTrackMarkers({});
        callback({true, {}});
    }

    // A replacement discards work that a busy renderer or a command still in
    // flight is holding on to, so neither may be running.
    bool TimelineProjectSerializer::canReplaceDocument(
        std::string_view action, std::string& error) const {
        if (facade_.hasActiveProjectIO()) {
            error = "Wait for the current project operation before " + std::string(action);
            return false;
        }
        if (engine_.isReloadingPlugins()) {
            error = "Wait for plugin reload to finish before " + std::string(action);
            return false;
        }
        if (engine_.frozenTrackManager().hasBusyTrack()) {
            error = "Unfreeze the busy track before " + std::string(action);
            return false;
        }
        if (facade_.commands().history().state().busy) {
            error = "Wait for the pending undo operation before " + std::string(action);
            return false;
        }
        return true;
    }

    // Everything from here on replaces the current project, so history is
    // dropped first: old operations must never replay against the new object
    // set. A failed load leaves the partial replacement dirty; a successful
    // one establishes a clean history root at the end.
    void TimelineProjectSerializer::resetDocument(const std::filesystem::path& projectFile) {
        discardPluginReloadGraphs(engine_);
        host_.projectExtensions().clearPreserved();
        facade_.commands().history().clear(false);

        ProjectDocumentEvent closingEvent(
            ProjectDocumentEventKind::ProjectClosing, "project-closing");
        closingEvent.setProjectId(projectFile.string())
            .setFullResyncRecommended(true)
            .setDetail("source.file", projectFile.string());
        host_.emitProjectDocumentEvent(std::move(closingEvent));

        host_.setLoadInProgress(true);

        facade_.state().isPlaying = false;
        facade_.state().playheadPosition = TimelinePosition{};
        facade_.loopRegion({});
        facade_.state().projectTickResolution = 0;
        host_.resetTrackReferenceAllocator();
        host_.replaceMasterTimelineTrack(std::make_shared<TimelineTrack>(
            std::string("master_track"),
            0,
            host_.sampleRate() > 0 ? static_cast<double>(host_.sampleRate()) : 48000.0,
            host_.bufferSizeInFrames()));

        // Removal goes through the engine so that onTrackRemoved runs for each
        // track. SequencerEngine::tracks() returns a transient snapshot, so it
        // is refreshed every iteration.
        while (true) {
            auto& snapshot = engine_.tracks();
            if (snapshot.empty())
                break;
            engine_.removeTrack(static_cast<uapmd_track_index_t>(snapshot.size() - 1));
        }
    }

    // Queues one asynchronous instantiation per plug-in node on the track.
    // Nothing is instantiated yet: the steps run after the whole document
    // structure exists.
    //
    // FIXME: we might have to reconsider how we adapt plugin instances instantiated here to the graph.
    //  Currently, `UapmdPluginGraphBuilder::build()` is practically no-op, but the project loads.
    //  It is because it is already added in a linear manner.
    //  But that may not be the right thing depending on the graphs (such as, full DAG).
    SequencerTrack* TimelineProjectSerializer::resolveLoadedSequencerTrack(int32_t trackIndex) {
        if (trackIndex == kMasterTrackIndex)
            return engine_.masterTrack();
        auto& tracks = engine_.tracks();
        if (trackIndex < 0 || trackIndex >= static_cast<int32_t>(tracks.size()))
            return nullptr;
        return tracks[static_cast<size_t>(trackIndex)];
    }

    void TimelineProjectSerializer::queuePluginLoadsForTrack(
        ProjectLoadRun& run,
        UapmdProjectTrackData& projectTrack,
        int32_t trackIndex) {
        auto plan = run.session->takeGraphPlan(projectTrack);
        for (const auto& warning : plan.warnings)
            std::cerr << "Warning: " << warning << std::endl;
        if (!plan.unresolved_graph.empty())
            if (auto* sequencerTrack = resolveLoadedSequencerTrack(trackIndex))
                sequencerTrack->unresolvedGraph(
                    std::move(plan.unresolved_graph_type), std::move(plan.unresolved_graph));

        auto* pluginHost = engine_.pluginHost();
        std::vector<uapmd_plugin_hosting::AudioPluginCatalogEntry> catalogEntries;
        bool catalogLoaded = false;
        auto ensureCatalogLoaded = [&]() -> std::vector<uapmd_plugin_hosting::AudioPluginCatalogEntry>& {
            if (!catalogLoaded && pluginHost) {
                catalogEntries = pluginHost->pluginCatalogEntries();
                catalogLoaded = true;
            }
            return catalogEntries;
        };
        auto catalogFindByName = [&](const std::string& format, const std::string& displayName) -> std::string {
            if (!pluginHost || displayName.empty())
                return {};
            auto& entries = ensureCatalogLoaded();
            std::string resolvedId;
            for (auto& entry : entries) {
                if (entry.format() == format && entry.displayName() == displayName) {
                    if (resolvedId.empty())
                        resolvedId = entry.pluginId();
                    else if (resolvedId != entry.pluginId())
                        return {}; // Ambiguous
                }
            }
            return resolvedId;
        };

        for (const auto& load : plan.plugins) {
            const auto& plugin = load.node;
            std::string format = plugin.format;
            std::string pluginId = plugin.plugin_id;
            // Restore the node under the identity it was saved with, so that
            // ARA archives and saved graph connections reconnect.
            std::string nodeId = plugin.node_id;
            const std::string pluginName = plugin.display_name;
            const int32_t groupIndex = plugin.group_index;

            // The listing may omit plugins that still instantiate, so the saved ID is tried before any name match.
            std::string fallbackId = catalogFindByName(format, pluginName);
            if (pluginId.empty() && !fallbackId.empty()) {
                std::cerr << "Info: Plugin \"" << pluginName
                          << "\" missing ID; resolved using catalog entry ID " << fallbackId << "." << std::endl;
                pluginId = fallbackId;
            }

            if (pluginId.empty()) {
                std::cerr << "Warning: Unable to resolve plugin entry (format=" << format
                          << ", name=" << pluginName << "). Plugin will be skipped." << std::endl;
                continue;
            }

            const std::string pluginLabel = pluginName.empty() ? pluginId : pluginName;

            run.pluginSteps->push_back(
                [this, trackIndex, format = std::move(format), pluginId = std::move(pluginId),
                 fallbackId = std::move(fallbackId), stateFile = load.state_file, groupIndex, pluginLabel,
                 nodeId = std::move(nodeId)](
                    std::function<void()> done) mutable {
                    auto restore = [this, stateFile, groupIndex, pluginLabel, format,
                                    done = std::move(done)](
                            int32_t instanceId, const std::string& error,
                            const std::string& loadedPluginId) mutable {
                        restoreLoadedPluginState(
                            instanceId, error, stateFile, groupIndex, pluginLabel,
                            loadedPluginId, format);
                        if (done)
                            done();
                    };
                    engine_.addPluginToTrack(
                        trackIndex, format, pluginId,
                        [this, trackIndex, format, pluginId, fallbackId, pluginLabel, nodeId,
                         restore = std::move(restore)](
                            int32_t instanceId, int32_t, std::string error) mutable {
                            if (instanceId < 0 && !fallbackId.empty() && fallbackId != pluginId) {
                                std::cerr << "Info: Plugin \"" << pluginLabel
                                          << "\" not found by ID; substituting catalog entry ID " << fallbackId << "." << std::endl;
                                engine_.addPluginToTrack(
                                    trackIndex, format, fallbackId,
                                    [fallbackId, restore = std::move(restore)](
                                        int32_t fallbackInstanceId, int32_t, std::string fallbackError) mutable {
                                        restore(fallbackInstanceId, fallbackError, fallbackId);
                                    },
                                    nodeId);
                                return;
                            }
                            restore(instanceId, error, pluginId);
                        },
                        nodeId);
                });
        }
    }

    // Applies the saved group and opaque state to a plug-in that has just been
    // instantiated during a load. A plug-in that fails here is reported and
    // skipped: one unavailable plug-in must not abort the whole project.
    void TimelineProjectSerializer::restoreLoadedPluginState(
        int32_t instanceId,
        const std::string& instantiationError,
        const std::filesystem::path& stateFile,
        int32_t groupIndex,
        const std::string& pluginLabel,
        const std::string& pluginId,
        const std::string& format) {
        if (!instantiationError.empty()) {
            std::cerr << "Warning: Failed to instantiate plugin " << pluginLabel
                      << " (" << format << ", ID=" << pluginId << "): " << instantiationError << std::endl;
            return;
        }
        if (instanceId < 0)
            return;

        // A saved group assignment overrides the automatically assigned one.
        if (groupIndex >= 0 && groupIndex <= 15)
            engine_.setInstanceGroup(instanceId, static_cast<uint8_t>(groupIndex));
        if (stateFile.empty())
            return;

        auto* instance = engine_.getPluginInstance(instanceId);
        if (!instance) {
            std::cerr << "Warning: Failed to get plugin instance " << instanceId
                      << " while restoring state for " << pluginLabel << std::endl;
            return;
        }
        auto data = sequencer_detail::readPluginStateFile(stateFile);
        if (!data) {
            std::cerr << "Warning: Failed to open state file for plugin "
                      << pluginLabel << ": " << stateFile << std::endl;
            return;
        }
        instance->loadStateSync(*data);
        host_.setLastKnownPluginState(instanceId, std::move(*data));
    }

    void TimelineProjectSerializer::restoreProjectTracks(ProjectLoadRun& run) {
        auto& tracks = run.session->project().tracks();
        for (size_t i = 0; i < tracks.size() && run.error.empty(); ++i) {
            // Restore the track under the identity it was saved with, so that
            // anything keyed by it (ARA persistent IDs, frozen track state)
            // still resolves after a reload.
            host_.stageTrackReferenceId(tracks[i]->referenceId());
            const int32_t trackIndex = engine_.addEmptyTrack();
            host_.stageTrackReferenceId({});
            if (trackIndex < 0) {
                run.error = "Failed to create track";
                return;
            }

            queuePluginLoadsForTrack(run, *tracks[i], trackIndex);

            for (auto& clip : tracks[i]->clips()) {
                if (!clip)
                    continue;
                if (!restoreTrackClip(run, *clip, trackIndex))
                    return;
                run.session->restoreClipExtent(*clip);
            }
        }
    }

    // Recreates one clip on an already-created track. Returns false when the
    // load cannot continue, having set run.error.
    bool TimelineProjectSerializer::restoreTrackClip(
        ProjectLoadRun& run,
        UapmdProjectClipData& clip,
        int32_t trackIndex) {
        // Staged per clip, so a clip that fails to load cannot leak its
        // identity onto the next one.
        host_.stageClipReferenceId(clip.referenceId());

        TimelinePosition position;
        position.samples = static_cast<int64_t>(clip.absolutePositionInSamples());

        const auto file = run.session->clipFile(clip);
        auto* timelineTrack = facade_.tracks()[static_cast<size_t>(trackIndex)];

        if (clip.clipType() != "midi") {
            auto reader = run.session->openAudioClip(
                clip, timelineTrack->channelCount(), host_.sampleRate(), run.error);
            if (!reader)
                return false;
            auto loadResult = host_.addAudioClipToTimelineTrack(
                *timelineTrack, position, std::move(reader), file.string(),
                clip.markers(), clip.audioWarps());
            if (!loadResult.success) {
                run.error = loadResult.error.empty() ? "Failed to load audio clip" : loadResult.error;
                return false;
            }
            run.session->clipLoaded(clip, *timelineTrack, loadResult.clipId);
            return true;
        }

        auto clipInfo = run.session->readMidiClip(clip);
        if (!clipInfo.success) {
            run.error = clipInfo.error;
            return false;
        }

        // A MIDI file mixes musical events with tempo/time-signature meta,
        // which belongs on the master track.
        auto separated = MidiClipReader::separateMasterTrackEvents(std::move(clipInfo));
        auto& musicalClip = separated.musicalClip;
        auto& masterClip = separated.masterTrackClip;

        if (separated.hasMusicalClip()) {
            double clipTempo = musicalClip.tempo_changes.empty()
                ? 120.0 : musicalClip.tempo_changes.front().bpm;
            if (clipTempo <= 0.0)
                clipTempo = 120.0;
            auto loadResult = facade_.addMidiClipToTrack(
                trackIndex, position,
                std::move(musicalClip.ump_data),
                std::move(musicalClip.ump_tick_timestamps),
                musicalClip.tick_resolution,
                clipTempo,
                std::move(musicalClip.tempo_changes),
                std::move(musicalClip.time_signature_changes),
                musicalClip.name.value_or(file.filename().string()),
                clip.nrpnToParameterMapping(),
                separated.hasMasterTrackClip(),
                ProjectMutationOrigin::Load);
            if (!loadResult.success) {
                run.error = loadResult.error.empty() ? "Failed to load MIDI clip" : loadResult.error;
                return false;
            }
            run.session->clipLoaded(clip, *timelineTrack, loadResult.clipId);
            run.session->restoreMidiClipMetadata(clip, musicalClip.name);
        }

        // Only synthesise a master-track clip when the project did not save
        // its own; otherwise the saved one is authoritative.
        if (!run.session->hasMasterTrackClips() && separated.hasMasterTrackClip()) {
            auto masterLoadResult = facade_.addMasterMidiClip(
                position, {}, {},
                masterClip.tick_resolution,
                masterClip.tempo,
                std::move(masterClip.tempo_changes),
                std::move(masterClip.time_signature_changes),
                std::format("{} Meta", file.filename().string()),
                false, "",
                ProjectMutationOrigin::Load);
            if (!masterLoadResult.success) {
                run.error = masterLoadResult.error.empty()
                    ? "Failed to load master track clip" : masterLoadResult.error;
                return false;
            }
            // Anchor the meta clip to the clip it came from, so they move
            // together.
            if (auto referenceId = run.session->loadedReferenceId(clip); !referenceId.empty())
                facade_.masterTimelineTrack()->clipManager().setClipAnchor(
                    masterLoadResult.clipId,
                    TimeReference::fromContainerStart(std::move(referenceId), 0.0),
                    host_.sampleRate());
        }
        return true;
    }

    // The master track carries the project's tempo and time-signature map.
    void TimelineProjectSerializer::restoreMasterTrackClips(ProjectLoadRun& run) {
        auto* masterTrack = run.session->project().masterTrack();
        if (!run.error.empty() || !masterTrack)
            return;
        queuePluginLoadsForTrack(run, *masterTrack, kMasterTrackIndex);
        for (auto& clip : masterTrack->clips()) {
            if (!clip || clip->clipType() != "midi")
                continue;
            host_.stageClipReferenceId(clip->referenceId());
            const auto file = run.session->clipFile(*clip);
            auto clipInfo = run.session->readMidiClip(*clip);
            if (!clipInfo.success)
                continue;
            double clipTempo = clipInfo.tempo_changes.empty()
                ? 120.0 : clipInfo.tempo_changes.front().bpm;
            if (clipTempo <= 0.0)
                clipTempo = 120.0;
            if (!clipInfo.tempo_changes.empty())
                facade_.state().tempo = clipTempo;
            TimelinePosition pos;
            pos.samples = static_cast<int64_t>(clip->absolutePositionInSamples());
            auto masterLoadResult = facade_.addMasterMidiClip(
                pos,
                std::move(clipInfo.ump_data),
                std::move(clipInfo.ump_tick_timestamps),
                clipInfo.tick_resolution,
                clipTempo,
                std::move(clipInfo.tempo_changes),
                std::move(clipInfo.time_signature_changes),
                clipInfo.name.value_or(file.filename().string()),
                false,
                file.string(),
                ProjectMutationOrigin::Load);
            if (!masterLoadResult.success) {
                run.error = masterLoadResult.error.empty()
                    ? "Failed to load master track clip" : masterLoadResult.error;
                return;
            }
            run.session->clipLoaded(*clip, *facade_.masterTimelineTrack(), masterLoadResult.clipId);
            run.session->restoreMidiClipMetadata(*clip, clipInfo.name);
        }
    }

    // Installs what runs once every queued plug-in has finished. This must
    // happen before the sentinel is released, because a plug-in callback that
    // observes the count reaching zero calls it immediately.
    void TimelineProjectSerializer::installLoadCompletion(ProjectLoadRun& run) {
        if (!run.error.empty()) {
            host_.setLoadInProgress(false);
            *run.finish = [callback = std::move(run.callback),
                           error = std::move(run.error)]() mutable {
                callback({false, std::move(error)});
            };
            return;
        }

        // Completion touches the document, so it always runs on the model
        // thread even when the last plug-in finished on another one.
        *run.finish = [this, session = run.session, callback = std::move(run.callback)] {
            runOnMainThread([this, session, callback] { finalizeLoadedProject(*session, callback); });
        };
    }

    // Everything that can only be done once every plug-in exists: graph
    // wiring, mixer state, extension data, and establishing the loaded
    // document as a clean history root.
    void TimelineProjectSerializer::finalizeLoadedProject(
        sequencer_detail::ProjectLoadSession& session,
        const TimelineFacade::ProjectLoadCallback& callback) {
        host_.setLoadInProgress(false);

        auto applyGraphConnections = [this](
            UapmdProjectTrackData* projectTrack, SequencerTrack* sequencerTrack) {
            if (!projectTrack || !sequencerTrack || !projectTrack->graph())
                return;
            materializeProjectGraph(projectTrack, sequencerTrack, engine_.umpBufferSizeInBytes());
        };

        const auto& projectFile = session.projectFile();
        auto& project = session.project();
        auto& tracks = project.tracks();
        auto* masterProjectTrack = project.masterTrack();
        for (size_t i = 0; i < tracks.size() && i < engine_.tracks().size(); ++i)
            applyGraphConnections(tracks[i], engine_.tracks()[i]);
        if (masterProjectTrack)
            applyGraphConnections(masterProjectTrack, engine_.masterTrack());

        std::string projectDataError;
        if (!host_.projectExtensions().loadProjectData(project, projectDataError)) {
            callback({false, std::move(projectDataError)});
            return;
        }

        for (size_t i = 0; i < tracks.size() && i < engine_.tracks().size(); ++i) {
            if (tracks[i] && engine_.tracks()[i]) {
                engine_.tracks()[i]->trackGain(tracks[i]->volume());
                engine_.tracks()[i]->outputPanners(tracks[i]->outputPanners());
                engine_.tracks()[i]->muted(tracks[i]->muted());
                engine_.tracks()[i]->solo(tracks[i]->solo());
            }
        }
        if (masterProjectTrack && engine_.masterTrack()) {
            engine_.masterTrack()->trackGain(masterProjectTrack->volume());
            engine_.masterTrack()->outputPanners(masterProjectTrack->outputPanners());
        }

        ProjectDocumentEvent loadedEvent(
            ProjectDocumentEventKind::ProjectLoaded, "project-loaded");
        loadedEvent.setProjectId(projectFile.string())
            .setFullResyncRecommended(true)
            .setDetail("source.file", projectFile.string());
        host_.emitProjectDocumentEvent(std::move(loadedEvent));
        host_.emitMasterTrackChanged("master-track-content-changed");

        std::string extensionError;
        if (!host_.projectExtensions().loadExtensionData(projectFile, session.projectDirectory(), extensionError)) {
            callback({false, std::move(extensionError)});
            return;
        }
        facade_.commands().history().clear(true);
        host_.notifyTimelineChanged();
        engine_.setMasterTrackMarkers(masterProjectTrack ? masterProjectTrack->markers() : std::vector<ClipMarker>{});
        callback({true, {}});
    }

    // Runs the queued instantiations one at a time. The extra count taken here
    // is released by the last step, so completion cannot fire early.
    void TimelineProjectSerializer::runQueuedPluginLoads(ProjectLoadRun& run) {
        if (!run.error.empty() || run.pluginSteps->empty())
            return;

        run.pendingPlugins->fetch_add(1, std::memory_order_relaxed);
        auto nextIndex = std::make_shared<size_t>(0);
        auto runNext = std::make_shared<std::function<void()>>();
        *runNext = [steps = run.pluginSteps, nextIndex, runNext,
                    pending = run.pendingPlugins, finish = run.finish]() mutable {
            if (*nextIndex >= steps->size()) {
                if (pending->fetch_sub(1, std::memory_order_acq_rel) == 1)
                    (*finish)();
                return;
            }
            auto step = (*steps)[(*nextIndex)++];
            step([runNext]() mutable {
                // Posted rather than run from here: a plug-in can complete inline, and the
                // whole load would then be one uninterrupted task on the main thread, which
                // could not draw or take input until the last plug-in is done.
                remidy::EventLoop::enqueueTaskOnMainThread([runNext]() mutable {
                    (*runNext)();
                });
            });
        };
        (*runNext)();
    }

    bool TimelineProjectSerializer::materializeProjectGraph(
            UapmdProjectTrackData* projectTrack,
            SequencerTrack* sequencerTrack,
            size_t eventBufferSizeInBytes) {
                if (!projectTrack || !sequencerTrack || !projectTrack->graph())
            return true;

        auto* provider = facade_.audioGraphProviderRegistry().get(projectTrack->graph()->graphType());
        if (!provider)
            return false;

        int32_t trackIndex = -1;
        if (engine_.masterTrack() == sequencerTrack)
            trackIndex = kMasterTrackIndex;
        else {
            auto tracks = engine_.tracks();
            for (int32_t i = 0; i < static_cast<int32_t>(tracks.size()); ++i) {
                if (tracks[static_cast<size_t>(i)] == sequencerTrack) {
                    trackIndex = i;
                    break;
                }
            }
        }

        if (trackIndex == -1)
            return false;
        if (!host_.applyLoadedTrackGraphType(trackIndex, provider->id(), eventBufferSizeInBytes))
            return false;
        return provider->deserializeRuntimeGraph(
            projectTrack->graph(), sequencerTrack->graph(), sequencerTrack->orderedInstanceIds());
    }

    bool TimelineProjectSerializer::saveProjectGraph(
            UapmdProjectTrackData* projectTrack,
            SequencerTrack* sequencerTrack,
            const std::filesystem::path& projectDir,
            const std::filesystem::path& graphDir,
            const std::string& scopeLabel,
            std::string& error) {
        if (!projectTrack || !sequencerTrack)
            return true;
        if (!sequencerTrack->unresolvedGraphPayload().empty())
            return sequencer_detail::writeUnresolvedProjectGraph(
                *projectTrack, sequencerTrack->unresolvedGraphType(), sequencerTrack->unresolvedGraphPayload(),
                projectDir, graphDir, scopeLabel, error);
        const auto* snapshot = pendingPluginReloadGraph(engine_, *sequencerTrack);
        return sequencer_detail::writeProjectTrackGraph(
            *projectTrack, facade_.audioGraphProviderRegistry().get(sequencerTrack->graph()),
            snapshot ? snapshot->data.get() : projectTrack->graph(),
            projectDir, graphDir, scopeLabel, error);
    }

} // namespace uapmd::timeline_detail
