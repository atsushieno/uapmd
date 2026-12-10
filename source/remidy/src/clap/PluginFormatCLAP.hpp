#pragma once

#include "clap/factory/plugin-factory.h"
#include "clap/plugin.h"
#include "clap/helpers/event-list.hh"
#include "clap/helpers/plugin-proxy.hh"
#include "clap/helpers/plugin-proxy.hxx"
#include <array>
#include <optional>
#include <unordered_map>
#include <functional>
#include <memory>
#include "CLAPHelper.hpp"

#include "clap/ext/render.h"
#include "remidy/remidy.hpp"
#include "remidy/detail/queued-state-operations.hpp"
#include "HostClasses.hpp"
#include "../GenericAudioBuses.hpp"
#ifdef UAPMD_HAS_ARA
#include <uapmd-ara/ara-plugin-instance-handles.hpp>
#endif

namespace remidy {
    // Type alias for CLAP plugin proxy with same settings as host
    using CLAPPluginProxy = clap::helpers::PluginProxy<
        clap::helpers::MisbehaviourHandler::Ignore,
        clap::helpers::CheckingLevel::Maximal
    >;

    class PluginFormatCLAPImpl;

    class PluginScannerCLAP : public FileOrUrlBasedPluginScanning {
        void scanAllAvailablePluginsInPath(std::filesystem::path path, bool requireFastScanning);
        void scanAllAvailablePluginsFromLibrary(std::filesystem::path clapDir, std::vector<PluginCatalogEntry>& entries);

        PluginFormatCLAPImpl* impl{};
        std::vector<std::filesystem::path> pendingSlowBundles_{};

    public:
        explicit PluginScannerCLAP(PluginFormatCLAPImpl* impl)
            : impl(impl) {
        }
        bool scanningMayBeSlow() override { return true; }
        bool usePluginSearchPaths() override;
        std::vector<std::filesystem::path>& getDefaultSearchPaths() override;
        ScanningStrategyValue scanRequiresLoadLibrary() override;
        bool scanRequiresLoadLibrary(const std::filesystem::path& bundlePath) override;
        ScanningStrategyValue scanRequiresInstantiation() override;
        std::vector<PluginCatalogEntry> getAllFastScannablePlugins() override;
        void startSlowPluginScan(std::function<void(PluginCatalogEntry entry)> pluginFound,
                                 PluginScanCompletedCallback scanCompleted) override;
        void scanBundle(const std::filesystem::path& bundlePath,
                        bool requireFastScanning,
                        double timeoutSeconds,
                        std::function<void(PluginCatalogEntry entry)> pluginFound,
                        PluginScanCompletedCallback scanCompleted) override;
        std::vector<std::filesystem::path> enumerateCandidateBundles(bool requireFastScanning) override;

        virtual bool isBlocklistedAsBundle(std::filesystem::path path) {
            return false;
        }
    };

    class PluginFormatCLAPImpl : public PluginFormatCLAP {
        Logger* logger;
        PluginFormatCLAP::Extensibility extensibility;
        PluginScannerCLAP scanning_;

        StatusCode doLoad(std::filesystem::path &clapPath, void** module) const;
        static StatusCode doUnload(std::filesystem::path &clapPath, void* module);
        std::function<StatusCode(std::filesystem::path &clapPath, void** module)> loadFunc;
        std::function<StatusCode(std::filesystem::path &clapPath, void* module)> unloadFunc;

        PluginBundlePool library_pool;

    public:
        explicit PluginFormatCLAPImpl(std::vector<std::string>& overrideSearchPaths) :
            // FIXME: should be provided by some means
            logger(Logger::global()),
            extensibility(*this),
            scanning_(this),
            loadFunc([&](std::filesystem::path &clapDir, void** module)->StatusCode { return doLoad(clapDir, module); }),
            unloadFunc([&](std::filesystem::path &clapDir, void* module)->StatusCode { return doUnload(clapDir, module); }),
            library_pool(loadFunc,unloadFunc) {
        }
        ~PluginFormatCLAPImpl() override = default;

        Logger* getLogger() { return logger; }
        PluginBundlePool* libraryPool() { return &library_pool; }

        PluginExtensibility<PluginFormat>* getExtensibility() override;
        PluginScanning* scanning() override { return &scanning_; }
        void forEachPlugin(std::filesystem::path& clapDir,
            const std::function<void(void* module, clap_plugin_factory_t* factory, clap_preset_discovery_factory* presetDiscoveryFactory, const clap_plugin_descriptor_t* info)>& func,
            const std::function<void(void* module)>& cleanup
        );
        void unrefLibrary(PluginCatalogEntry* info);

        void createInstance(PluginCatalogEntry* info,
                            PluginInstantiationOptions options,
                            std::function<void(std::unique_ptr<PluginInstance> instance, std::string error)> callback) override;
    };

    class PluginInstanceCLAP : public PluginInstance {
        friend class RemidyCLAPHost;

#ifdef UAPMD_HAS_ARA
        class AraHandleExtension final
            : public PluginExtensibility<PluginInstance>
            , public uapmd::ara::AraPluginInstanceHandleExtension {
            PluginInstanceCLAP& owner;

        public:
            explicit AraHandleExtension(PluginInstanceCLAP& owner)
                : PluginExtensibility(owner), owner(owner) {
            }

            void* nativeHandle(uapmd::ara::AraPluginInstanceHandleKind kind) const override {
                if (kind != uapmd::ara::AraPluginInstanceHandleKind::CLAPPlugin || !owner.plugin)
                    return nullptr;
                return const_cast<clap_plugin*>(owner.plugin->clapPlugin());
            }
        };
#endif

        PluginFormatCLAPImpl* owner;
        std::unique_ptr<CLAPPluginProxy> plugin;
#ifdef UAPMD_HAS_ARA
        AraHandleExtension ara_handle_extension{*this};
#endif
        clap_preset_discovery_factory* preset_discovery_factory;
        void* module;
        clap_process_t clap_process;
        std::atomic<uint32_t> cached_latency_samples_{0};
        std::atomic<double> cached_tail_seconds_{0.0};

        std::vector<clap_audio_buffer_t> audio_in_port_buffers{};
        std::vector<clap_audio_buffer_t> audio_out_port_buffers{};
        std::vector<clap_event_transport_t> transports_events{};
        bool requires_replacing_process_{false};

        // Store port infos for in-place processing detection and 64-bit support
        std::vector<clap_audio_port_info_t> inputPortInfos{};
        std::vector<clap_audio_port_info_t> outputPortInfos{};

        class ParameterSupport : public PluginParameterSupport {
            PluginInstanceCLAP* owner;
            std::vector<PluginParameter*> parameter_defs{};
            std::vector<clap_id> parameter_ids{};
            std::vector<void*> parameter_cookies{};
            std::vector<uint32_t> parameter_flags{};
            std::unordered_map<clap_id, uint32_t> param_id_to_index{};
            std::vector<PluginParameter*> per_note_parameter_defs{};

            void populateParameterList(bool force);
            void clearParameterList();
            void broadcastAllParameterValues();

        public:
            explicit ParameterSupport(PluginInstanceCLAP* owner);
            ~ParameterSupport();

            uint32_t clapParameterFlags(clap_id paramId) {
                auto index = getParameterIndex(paramId);
                return index < parameter_flags.size() ? parameter_flags[index] : 0;
            }

            void refreshAllParameterMetadata() override;

            std::vector<PluginParameter*>& parameters() override;
            std::vector<PluginParameter*>& perNoteControllers(PerNoteControllerContextTypes types, PerNoteControllerContext context) override;
            StatusCode setParameter(uint32_t index, double value) override;
            StatusCode enqueueParameterRT(uint32_t index, double value, uint64_t timestamp) override;
            StatusCode getParameter(uint32_t index, double *value) override;
            StatusCode setPerNoteController(PerNoteControllerContext context, uint32_t index, double value) override;
            StatusCode enqueuePerNoteControllerRT(PerNoteControllerContext context, uint32_t index, double value, uint64_t timestamp) override;
            StatusCode getPerNoteController(PerNoteControllerContext context, uint32_t index, double *value) override;
            std::string valueToString(uint32_t index, double value) override;
            std::string valueToStringPerNote(PerNoteControllerContext context, uint32_t index, double value) override;
            void refreshParameterMetadata(uint32_t index) override;
            std::optional<uint32_t> indexForParamId(clap_id id) const;
            void notifyParameterValue(clap_id id, double plainValue);
            void notifyPerNoteControllerValue(PerNoteControllerContextTypes contextType, uint32_t contextValue, clap_id id, double plainValue);
            clap_id getParameterId(uint32_t index) const { return index < parameter_ids.size() ? parameter_ids[index] : 0; }
            int32_t getParameterIndex(const clap_id id) {
                auto index = param_id_to_index[id];
                return index < parameter_flags.size() ? static_cast<int32_t>(parameter_flags[index]) : -1;
            }
        private:
            bool parameterSupportsContext(uint32_t flags, PerNoteControllerContextTypes types) const;
        };

        class CLAPUmpInputDispatcher : public TypedUmpInputDispatcher {
            PluginInstanceCLAP* owner;
            int32_t note_serial{1};
            // Pitch 7.9 offset in semitones of the latest note-on per channel and key, which per-note pitch bend is relative to.
            std::array<double, 16 * 128> note_tuning_offsets{};

            void addTuningExpression(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t note, double semitones);
            void addMidiChannelMessage(remidy::uint4_t group, remidy::uint4_t channel, uint8_t statusNibble, uint8_t midi2Index, uint32_t midi2Data, uint8_t midi1Data1, uint8_t midi1Data2);

        public:
            explicit CLAPUmpInputDispatcher(PluginInstanceCLAP* owner) : owner(owner) {}

            void onAC(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t bank, remidy::uint7_t index, uint32_t data, bool relative) override;
            void onCC(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t index, uint32_t data) override;
            void onPNAC(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t note, uint8_t index, uint32_t data) override;
            void onPNRC(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t note, uint8_t index, uint32_t data) override;
            void onPitchBend(remidy::uint4_t group, remidy::uint4_t channel, int8_t perNoteOrMinus, uint32_t data) override;
            void onPressure(remidy::uint4_t group, remidy::uint4_t channel, int8_t perNoteOrMinus, uint32_t data) override;
            void onProgramChange(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t flags, remidy::uint7_t program, remidy::uint7_t bankMSB, remidy::uint7_t bankLSB) override;
            void onRC(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t bank, remidy::uint7_t index, uint32_t data, bool relative) override;
            void onNoteOn(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t note, uint8_t attributeType, uint16_t velocity, uint16_t attribute) override;
            void onNoteOff(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t note, uint8_t attributeType, uint16_t velocity, uint16_t attribute) override;
            void onSysEx7(remidy::uint4_t group, const uint8_t* data, size_t size) override;
        };

        class AudioBuses : public GenericAudioBuses {
            PluginInstanceCLAP* owner;

        public:
            explicit AudioBuses(PluginInstanceCLAP* owner) : owner(owner) {
                inspectBuses();
            }
            ~AudioBuses() override {
                for (const auto bus: audio_in_buses)
                    delete bus;
                for (const auto bus: audio_out_buses)
                    delete bus;
            }

            void configure(ConfigurationRequest& config);
            void allocateBuffers();
            void deallocateBuffers();
            void deactivateAllBuses();

            void inspectBuses() override;
        };

        class PluginStatesCLAP : public PluginStateSupport {
            PluginInstanceCLAP* owner;
            clap_plugin_state_context_t* state_context_ext;
            QueuedStateOperationManager queue_{};

        public:
            explicit PluginStatesCLAP(PluginInstanceCLAP* owner);

            bool requiresMainThread() override { return true; }
            std::vector<uint8_t> getState(StateContextType stateContextType, bool includeUiState) override;
            void setState(std::vector<uint8_t>& state, StateContextType stateContextType, bool includeUiState) override;
            void requestState(StateContextType stateContextType, bool includeUiState, void* callbackContext,
                              std::function<void(std::vector<uint8_t> state, std::string error, void* callbackContext)> receiver) override;
            void loadState(std::vector<uint8_t> state, StateContextType stateContextType, bool includeUiState, void* callbackContext,
                           std::function<void(std::string error, void* callbackContext)> completed) override;
        };

        class PresetsSupport : public PluginPresetsSupport {
            PluginInstanceCLAP *owner;
            // Keep the PresetLoader alive for the instance lifetime so that the
            // indexer/receiver (with indexer_data=this) remain valid — some plugins
            // (e.g. Sforzando) keep background threads running after get_metadata()
            // returns that dereference receiver_data after destroy() would free it.
            std::unique_ptr<remidy_clap::PresetLoader> preset_loader{};
            std::vector<remidy_clap::CLAPPresetInfo> presets{};

        public:
            explicit PresetsSupport(PluginInstanceCLAP* owner);
            ~PresetsSupport() override;
            bool isIndexStable() override { return false; }
            bool isIndexId() override { return false; }
            int32_t getPresetIndexForId(std::string &id) override;
            int32_t getPresetCount() override;
            PresetInfo getPresetInfo(int32_t index) override;
            void loadPreset(int32_t index) override;
            void loadPreset(int32_t index, std::function<void(std::string error, void* callbackContext)> completed) override;
        };

        class UISupport : public PluginUISupport {
        public:
            explicit UISupport(PluginInstanceCLAP* owner);
            ~UISupport() override = default;
            bool hasUI() override;
            bool create(bool isFloating, void* parentHandle, std::function<bool(uint32_t, uint32_t)> resizeHandler) override;
            void destroy() override;
            bool show() override;
            void hide() override;
            void setWindowTitle(std::string title) override;
            bool canResize() override;
            bool getSize(uint32_t &width, uint32_t &height) override;
            bool setSize(uint32_t width, uint32_t height) override;
            bool suggestSize(uint32_t &width, uint32_t &height) override;
            bool setScale(double scale) override;
            bool handleGuiResize(uint32_t width, uint32_t height);
        private:
            PluginInstanceCLAP* owner;
            std::string current_api{};
            bool created{false};
            bool visible{false};
            bool is_floating{true};
            bool attached{false};
            std::function<bool(uint32_t, uint32_t)> host_resize_handler{};

            bool withGui(std::function<void()>&& func);
            bool tryCreateWith(const char* api, bool floating);
        };

        std::unique_ptr<clap::helpers::EventList> events_in{};
        std::unique_ptr<clap::helpers::EventList> events_out{};
        // supported_dialects of each input note port (indexed by port = UMP group); 0 when the port does not exist.
        std::array<std::atomic<uint32_t>, 16> input_note_port_dialects{};
        AudioBuses* audio_buses{};
        ParameterSupport* _parameters{};
        PluginStateSupport* _states{};
        PluginPresetsSupport* _presets{};
        PluginUISupport* _ui{};
        CLAPUmpInputDispatcher ump_input_dispatcher{this};
        std::unique_ptr<RemidyCLAPHost> host{};
        bool is_offline_{false};
        bool requires_realtime_{false};
        bool processing_mode_changed_{false};
        bool use_double_precision_{false};
        double sample_rate_{48000.0};
        uint32_t buffer_size_{4096};
        bool activated_{false};
        std::atomic<bool> flush_requested_{false};
        std::atomic<bool> is_processing{false};
        std::atomic<bool> processing_active_{false};
        std::atomic<bool> in_process_{false};
        enum class ProcessingState : uint8_t {
            Idle,
            Processing,
            Restarting
        };
        std::atomic<ProcessingState> processing_state_{ProcessingState::Idle};
        std::shared_ptr<std::atomic<bool>> callbacks_alive_{std::make_shared<std::atomic<bool>>(true)};

        void remidyProcessContextToClapProcess(clap_process_t& dst, AudioProcessContext& src);
        void clapProcessToRemidyProcessContext(AudioProcessContext& dst, clap_process_t& src);
        void resizeAudioPortBuffers(size_t newSize, bool isDouble);
        void resetAudioPortBuffers();
        void cleanupBuffers();
        bool applyAudioProcessingMode();
        void refreshLatencyOnMainThread();
        void refreshTailOnMainThread();
        void refreshTimingInfoOnMainThread();
        void restartForTimingChangeOnMainThread();
        void processParamsFlush();

    public:
        explicit PluginInstanceCLAP(
            PluginFormatCLAPImpl* owner,
            PluginCatalogEntry* info,
            clap_preset_discovery_factory* presetDiscoveryFactory,
            void* module,
            std::unique_ptr<CLAPPluginProxy> plugin,
            std::unique_ptr<RemidyCLAPHost> host
            );
        ~PluginInstanceCLAP() override;

        PluginExtensibility<PluginInstance>* getExtensibility(std::string_view extensionId) override {
#ifdef UAPMD_HAS_ARA
            if (extensionId == uapmd::ara::kAraPluginInstanceHandleExtensionId)
                return &ara_handle_extension;
#else
            (void) extensionId;
#endif
            return nullptr;
        }

        PluginUIThreadRequirement requiresUIThreadOn() override {
            // maybe we add some entries for known issues
            return owner->requiresUIThreadOn(info());
        }

        // audio processing core features
        StatusCode configure(ConfigurationRequest& configuration) override;
        StatusCode startProcessing() override;
        void setAudioProcessingMode(AudioProcessingMode mode) override;
        bool requiresRealTimeProcessing() const override { return requires_realtime_; }
        StatusCode stopProcessing() override;
        StatusCode process(AudioProcessContext &process) override;
        uint32_t latencyInSamples() const override { return cached_latency_samples_.load(std::memory_order_acquire); }
        double tailLengthInSeconds() const override { return cached_tail_seconds_.load(std::memory_order_acquire); }

        // port helpers
        PluginAudioBuses* audioBuses() override { return audio_buses; }

        // parameters
        PluginParameterSupport* parameters() override;

        // states
        PluginStateSupport* states() override;

        // presets
        PluginPresetsSupport* presets() override;

        // gui
        PluginUISupport* ui() override;
        bool handleGuiResize(uint32_t width, uint32_t height);

        // timers (CLAP host timer-support helper)
        void dispatchTimer(clap_id timerId);

        bool requiresReplacingProcess() const override { return requires_replacing_process_; }
    };
}
