#pragma once

#include <atomic>
#include <format>
#if UAPMD_HAS_JSFX
#include "uapmd-format-jsfx/uapmd-format-jsfx.hpp"
#endif
#include <filesystem>
#include <thread>
#include <string>
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <tuple>
#include <set>
#include <mutex>
#include <memory>
#undef None
#undef PropertyNotify
#include <uapmd-plugin-hosting/uapmd-plugin-hosting.hpp>
#include <uapmd-midi-service/uapmd-midi-service.hpp>
#include <uapmd-data/uapmd-data.hpp>
#include <uapmd-engine/uapmd-engine.hpp>
#include <uapmd-addin-core/uapmd-addin-core.hpp>
#include <uapmd-file/IDocumentProvider.hpp>

namespace uapmd_app {
    struct ScopedTempDir;
    // Forward declarations
    class AppModel;
    class VirtualMidiDevicesAddin;
    void registerVirtualMidiDevicesAddin();
    struct PianoRollSession;
    struct PianoRollClipSnapshot;

    class TransportController {
        AppModel* appModel_;
        uapmd::RealtimeSequencer* sequencer_;
        bool isPlaying_ = false;
        bool isPaused_ = false;
        bool isRecording_ = false;
        float volume_ = 0.8f;

    public:
        explicit TransportController(AppModel* appModel, uapmd::RealtimeSequencer* sequencer);

        // State getters
        bool isPlaying() const;
        bool isPaused() const { return isPaused_; }
        bool isRecording() const { return isRecording_; }
        float volume() const { return volume_; }

        // State setters
        void setVolume(float volume) { volume_ = volume; }

        // Transport control methods
        void play();
        void stop();
        void pause();
        void resume();
        void jump(double positionSeconds);
        void record();

        // Sample-accurate looping; the region is session state, not saved with the project.
        void setLoop(double startSeconds, double endSeconds);
        // Turns looping on or off, keeping the region; on does nothing without a region.
        void setLooping(bool enabled);
        bool isLooping() const;
        double loopStartSeconds() const;
        double loopEndSeconds() const;
    };

    class AppModel : uapmd_midi_service::MidiIOManagerFeature, public uapmd_addin::ProjectAudioRenderer {
        friend class VirtualMidiDevicesAddin;
        // Installed by the addin; invoked after per-instance configuration is applied.
        std::function<void(int32_t)> register_virtual_midi_device_;
        bool auto_create_virtual_midi_devices_{false};
        std::shared_ptr<uapmd_midi_service::MidiIOFeature> createMidiIOFeature(
            std::string apiName, std::string deviceName, std::string manufacturer, std::string version) override;

    public:
        struct MidiClipUmpEvent {
            int32_t event_index{};
            uint64_t tick{};
            std::vector<uint32_t> words;
        };

        struct MidiClipUmpEvents {
            uint32_t tick_resolution{};
            double bpm{};
            std::vector<MidiClipUmpEvent> events;
        };

        enum class PluginScanRequest {
            InProcess,
            RemoteProcess
        };

        // Plugin instance metadata
        struct PluginInstanceState {
            std::string pluginName;
            std::string pluginFormat;
            std::string pluginId;
            std::string statusMessage;
            bool instantiating = true;
            bool hasError = false;
            int32_t instanceId = -1;
        };

        // Device state containing MIDI device and associated plugin instances
        struct DeviceState {
            std::mutex mutex;
            std::shared_ptr<uapmd_midi_service::UapmdFunctionBlock> device;
            std::string label;
            std::string apiName;
            std::string statusMessage;
            bool running = false;
            bool instantiating = false;
            bool hasError = false;
            std::unordered_map<int32_t, PluginInstanceState> pluginInstances;
        };

        // Device entry wrapper for container management
        struct DeviceEntry {
            int id;
            std::shared_ptr<DeviceState> state;
        };

        struct PluginInstanceConfig;
        struct PluginInstanceResult;

        struct TrackLayoutChange {
            enum class Type {
                Added,
                Removed,
                Cleared
            };

            Type type{Type::Added};
            int32_t trackIndex{-1};
        };

        struct TimelineClipTarget {
            int32_t track_index{-1};
            int32_t clip_id{-1};
        };

        struct TimelineClipboardClip {
            uapmd::ProjectClipFragment fragment;
            int32_t track_offset{0};
            std::string source_track_reference;
            int32_t source_track_index{-1};
            double time_offset{0.0};
        };

        struct SlowScanProgressState {
            bool running{false};
            uint32_t processedBundles{0};
            uint32_t totalBundles{0};
            std::string currentBundle;
        };

    private:
        struct PluginStateChangeDispatch {
            std::mutex mutex;
            AppModel* app_model{nullptr};
        };

        // FIXME: currently there is little to no chance of changing this size at runtime, so we should probably remove this
        //  and define some system global constant somewhere in the core.
        size_t ump_buffer_size_in_bytes_;
        uapmd::RealtimeSequencer sequencer_;
        std::unique_ptr<uapmd_plugin_hosting::PluginScanTool> pluginScanTool_;
#if UAPMD_HAS_JSFX
        // JSFX is an application-provided plugin format rather than one uapmd-plugin-hosting
        // knows about, so the application owns it and has to outlive every plugin host it
        // was registered with. It is declared before anything that scans or instantiates.
        std::unique_ptr<uapmd_jsfx::JsfxPluginFormat> jsfxPluginFormat_;
#endif
        std::unique_ptr<TransportController> transportController_;
        std::atomic<bool> isScanning_{false};
        std::atomic<bool> audioEngineEnabled_{false};
        // Muted shutdown drain for the audio engine switch (see setAudioEngineEnabled).
        std::thread audioShutdownThread_{};
        std::atomic<bool> audioShutdownCancel_{false};
        // Read by the scan worker, so atomic.
        std::atomic<bool> shutting_down_{false};
        bool pluginsProcessingStopped_{false}; // main-thread only
        bool renderProcessingActive_{false}; // main-thread only; defers engine switch changes
        struct ReloadMidiDevice {
            std::string label;
            std::string api;
            bool enabled{};
        };
        std::unordered_map<int32_t, ReloadMidiDevice> reload_midi_devices_;
        std::atomic<bool> initialPluginScanStarted_{false};
        mutable std::mutex devicesMutex_;
        std::vector<DeviceEntry> devices_;
        int32_t nextDeviceId_ = 1;

        int32_t sample_rate_;
        uint32_t audio_buffer_size_;
        bool auto_buffer_size_enabled_{false};
        std::unique_ptr<uapmd::IDocumentProvider> documentProvider_;
        int32_t next_source_node_id_ = 1;  // Used only by addDeviceInputToTrack
        std::set<int32_t> hidden_tracks_;
        std::optional<std::pair<int32_t, int32_t>> selected_midi_clip_;
        std::vector<TimelineClipboardClip> timeline_clipboard_;
        std::map<std::pair<int32_t, int32_t>, std::shared_ptr<PianoRollSession>> piano_roll_sessions_;
        std::optional<std::tuple<int32_t, int32_t, uint64_t>> last_piano_roll_edit_source_;
        std::shared_ptr<PluginStateChangeDispatch> plugin_state_change_dispatch_{
            std::make_shared<PluginStateChangeDispatch>()};
        remidy::EventListenerId plugin_state_change_listener_id_{0};
        std::atomic<uint64_t> plugin_state_revision_{0};
        bool project_load_in_progress_{false};
        std::unique_ptr<ScopedTempDir> activeProjectTempDir_;
        std::vector<std::unique_ptr<ScopedTempDir>> retiredProjectTempDirs_;
        SlowScanProgressState slowScanProgress_{};
        mutable std::mutex slowScanMutex_;
        std::atomic<bool> scanCancelRequested_{false};
        bool uiReady_{false};
        bool persistentStorageReady_{false};
        mutable std::mutex startupScanMutex_;
        mutable std::mutex scanMetricsMutex_;
        std::unordered_map<std::string, double> lastScanBundleDurations_;
        // Plugin scanning and the fast catalog refresh run on this worker, one at a time
        // (isScanning_ guards that). It stays joinable so that stopPluginScanning() can
        // wait for it: a detached one would outlive the model it scans for.
        std::thread scan_worker_{};
        std::mutex scan_worker_mutex_;
        std::atomic<bool> scan_worker_running_{false};


        // Audio processing callback (called by SequencerEngine)
        void notifyTrackLayoutChanged(const TrackLayoutChange& change);
        PluginInstanceResult registerPluginInstanceInternal(int32_t instanceId,
                                                            const std::optional<PluginInstanceConfig>& configOverride);
        void forgetRemovedPluginInstance(int32_t instanceId);
        std::unordered_set<int32_t> currentPluginInstanceIds() const;
        void reconcileAfterHistoryMutation(
            const std::unordered_set<int32_t>& previousPluginInstanceIds);
        void maybeStartInitialPluginScan();
        bool pauseTransportForPluginMutation();
        void resumeTransportAfterPluginMutation(bool resumeTransport);
        void joinAudioShutdownWorker();
        void startScanWorker(std::function<void()> work);
        void completeAudioEngineShutdown();
        void handlePluginStateChange(int32_t instanceId);

    public:
        static void instantiate();
        static AppModel& instance();
        static void cleanupInstance();
        AppModel(size_t audioBufferSizeInFrames, size_t umpBufferSizeInBytes, int32_t sampleRate, uapmd::DeviceIODispatcher* dispatcher);
        ~AppModel() override;

        uapmd::RealtimeSequencer& sequencer() { return sequencer_; }
        std::shared_ptr<PianoRollSession> openPianoRollSession(int32_t trackIndex, int32_t clipId);
        PianoRollSession* findPianoRollSession(int32_t trackIndex, int32_t clipId);
        void closePianoRollSession(int32_t trackIndex, int32_t clipId);
        PianoRollClipSnapshot pianoRollClipSnapshot(int32_t trackIndex,
                                                     const uapmd::ClipData& clip,
                                                     double fallbackDurationSeconds);
        void recordPianoRollCommitSource(int32_t trackIndex, int32_t clipId);
        bool pianoRollSourceMatchesLastEdit();
        void clearPianoRollCommitSource() { last_piano_roll_edit_source_.reset(); }
        bool isTimelineClipSelected(int32_t trackIndex, int32_t clipId);
        bool selectTimelineMidiClip(int32_t trackIndex, int32_t clipId);
        std::optional<std::pair<int32_t, int32_t>> selectedTimelineMidiClip() const {
            return selected_midi_clip_;
        }
        std::vector<TimelineClipTarget> selectedTimelineClips();
        void selectTimelineClips(const std::vector<TimelineClipTarget>& clips, bool additive, bool toggle);
        void clearTimelineClipSelection();
        const std::vector<TimelineClipboardClip>& timelineClipboard() const { return timeline_clipboard_; }
        void clearTimelineClipboard() { timeline_clipboard_.clear(); }
        bool copySelectedTimelineClips(std::string& error);
        bool deleteSelectedTimelineClips(bool cut, std::string& error,
                                         std::vector<int32_t>& changedTracks);
        std::vector<int32_t> timelinePasteDestinations(int32_t trackIndex, bool originalTracks,
                                                       std::string& error);
        bool pasteTimelineClips(int32_t trackIndex, double positionSeconds, bool originalTracks,
                                std::vector<TimelineClipTarget>& pasted, std::string& error);
        std::vector<uapmd::MidiPortInfo> getMidiInputPorts() const;
        std::vector<uapmd::MidiPortInfo> getMidiOutputPorts() const;
        uapmd_plugin_hosting::PluginScanTool& pluginScanTool() { return *pluginScanTool_; }
        const uapmd_plugin_hosting::PluginScanTool& pluginScanTool() const { return *pluginScanTool_; }
        TransportController& transport() { return *transportController_; }
        uapmd::IDocumentProvider* documentProvider();
#if UAPMD_HAS_JSFX
        // The JSFX format this model registered, so that the UI can edit its search paths.
        // Null only if JSFX failed to construct.
        uapmd_jsfx::JsfxPluginFormat* jsfxPluginFormat() { return jsfxPluginFormat_.get(); }
#endif
        bool isScanning() const { return isScanning_; }
        bool isAudioEngineEnabled() const { return audioEngineEnabled_.load(std::memory_order_acquire) && sequencer_.engine()->audioWorkers().fault() == uapmd::AudioWorkerFault::None; }
        void setAudioEngineEnabled(bool enabled);
        bool isReloadingPlugins() const { return sequencer_.engine()->isReloadingPlugins(); }
        void reloadAllPlugins(std::function<void(std::string)> completed);
        void shutdownAudioEngine();
        void toggleAudioEngine();
        void updateAudioDeviceSettings(int32_t sampleRate, uint32_t bufferSize);
        void setAutoBufferSizeEnabled(bool enabled);
        bool autoBufferSizeEnabled() const { return auto_buffer_size_enabled_; }
        void cancelPluginScanning();
        // Cancels a scan in progress and waits until its worker has finished. Main thread
        // only: scanning can wait on tasks it queued there, so those are processed while
        // waiting. Call it before tearing down anything the scan's completion callbacks
        // reach; the destructor calls it too, as a last resort.
        void stopPluginScanning();
        std::string generateScanReport();
        void notifyUiReady();
        void notifyPersistentStorageReady();
        bool ensureTrackUsesEditorGraph(int32_t trackIndex);
        bool revertTrackToSimpleGraph(int32_t trackIndex);
        bool getTrackGraphConnections(int32_t trackIndex, std::vector<uapmd_graph::AudioPluginGraphConnection>& connections, std::string& error) const;
        bool connectTrackGraph(int32_t trackIndex, const uapmd_graph::AudioPluginGraphConnection& connection, std::string& error);
        bool disconnectTrackGraphConnection(int32_t trackIndex, int64_t connectionId, std::string& error);
        void markPluginInstanceTrackDirty(int32_t instanceId);

        using HistoryMutationCallback = std::function<void(std::string error)>;
        uapmd::ProjectUndoState historyState() const;
        void undo(HistoryMutationCallback callback);
        void redo(HistoryMutationCallback callback);

        std::vector<std::function<void(bool success, std::string error)>> scanningCompleted{};
        std::vector<std::function<void(const std::string& reportText)>> scanReportReady{};

        // Configuration for creating a plugin instance with virtual MIDI device
        struct PluginInstanceConfig {
            std::string apiName = "default";
            std::string deviceName;  // Empty = auto-generate from plugin name
            std::string manufacturer = "UAPMD Project";
            std::string version = "0.1";
            std::filesystem::path stateFile;
        };

        // Result from plugin instance creation
        struct PluginInstanceResult {
            int32_t instanceId = -1;
            std::shared_ptr<uapmd_midi_service::UapmdFunctionBlock> device;
            std::string pluginName;
            std::string error;
        };

        // Global callback registry - called whenever ANY instance is created (GUI or script)
        std::vector<std::function<void(const PluginInstanceResult&)>> instanceCreated{};

        // Global callback registry - called whenever ANY instance is removed (GUI or script)
        std::vector<std::function<void(int32_t instanceId)>> instanceRemoved{};

        // Result from device enable/disable operations
        struct DeviceStateResult {
            int32_t instanceId = -1;
            bool success = false;
            bool running = false;
            std::string statusMessage;
            std::string error;
        };

        // Global callback registry - called whenever a device is enabled
        std::vector<std::function<void(const DeviceStateResult&)>> enableDeviceCompleted{};

        // Global callback registry - called whenever a device is disabled
        std::vector<std::function<void(const DeviceStateResult&)>> disableDeviceCompleted{};

        // Track layout change notifications
        std::vector<std::function<void(const TrackLayoutChange&)>> trackLayoutChanged{};

        // Fired after a project finishes loading successfully, regardless of how the load was
        // initiated (GUI menu action or scripted via loadProjectFromResolvedPath directly) --
        // see loadProjectFromResolvedPath.
        std::vector<std::function<void()>> projectLoaded{};

        // Create plugin instance with virtual MIDI device
        // Notifies all registered callbacks when complete
        // Optional completionCallback is called after successful creation, before global callbacks
        void createPluginInstanceAsync(const std::string& format,
                                       const std::string& pluginId,
                                       int32_t trackIndex,
                                       const PluginInstanceConfig& config,
                                       std::function<void(const PluginInstanceResult&)> completionCallback = nullptr);

        // Remove plugin instance and its virtual MIDI device
        // Notifies all registered callbacks when complete
        void removePluginInstance(int32_t instanceId);

        // Applies on the main thread, stopping and restarting DSP as needed.
        // A render owns its temporary modes until it completes or is canceled.
        bool setAudioProcessingMode(int32_t instanceId,
                                    uapmd_plugin_hosting::AudioProcessingMode mode,
                                    std::string& error);

        // Enable virtual MIDI device for an instance
        // Notifies all registered callbacks when complete
        void enableUmpDevice(int32_t instanceId, const std::string& deviceName);
        bool virtualMidiDevicesEnabled() const { return static_cast<bool>(register_virtual_midi_device_); }
        bool autoCreateVirtualMidiDevices() const { return auto_create_virtual_midi_devices_; }
        // Applies to subsequent registrations; existing devices are unchanged.
        void setAutoCreateVirtualMidiDevices(bool enabled) { auto_create_virtual_midi_devices_ = enabled; }
        std::function<void()> showVirtualMidiDevices;

        // Disable virtual MIDI device for an instance
        // Notifies all registered callbacks when complete
        void disableUmpDevice(int32_t instanceId);

        // Query device state for display
        std::vector<DeviceEntry> getDevices() const;
        std::optional<std::shared_ptr<DeviceState>> getDeviceForInstance(int32_t instanceId) const;

        // Update device label from GUI
        void updateDeviceLabel(int32_t instanceId, const std::string& label);

        // Result from UI show/hide operations
        struct UIStateResult {
            int32_t instanceId = -1;
            bool success = false;
            bool visible = false;
            bool wasCreated = false;  // True if createUI() was called
            void* uiHandle = nullptr;  // UI window handle from createUI()
            std::string error;
        };

        // Global callback registry - called when a plugin UI is shown
        std::vector<std::function<void(const UIStateResult&)>> uiShown{};

        // Global callback registry - called when a plugin UI is hidden
        std::vector<std::function<void(const UIStateResult&)>> uiHidden{};

        // Global callback registry - called when user requests to show UI (from scripts)
        // MainWindow should handle this by preparing window and calling showPluginUI()
        std::vector<std::function<void(int32_t instanceId)>> uiShowRequested{};
        std::vector<std::function<void(int32_t instanceId)>> instanceDetailsShowRequested{};
        std::vector<std::function<void(int32_t trackIndex)>> trackGraphShowRequested{};

        // Request to show plugin UI (from scripts) - triggers uiShowRequested callbacks
        void requestShowPluginUI(int32_t instanceId);
        void requestShowInstanceDetails(int32_t instanceId);
        void requestShowTrackGraph(int32_t trackIndex);

        // Show plugin UI - creates (if needsCreate) and shows the UI
        // Notifies all registered callbacks when complete
        void showPluginUI(int32_t instanceId, bool needsCreate, bool isFloating, void* parentHandle, std::function<bool(uint32_t, uint32_t)> resizeHandler);

        // Hide plugin UI
        // Notifies all registered callbacks when complete
        void hidePluginUI(int32_t instanceId);

        void performPluginScanning(bool forceRescan = false,
                                   PluginScanRequest request = PluginScanRequest::InProcess,
                                   double remoteTimeoutSeconds = 0.0,
                                   bool requireFastScanning = false);
#if UAPMD_HAS_JSFX
        // Re-reads every JSFX folder the user registered and rebuilds its mirror, so
        // that effects they have added to one since the last look become available.
        //
        // The reading is the platform's, so this is asynchronous and the completion
        // arrives on the thread the document provider dispatches to -- the UI thread.
        // Callers on any other thread must not assume otherwise. It completes
        // immediately when no folder is registered, which is every desktop install.
        void syncJsfxRegisteredFolders(std::function<void(uint32_t filesWritten,
                                                          std::string error)> completed);
#endif

        // Rebuilds the catalog entries of the formats that scan by reading files rather
        // than by loading them, JSFX among them. It is what a change to where those
        // formats look needs: a full rescan would also re-enumerate every plugin bundle,
        // and merging alone would keep effects that have just been taken away.
        // `completed` runs on the main thread once the catalog is rebuilt, for callers
        // that told the user something was happening and have to say when it stopped.
        // Its argument is why re-reading a registered folder failed, empty when nothing
        // did: an unreadable folder otherwise shows up only as effects that never
        // appear.
        void refreshFastScannedPlugins(std::function<void(std::string error)> completed = {});

    private:
        // The scanning half of refreshFastScannedPlugins, after any folder sync.
        void startFastCatalogRefresh(std::function<void(std::string error)> completed,
                                    std::string syncError);
#if UAPMD_HAS_JSFX
        // The body of syncJsfxRegisteredFolders, running on its own thread.
        void syncJsfxRegisteredFoldersOnThisThread(
                std::vector<uapmd_jsfx::JsfxRegisteredFolder> folders,
                std::function<void(uint32_t, std::string)> completed);
#endif

    public:
        SlowScanProgressState slowScanProgress() const;
        std::vector<uapmd_plugin_hosting::BlocklistEntry> pluginBlocklist() const;
        bool unblockPluginFromBlocklist(const std::string& entryId);
        void clearPluginBlocklist();
        std::string lastPluginScanError() const;
        uint8_t getInstanceGroup(int32_t instanceId) const;
        bool setInstanceGroup(int32_t instanceId, uint8_t group);

        // Plugin state save/load operations
        // These handle the file I/O and plugin state manipulation, but not UI dialogs
        struct PluginStateResult {
            int32_t instanceId = -1;
            bool success = false;
            std::string error;
            std::string filepath;  // Path that was used for save/load
        };
        using PluginStateCallback = std::function<void(PluginStateResult)>;

        // Load plugin state from a file.
        void loadPluginState(
            int32_t instanceId,
            const std::string& filepath,
            PluginStateCallback callback,
            uapmd::ProjectMutationOrigin origin = uapmd::ProjectMutationOrigin::User);
        void loadPluginState(
            int32_t instanceId,
            uapmd::DocumentHandle handle,
            PluginStateCallback callback,
            uapmd::ProjectMutationOrigin origin = uapmd::ProjectMutationOrigin::User);
        // OBSOLETE: use `loadPluginState()` with callback instead.
        PluginStateResult loadPluginStateSync(
            int32_t instanceId,
            const std::string& filepath,
            uapmd::ProjectMutationOrigin origin = uapmd::ProjectMutationOrigin::User);

        // Save plugin state to a file.
        void savePluginState(int32_t instanceId, const std::string& filepath, PluginStateCallback callback);
        void savePluginState(int32_t instanceId, uapmd::DocumentHandle handle, PluginStateCallback callback);
        // OBSOLETE: use `savePluginState()` with callback instead.
        PluginStateResult savePluginStateSync(int32_t instanceId, const std::string& filepath);

        // Timeline access
        uapmd::TimelineState& timeline() { return sequencer_.engine()->timeline().state(); }
        // The project's tempo curve, as the engine derived it from the master track. The app
        // reads this rather than assembling its own from the snapshot's points, so display and
        // playback can never be working from different tempo maps.
        const uapmd::TempoMap& masterTempoMap() const {
            return const_cast<AppModel*>(this)->sequencer_.engine()->timeline().masterTempoMap();
        }
        const uapmd::TimelineState& timeline() const { return const_cast<AppModel*>(this)->sequencer_.engine()->timeline().state(); }

        // Clip management
        struct ClipAddResult {
            int32_t clipId = -1;
            int32_t sourceNodeId = -1;
            bool success = false;
            std::string error;
        };

        ClipAddResult addClipToTrack(
            int32_t trackIndex,
            const uapmd::TimelinePosition& position,
            std::unique_ptr<uapmd::AudioFileReader> reader,
            const std::string& filepath = ""
        );

        ClipAddResult addMidiClipToTrack(
            int32_t trackIndex,
            const uapmd::TimelinePosition& position,
            const std::string& filepath
        );

        // Add MIDI clip with pre-converted UMP data (for multi-track SMF import)
        ClipAddResult addMidiClipToTrack(
            int32_t trackIndex,
            const uapmd::TimelinePosition& position,
            std::vector<uapmd_ump_t> umpEvents,
            std::vector<uint64_t> umpTickTimestamps,
            uint32_t tickResolution,
            double clipTempo,
            std::vector<uapmd::MidiTempoChange> tempoChanges,
            std::vector<uapmd::MidiTimeSignatureChange> timeSignatureChanges,
            const std::string& clipName = "",
            bool needsFileSave = false
        );

        ClipAddResult addMasterMidiClip(
            const uapmd::TimelinePosition& position,
            std::vector<uapmd_ump_t> umpEvents,
            std::vector<uint64_t> umpTickTimestamps,
            uint32_t tickResolution,
            double clipTempo,
            std::vector<uapmd::MidiTempoChange> tempoChanges,
            std::vector<uapmd::MidiTimeSignatureChange> timeSignatureChanges,
            const std::string& clipName = "",
            bool needsFileSave = false,
            const std::string& filepath = ""
        );

        bool removeClipFromTrack(int32_t trackIndex, int32_t clipId);

        // UMP-level clip editing
        MidiClipUmpEvents getMidiClipUmpEvents(int32_t trackIndex, int32_t clipId);
        bool addUmpEventToClip(int32_t trackIndex, int32_t clipId,
                               uint64_t tick, std::vector<uint32_t> words,
                               std::string& error);
        bool removeUmpEventFromClip(int32_t trackIndex, int32_t clipId,
                                    int32_t eventIndex, std::string& error);
        bool getClipAudioEvents(int32_t trackIndex, int32_t clipId,
                                std::vector<uapmd::ClipMarker>& markers,
                                std::vector<uapmd::AudioWarpPoint>& audioWarps,
                                std::string& error) const;
        bool setClipAudioEvents(int32_t trackIndex, int32_t clipId,
                                std::vector<uapmd::ClipMarker> markers,
                                std::vector<uapmd::AudioWarpPoint> audioWarps,
                                std::string& error);
        bool setMasterTrackMarkersWithValidation(
            std::vector<uapmd::ClipMarker> markers,
            std::string& error,
            uapmd::ProjectMutationOrigin origin = uapmd::ProjectMutationOrigin::User);
        ClipAddResult createEmptyMidiClip(int32_t trackIndex,
                                          int64_t positionSamples = 0,
                                          uint32_t tickResolution = 480,
                                          double bpm = 120.0);

        struct MidiTracksImportResult {
            struct TrackResult {
                int32_t trackIndex{-1};
                std::string clipName;
                bool success{false};
                std::string error;
            };
            bool success{false};
            std::string error;
            std::vector<std::string> warnings;
            std::vector<TrackResult> importedTracks;
        };
        // Imports a (possibly multi-track) SMF file, creating one new track per SMF track and,
        // for each source track that carries its own tempo/time-signature data, a master-track
        // clip anchored to that track's clip so they move together.
        using MidiTracksImportCallback = std::function<void(MidiTracksImportResult)>;
        void importMidiTracksFromFile(
            const std::string& filepath,
            MidiTracksImportCallback callback);

        // Device input routing
        int32_t addDeviceInputToTrack(
            int32_t trackIndex,
            const std::vector<uint32_t>& channelIndices
        );

        // Timeline tracks access
        std::vector<uapmd::TimelineTrack*> getTimelineTracks();
        uapmd::TimelineTrack* getMasterTimelineTrack();
        size_t trackCount() const { return sequencer_.engine()->tracks().size(); }

        // Track management
        // Model-thread operations for regular tracks. Views read these values
        // on refresh, including after undo/redo and project replacement.
        bool isTrackMuted(int32_t trackIndex) const;
        bool isTrackSolo(int32_t trackIndex) const;
        bool setTrackMuted(int32_t trackIndex, bool muted);
        // Changes only this track's solo state; other soloed tracks stay soloed.
        bool setTrackSolo(int32_t trackIndex, bool solo);
        using TrackMutationCallback = std::function<void(int32_t trackIndex, std::string error)>;
        using TrackClearCallback = std::function<void(std::string error)>;
        void addTrack(TrackMutationCallback callback);
        void removeTrack(int32_t trackIndex, TrackMutationCallback callback);
        void removeAllTracks(TrackClearCallback callback);
        bool isTrackHidden(int32_t trackIndex) const { return hidden_tracks_.contains(trackIndex); }

        // Sample rate access
        int32_t sampleRate() const { return sample_rate_; }

        struct ProjectResult {
            bool success{false};
            std::string error;
        };
        using ProjectSaveCallback = std::function<void(ProjectResult)>;

        void saveProject(const std::filesystem::path& file, ProjectSaveCallback callback);
        // OBSOLETE: use `saveProject()` with callback instead.
        ProjectResult saveProjectSync(const std::filesystem::path& file);
        void loadProject(const std::filesystem::path& file, std::function<void(ProjectResult)> callback);
        // Discards the current project and starts an empty one. Whether
        // unsaved changes may be discarded is the caller's decision: this
        // asks nothing and always replaces.
        void newProject(std::function<void(ProjectResult)> callback);
        void saveProjectToDocument(uapmd::DocumentHandle handle, uapmd::IDocumentProvider::WriteCallback callback);
        // Private recovery documents own their media; a subsequent user save must bundle it.
        void loadProjectFromResolvedPath(const std::filesystem::path& file, std::function<void(ProjectResult)> callback,
                                         bool bundleMediaOnSave = false);
        uint64_t pluginStateRevision() const { return plugin_state_revision_.load(std::memory_order_relaxed); }
        // Loads the project behind a document picked from documentProvider(), as the GUI's
        // Load Project does: resolves the handle, keeps the audio engine off for the load
        // and turns it back on afterwards if it was on.
        void loadProjectFromDocument(uapmd::DocumentHandle handle, std::function<void(ProjectResult)> callback);

        struct MasterTrackSnapshot {
            struct TempoPoint {
                double timeSeconds{0.0};
                uint64_t tickPosition{0};
                double bpm{0.0};
            };
            struct TimeSignaturePoint {
                double timeSeconds{0.0};
                uint64_t tickPosition{0};
                uapmd::MidiTimeSignatureChange signature{};
            };

            std::vector<TempoPoint> tempoPoints;
            std::vector<TimeSignaturePoint> timeSignaturePoints;
            double maxTimeSeconds{0.0};
            bool empty() const {
                return tempoPoints.empty() && timeSignaturePoints.empty();
            }
        };

        MasterTrackSnapshot buildMasterTrackSnapshot();

        struct TimelineContentBounds {
            bool hasContent{false};
            double startSeconds{0.0};
            double endSeconds{0.0};
            double durationSeconds{0.0};
        };

        TimelineContentBounds timelineContentBounds() const;

        struct RenderToFileSettings {
            std::filesystem::path outputPath;
            std::optional<uapmd::DocumentHandle> outputHandle;
            double startSeconds{0.0};
            std::optional<double> endSeconds;
            bool useContentFallback{false};
            bool contentBoundsValid{false};
            double contentStartSeconds{0.0};
            double contentEndSeconds{0.0};
            double tailSeconds{2.0};
            bool enableSilenceStop{false};
            double silenceDurationSeconds{5.0};
            double silenceThresholdDb{-80.0};
            uapmd::OfflineInfiniteTailPolicy infiniteTailPolicy{uapmd::OfflineInfiniteTailPolicy::USE_GUARD_AND_SILENCE_STOP};
        };

        struct RenderToFileStatus {
            bool running{false};
            bool completed{false};
            bool success{false};
            double progress{0.0};
            double renderedSeconds{0.0};
            std::string message;
            std::filesystem::path outputPath;
        };

        bool startRenderToFile(const RenderToFileSettings& settings);
        std::shared_ptr<ProjectAudioRenderer::Job> renderProjectAudio() override;
        void cancelRenderToFile();
        RenderToFileStatus getRenderToFileStatus() const;
        void clearCompletedRenderStatus();

    private:
        struct RenderJobState : ProjectAudioRenderer::Job {
            std::unique_ptr<ScopedTempDir> mix_directory;
        };

        bool startRenderJob(const RenderToFileSettings& settings, const std::shared_ptr<RenderJobState>& job);
        void runRenderToFile(RenderToFileSettings settings, std::shared_ptr<RenderJobState> job);

        // The two halves every project replacement shares: destroying what the
        // outgoing project instantiated, and rebuilding this model's view of
        // whatever the timeline holds afterwards.
        void tearDownProjectInstances();
        void resyncAfterProjectReplacement();

        mutable std::mutex renderStatusMutex_;
        RenderToFileStatus renderStatus_;
        mutable std::mutex renderJobMutex_;
        std::shared_ptr<RenderJobState> activeRenderJob_;
    };
}
