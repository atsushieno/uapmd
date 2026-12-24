#pragma once

#include "remidy/remidy.hpp"
#include "remidy/detail/queued-state-operations.hpp"
#include <atomic>
#include <memory>
#include <stdexcept>
#include <aap/core/host/gui-helper.h>
#include <aap/core/host/plugin-connections.h>
#include <aap/core/host/plugin-host.h>
#include <aap/core/host/plugin-instance.h>

#if defined(__ANDROID__)
#include <android/log.h>
#include "../AndroidUiBridge.hpp"
#include <jni.h>
#endif

#if UAPMD_HAS_ARA
#include <uapmd-ara/ara-plugin-instance-handles.hpp>
#endif

namespace remidy {
    class PluginFormatAAPImpl;
    class PluginInstanceAAP;

    class PluginScanningAAP : public PluginScanning {
        PluginFormatAAP* owner;

    public:
        PluginScanningAAP(PluginFormatAAP* owner) : owner(owner) {}
        ~PluginScanningAAP() override = default;

        bool scanningMayBeSlow() override { return false; }
        ScanningStrategyValue scanRequiresLoadLibrary() override { return ScanningStrategyValue::NEVER; }
        bool scanRequiresLoadLibrary(const std::filesystem::path&) override { return false; }

        ScanningStrategyValue scanRequiresInstantiation() override { return ScanningStrategyValue::NEVER; }

        std::vector<PluginCatalogEntry> getAllFastScannablePlugins() override;
        void startSlowPluginScan(std::function<void(PluginCatalogEntry entry)> pluginFound,
                                 PluginScanCompletedCallback scanCompleted) override;
    };

    class PluginInstanceAAP : public PluginInstance {
#if UAPMD_HAS_ARA
        class AraHandleExtension final
            : public PluginExtensibility<PluginInstance>
            , public uapmd::ara::AraPluginInstanceHandleExtension {
            PluginInstanceAAP& owner;
        public:
            explicit AraHandleExtension(PluginInstanceAAP& owner) : PluginExtensibility(owner), owner(owner) {}
            void* nativeHandle(uapmd::ara::AraPluginInstanceHandleKind kind) const override {
                return kind == uapmd::ara::AraPluginInstanceHandleKind::AAPRemotePluginInstance
                    ? dynamic_cast<aap::RemotePluginInstance*>(owner.aapInstance()) : nullptr;
            }
        };
        AraHandleExtension ara_handle_extension{*this};
#endif
        class Extensibility : public PluginInstanceAAPExt {
            PluginInstanceAAP& owner_;
            std::string plugin_package_name_{};
            std::string plugin_local_name_{};

        public:
            explicit Extensibility(PluginInstanceAAP& owner) : PluginInstanceAAPExt(owner), owner_(owner) {}

            void refresh();
            const std::string& pluginPackageName() const override { return plugin_package_name_; }
            const std::string& pluginLocalName() const override { return plugin_local_name_; }
            int32_t instanceId() const override;
        };

        class PluginBusesAAP : public PluginAudioBuses {
            remidy::PluginInstanceAAP* owner;
            std::vector<std::unique_ptr<AudioBusConfiguration>> bus_storage{};
            std::vector<AudioBusConfiguration*> audio_in_buses{};
            std::vector<AudioBusConfiguration*> audio_out_buses{};

        public:
            PluginBusesAAP(remidy::PluginInstanceAAP* owner);

            void inspectBuses();
            void configure(ConfigurationRequest& configuration);

            bool hasEventInputs() override;
            bool hasEventOutputs() override;
            int32_t mainInputBusIndex() override;
            int32_t mainOutputBusIndex() override;

            const std::vector<AudioBusConfiguration *> &audioInputBuses() const override {
                return audio_in_buses;
            }

            const std::vector<AudioBusConfiguration *> &audioOutputBuses() const override {
                return audio_out_buses;
            }
        };

        class ParameterSupport : public PluginParameterSupport {
            PluginInstanceAAP* owner;
            std::vector<remidy::PluginParameter *> parameter_list{};
            std::vector<remidy::PluginParameter *> per_note_controller_list{};
            std::vector<double> parameter_values{};
            std::shared_ptr<int> parameter_callback_lifetime_{std::make_shared<int>()};

            // (Re)builds parameter_list/parameter_values from the current AAP instance metadata,
            // preserving existing parameter values by stable id. Used both at construction and
            // when the plugin notifies a parameter-layout change (e.g. ysfx loading a preset).
            void rebuildParameterListFromPlugin();
            // Registers an aap-core parametersChangedHandler that defers the rebuild onto the main
            // thread (the AAPXS notification arrives on the Binder request thread, where issuing
            // the synchronous parameter rescan would reenter the transport).
            void installParametersChangedHandler();

        public:
            ParameterSupport(PluginInstanceAAP* owner);
            ~ParameterSupport() override;

            std::vector<PluginParameter *> &parameters() override {
                return parameter_list;
            }

            std::vector<PluginParameter *> &perNoteControllers(PerNoteControllerContextTypes types,
                                                               PerNoteControllerContext context) override {
                return per_note_controller_list;
            }

            StatusCode setParameter(uint32_t index, double plainValue) override;

            StatusCode enqueueParameterRT(uint32_t index, double plainValue, uint64_t timestamp) override;

            StatusCode getParameter(uint32_t index, double *plainValue) override;

            StatusCode setPerNoteController(PerNoteControllerContext context, uint32_t index, double plainValue) override;

            StatusCode enqueuePerNoteControllerRT(PerNoteControllerContext context, uint32_t index,
                                                  double plainValue, uint64_t timestamp) override;

            StatusCode getPerNoteController(PerNoteControllerContext context, uint32_t index,
                                            double *plainValue) override;

            std::string valueToString(uint32_t index, double value) override;

            std::string valueToStringPerNote(PerNoteControllerContext context, uint32_t index,
                                             double value) override;

            void ingestPluginParameterUpdates(const uint8_t* data, size_t lengthInBytes);

        };

        class PresetsSupport : public PluginPresetsSupport {
            remidy::PluginInstanceAAP* owner;

        public:
            PresetsSupport(remidy::PluginInstanceAAP* owner) : owner(owner) {}

            bool isIndexStable() override {
                return true;
            }

            bool isIndexId() override {
                return true;
            }

            int32_t getPresetIndexForId(std::string &id) override {
                return std::stol(id);
            }

            int32_t getPresetCount() override;
            PresetInfo getPresetInfo(int32_t index) override;
            void loadPreset(int32_t index) override;
            void loadPreset(int32_t index, std::function<void(std::string error, void* callbackContext)> completed) override;
        };

        class UISupport : public PluginUISupport {
            remidy::PluginInstanceAAP* owner;
            aap_gui_instance_id  gui_instance_id{-1};
            void* parent_handle_{nullptr};
            std::function<bool(uint32_t, uint32_t)> host_resize_handler_{};
#if defined(__ANDROID__)
            bool surface_attached_{false};
            uint32_t surface_width_{800};
            uint32_t surface_height_{600};
#endif

        public:
            UISupport(remidy::PluginInstanceAAP* owner) : owner(owner) {}

            bool hasUI() override {
                // FIXME: implement
                return true;
            }

            bool create(bool isFloating, void* parentHandle, std::function<bool(uint32_t, uint32_t)> resizeHandler) override {
                (void)isFloating;
                if (gui_instance_id >= 0)
                    return false;
                parent_handle_ = parentHandle;
                host_resize_handler_ = std::move(resizeHandler);
                auto aap = owner->aapInstance();
                if (!aap)
                    return false;
#if defined(__ANDROID__)
                auto remote = dynamic_cast<aap::RemotePluginInstance*>(aap);
                if (!remote || parent_handle_ == nullptr)
                    return false;
#if defined(AAP_CORE_REMOTE_NATIVE_UI_PREFERRED_SIZE)
                auto preferredSize = aap::getGuiPreferredSizeOrFallback(
                    remote,
                    static_cast<int32_t>(surface_width_),
                    static_cast<int32_t>(surface_height_));
                auto preferred_width = preferredSize.width;
                auto preferred_height = preferredSize.height;
                if (preferred_width > 0 && preferred_height > 0) {
                    surface_width_ = static_cast<uint32_t>(preferred_width);
                    surface_height_ = static_cast<uint32_t>(preferred_height);
                    remidy::gui::android::resizeContentPixels(parent_handle_, preferred_width, preferred_height);
                    __android_log_print(
                        ANDROID_LOG_INFO,
                        "uapmd-aap-ui",
                        "preferred size=%dx%d",
                        preferred_width,
                        preferred_height);
                } else {
                    __android_log_print(
                        ANDROID_LOG_WARN,
                        "uapmd-aap-ui",
                        "preferred unavailable fallback=%ux%u",
                        surface_width_,
                        surface_height_);
                }
#endif
                remidy::gui::android::setSurfaceReadyCallback(
                    parent_handle_,
                    [remote, this]() {
                        __android_log_print(
                            ANDROID_LOG_INFO,
                            "uapmd-aap-ui",
                            "connect content=%ux%u",
                            surface_width_,
                            surface_height_);
                        remote->prepareSurfaceControlForRemoteNativeUI();
                        remote->connectRemoteNativeView(
                            static_cast<int>(surface_width_),
                            static_cast<int>(surface_height_));
                    });
                remidy::gui::android::setViewportCallback(
                    parent_handle_,
                    [remote](int viewportWidth,
                             int viewportHeight,
                             int contentWidth,
                             int contentHeight,
                             int scrollX,
                             int scrollY) {
                        __android_log_print(
                            ANDROID_LOG_INFO,
                            "uapmd-aap-ui",
                            "viewport=%dx%d content=%dx%d scroll=%d,%d",
                            viewportWidth,
                            viewportHeight,
                            contentWidth,
                            contentHeight,
                            scrollX,
                            scrollY);
                        auto configuration = aap::GuiViewportConfiguration{
                            viewportWidth,
                            viewportHeight,
                            contentWidth,
                            contentHeight,
                            scrollX,
                            scrollY}.clamp();
                        remote->prepareSurfaceControlForRemoteNativeUI();
                        remote->configureRemoteNativeView(
                            configuration.viewportWidth,
                            configuration.viewportHeight,
                            configuration.contentWidth,
                            configuration.contentHeight,
                            configuration.scrollX,
                            configuration.scrollY);
                    });
                bool attached = false;
                remidy::runOnAndroidUiThreadSync([&]() {
                    remote->prepareSurfaceControlForRemoteNativeUI();
                    auto nativeView = static_cast<jobject>(remote->getRemoteNativeView());
                    if (!nativeView)
                        return;
                    remidy::gui::android::attachSurfaceView(parent_handle_, nativeView);
                    attached = true;
                });
                if (!attached)
                    return false;
                surface_attached_ = true;
                gui_instance_id = 0;
                return true;
#else
                gui_instance_id = aap->getStandardExtensions().createGui(aap->getPluginInformation()->getPluginID(), aap->getInstanceId(), parentHandle);
                return gui_instance_id >= 0;
#endif
            }

            void destroy() override {
#if defined(__ANDROID__)
                if (surface_attached_ && parent_handle_) {
                    remidy::gui::android::detachSurfaceView(parent_handle_);
                    surface_attached_ = false;
                }
                if (parent_handle_) {
                    remidy::gui::android::setSurfaceReadyCallback(parent_handle_, {});
                    remidy::gui::android::setViewportCallback(parent_handle_, {});
                }
                parent_handle_ = nullptr;
                host_resize_handler_ = {};
                gui_instance_id = -1;
#else
                if (gui_instance_id < 0)
                    return;

                auto aap = owner->aapInstance();
                aap->getStandardExtensions().destroyGui(gui_instance_id);
                gui_instance_id = -1;
#endif
            }

            bool show() override {
#if defined(__ANDROID__)
                return gui_instance_id >= 0;
#else
                if (gui_instance_id < 0)
                    return false;
                auto aap = owner->aapInstance();
                aap->getStandardExtensions().showGui(gui_instance_id);
                return true;
#endif
            }

            void hide() override {
#if defined(__ANDROID__)
                // Visibility is controlled by the host container window.
                (void)0;
#else
                if (gui_instance_id < 0)
                    return;
                auto aap = owner->aapInstance();
                aap->getStandardExtensions().hideGui(gui_instance_id);
#endif
            }

            void setWindowTitle(std::string title) override {
                // AAP does not support it
            }

            bool canResize()  override {
                return true; // AAP has no option
            }

            bool getSize(uint32_t &width, uint32_t &height)  override {
#if defined(__ANDROID__)
                width = surface_width_;
                height = surface_height_;
                return true;
#else
                return false;
#endif
            }

            bool setSize(uint32_t width, uint32_t height)  override {
#if defined(__ANDROID__)
                surface_width_ = width;
                surface_height_ = height;
                return true;
#else
                if (gui_instance_id < 0)
                    return false;
                auto aap = owner->aapInstance();
                aap->getStandardExtensions().resizeGui(gui_instance_id, width, height);
                return true;
#endif
            }

            bool suggestSize(uint32_t &width, uint32_t &height)  override {
                // AAP does not support it
                return false;
            }

            bool setScale(double scale)  override {
                // AAP does not support it
                return false;
            }
        };

        class StateSupport : public PluginStateSupport {
            remidy::PluginInstanceAAP* owner;
            std::mutex state_mutex_;
            std::vector<uint8_t> last_state_;
            QueuedStateOperationManager queue_{};
            std::pair<std::vector<uint8_t>, std::string> captureState();
            std::string restoreState(std::vector<uint8_t>& state);

        public:
            StateSupport(remidy::PluginInstanceAAP* owner) : owner(owner) {}

            bool requiresMainThread() override { return false; }
            std::vector<uint8_t> getState(StateContextType stateContextType, bool includeUiState) override;
            void setState(std::vector<uint8_t>& state, StateContextType stateContextType, bool includeUiState) override;
            void requestState(StateContextType stateContextType, bool includeUiState, void* callbackContext,
                              std::function<void(std::vector<uint8_t> state, std::string error, void* callbackContext)> receiver) override;
            void loadState(std::vector<uint8_t> state, StateContextType stateContextType, bool includeUiState, void* callbackContext,
                           std::function<void(std::string error, void* callbackContext)> completed) override;
        };

        // Shared with AAPXS completions, which may outlive this instance.
        struct TailState {
            std::atomic<PluginInstanceAAP*> owner;
            std::atomic<double> seconds{0.0};
            explicit TailState(PluginInstanceAAP* owner) : owner(owner) {}
        };
        // The C struct comes first so that the notification can recover the owner from it.
        struct TailHostExtension {
            aap_tail_host_extension_t ext;
            PluginInstanceAAP* owner;
        };
        std::shared_ptr<TailState> tail_state_{std::make_shared<TailState>(this)};
        TailHostExtension tail_host_extension_{};

        // Shared with AAPXS completions, which may outlive this instance.
        struct LatencyState {
            std::atomic<PluginInstanceAAP*> owner;
            std::atomic<uint32_t> samples{0};
            explicit LatencyState(PluginInstanceAAP* owner) : owner(owner) {}
        };
        // The C struct comes first so that the notification can recover the owner from it.
        struct LatencyHostExtension {
            aap_latency_host_extension_t ext;
            PluginInstanceAAP* owner;
        };
        std::shared_ptr<LatencyState> latency_state_{std::make_shared<LatencyState>(this)};
        LatencyHostExtension latency_host_extension_{};

        static void staticNotifyTailLengthChanged(aap_tail_host_extension_t* ext, AndroidAudioPluginHost* host);
        static void staticNotifyLatencyChanged(aap_latency_host_extension_t* ext, AndroidAudioPluginHost* host);
        void installTailSupport();
        void uninstallTailSupport();
        void refreshTailLength();
        void installLatencySupport();
        void uninstallLatencySupport();
        void refreshLatency();
        void refreshRealtimeRequirement();
        bool applyAudioProcessingMode();

        PluginFormatAAPImpl* format;
        std::unique_ptr<PluginBusesAAP> buses{};
        std::unique_ptr<ParameterSupport> params{};
        std::unique_ptr<PresetsSupport> presets_{};
        std::unique_ptr<StateSupport> state_{};
        std::unique_ptr<UISupport> ui_{};
        std::unique_ptr<Extensibility> extensibility_{};
        aap::PluginInstance* instance{};

        bool use_double{false};
        bool requires_realtime_{false};
        bool offline_requested_{false};
        bool offline_applied_{false};

    public:
        PluginInstanceAAP(PluginFormatAAPImpl* format, PluginCatalogEntry* entry, aap::PluginInstance* aapInstance);
        ~PluginInstanceAAP() override;

        aap::PluginInstance* aapInstance() { return instance; };
        PluginExtensibility<PluginInstance>* getExtensibility(std::string_view extensionId) override {
#if UAPMD_HAS_ARA
            if (extensionId == uapmd::ara::kAraPluginInstanceHandleExtensionId)
                return &ara_handle_extension;
#endif
            if (extensionId != kAAPPluginInstanceExtensionId)
                return nullptr;
            return (extensibility_ ? extensibility_ : extensibility_ = std::make_unique<Extensibility>(*this)).get();
        }

        PluginUIThreadRequirement requiresUIThreadOn() override { return PluginUIThreadRequirement::None; }

        StatusCode configure(ConfigurationRequest &configuration) override;

        StatusCode startProcessing() override;
        void setAudioProcessingMode(AudioProcessingMode mode) override;
        bool requiresRealTimeProcessing() const override { return requires_realtime_; }

        StatusCode stopProcessing() override;

        StatusCode process(AudioProcessContext &process) override;

        PluginAudioBuses *audioBuses() override {
            return (buses ? buses : buses = std::make_unique<PluginBusesAAP>(this)).get();
        }

        PluginParameterSupport *parameters() override {
            return (params ? params : params = std::make_unique<ParameterSupport>(this)).get();
        }

        PluginStateSupport *states() override {
            return (state_ ? state_ : state_ = std::make_unique<StateSupport>(this)).get();
        }

        PluginPresetsSupport *presets() override {
            return (presets_ ? presets_ : presets_ = std::make_unique<PresetsSupport>(this)).get();
        }

        PluginUISupport *ui() override {
            return (ui_ ? ui_ : ui_ = std::make_unique<UISupport>(this)).get();
        }

        uint32_t latencyInSamples() const override { return latency_state_->samples.load(std::memory_order_acquire); }
        double tailLengthInSeconds() const override { return tail_state_->seconds.load(std::memory_order_acquire); }
        bool requiresReplacingProcess() const override { return false; }
    };

    class PluginFormatAAPImpl : public PluginFormatAAP {
        aap::PluginListSnapshot plugin_list_snapshot;
        aap::PluginClientConnectionList* plugin_client_connections;
        // These two are shared with the teardown threads, which may outlive this format.
        std::shared_ptr<aap::PluginClient> android_host;
        std::shared_ptr<std::atomic<int32_t>> overdue_teardowns_{std::make_shared<std::atomic<int32_t>>(0)};
        PluginScanningAAP scanning_{this};

    public:
        PluginFormatAAPImpl();

        PluginScanning *scanning() override { return &scanning_; }

        void destroyInstance(aap::PluginInstance* instance);

        void createInstance(PluginCatalogEntry *info, PluginInstantiationOptions options,
                            std::function<void(std::unique_ptr<PluginInstance>,
                                               std::string)> callback) override;

    };
}
