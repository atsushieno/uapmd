#include <cstring>
#include <algorithm>
#include <array>
#include <format>
#include <iostream>
#include <filesystem>
#include <optional>
#include <ranges>
#include <thread>
#include <cmath>
#include <limits>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include "PlatformDialogs.hpp"

#include <imgui.h>
#include "SharedTheme.hpp"
#include "FontLoader.hpp"

#include "MainWindow.hpp"
#if defined(__ANDROID__)
#include "AndroidPluginEditor.hpp"
#include "../AndroidSessionPersistence.hpp"
#endif

#include "ContextActions.hpp"
#include "FontIcons.hpp"
#include <uapmd-app-model/uapmd-app-model.hpp>

namespace {
constexpr std::array<float, 7> kUiScaleOptions{0.5f, 0.8f, 1.0f, 1.2f, 1.5f, 2.0f, 4.0f};
constexpr std::array<const char*, 7> kUiScaleLabels{"x0.5", "x0.8", "x1.0", "x1.2", "x1.5", "x2.0", "x4.0"};

float snapScaleToOption(float scale) {
    float snapped = kUiScaleOptions.front();
    float bestDiff = std::numeric_limits<float>::max();
    for (float option : kUiScaleOptions) {
        float optionDiff = std::fabs(option - scale);
        if (optionDiff < bestDiff) {
            bestDiff = optionDiff;
            snapped = option;
        }
    }
    return snapped;
}

// The meter region a beat falls in, and how many bars precede that region.
std::pair<uapmd::TempoMap::EffectiveSignature, long long> signatureAt(const uapmd::TempoMap& tempoMap, double beat) {
    const auto& signatures = tempoMap.effectiveSignatures();
    if (signatures.empty())
        return {uapmd::TempoMap::EffectiveSignature{}, 0};
    long long barsBefore = 0;
    size_t region = 0;
    for (size_t i = 1; i < signatures.size() && signatures[i].startBeat <= beat; ++i) {
        const double length = uapmd::TempoMap::barLengthBeats(signatures[i - 1]);
        if (length > 0.0)
            barsBefore += std::llround((signatures[i].startBeat - signatures[i - 1].startBeat) / length);
        region = i;
    }
    return {signatures[region], barsBefore};
}

// bar:beat, both counted from 1, with the beat in the meter's own note value.
std::string barBeatLabel(const uapmd::TempoMap& tempoMap, double seconds) {
    const double beat = tempoMap.secondsToBeats(seconds);
    const auto [signature, barsBefore] = signatureAt(tempoMap, beat);
    const double barLength = uapmd::TempoMap::barLengthBeats(signature);
    const double into = beat - signature.startBeat;
    const auto bar = barLength > 0.0 ? static_cast<long long>(std::floor(into / barLength)) : 0LL;
    const double beatInBar = into - static_cast<double>(bar) * barLength;
    const double signatureBeat = beatInBar / (4.0 / std::max<int>(signature.denominator, 1));
    return std::format("{}:{:.1f}", barsBefore + bar + 1, signatureBeat + 1.0);
}
} // namespace

#if UAPMD_HAS_AUGENE2
#include <uapmd-augene2/uapmd-augene2.hpp>
#endif

using namespace uapmd;

namespace uapmd_app_gui {

MainWindow::MainWindow(GuiDefaults defaults)
    : addinManagerWindow_(addinRuntime_) {
    auto* engine = uapmd_app::AppModel::instance().sequencer().engine();
    engine->registerAddinExtensionPoints(addinRuntime_);
    addinRuntime_.registerExtensionPoint("/uapmd/app/command/v1", &commandRegistry_);
    addinRuntime_.registerExtensionPoint("/uapmd/app/project-command/v1", &projectCommandRegistry_);
    addinRuntime_.registerExtensionPoint("/uapmd/app/panel/v1", &panel_registry_);
#if UAPMD_HAS_AUGENE2
    uapmd_augene2::registerProjectService(engine->timeline(), panel_registry_);
#endif
#if UAPMD_HAS_JSFX
    commandRegistry_.registerCommand(jsfxResourcesCommand_);
#endif
    // Clip-scoped commands are offered from the clip context menu, which the
    // timeline editor owns.
    addinRuntime_.registerExtensionPoint("/uapmd/app/clip-command/v1", &clipCommandRegistry_);
    timelineEditor_.setClipCommandRegistry(&clipCommandRegistry_);
    addinRuntime_.registerExtensionPoint("/uapmd/app/timeline/clip-editor/v1", &clipEditorRegistry_);
    timelineEditor_.setClipEditorRegistry(&clipEditorRegistry_);
    auto& appModel = uapmd_app::AppModel::instance();
    timelineEditor_.setClipEditorContext({
        .project = &appModel,
        .timeline = &appModel.timeline(),
        .selection_service = &timelineEditor_,
        .undo = &appModel,
        .transport = &appModel.transport(),
        .command_router = &commandRegistry_,
    });
    // Stem separation backends are contributed, not replaced: the Split Audio
    // Import window offers whatever addins registered here, and hides itself
    // when nothing did.
    addinRuntime_.registerExtensionPoint(
        "/uapmd/audio-import/stem-separator/v1", &stemSeparatorRegistry_);
    audioImportWindow_.setStemSeparatorRegistry(&stemSeparatorRegistry_);
    addinRuntime_.registerExtensionPoint("/uapmd/app/model/v1", &appModel);
    addinRuntime_.registerExtensionPoint("/uapmd/app/project-audio-render/v1",
        static_cast<uapmd_addin::ProjectAudioRenderer*>(&appModel));
    appModel.showVirtualMidiDevices = [this]() {
        showVirtualMidiDevicesWindow_ = !showVirtualMidiDevicesWindow_;
    };
    uapmd_app::registerVirtualMidiDevicesAddin();
    addinRuntime_.initialize();
    // Built-in and installed addins register their editors during initialize().
    timelineEditor_.setClipEditorRegistry(&clipEditorRegistry_);
    remidy_imgui::SetupImGuiStyle();
    // Font is already loaded in main_common.cpp before renderer initialization
    baseStyle_ = ImGui::GetStyle();
    captureFontScales();
    applyUiScale(uiScale_);
    noConfirmOnQuit_ = defaults.noConfirmOnQuit;

    // Apply defaults from command line arguments
    // TODO: If needed, implement default plugin selection through pluginList_

    // Set up spectrum analyzer data providers
    inputSpectrumAnalyzer_.setDataProvider([this](float* data, int dataSize) {
        if (auto* analyser = uapmd_app::AppModel::instance().sequencer().engine()->inputAnalyser())
            analyser->getFloatTimeDomainData(data, static_cast<uint32_t>(dataSize));
    });
    outputSpectrumAnalyzer_.setDataProvider([this](float* data, int dataSize) {
        if (auto* analyser = uapmd_app::AppModel::instance().sequencer().engine()->outputAnalyser())
            analyser->getFloatTimeDomainData(data, static_cast<uint32_t>(dataSize));
    });

    refreshDeviceList();
    // Force the runtime audio device to match the UI defaults (sample rate, buffer) immediately.
    handleAudioDeviceChange();
    refreshInstances();
    refreshPluginList();
#if UAPMD_HAS_JSFX
    jsfxResourcesWindow_.onListingPolicyChanged([this] { refreshPluginList(); });
#endif

#ifdef UAPMD_HAS_MCP_SERVER
#ifdef __EMSCRIPTEN__
    // On Wasm, MCP is always active — auto-start immediately (no port/URL needed).
    mcpServer_ = std::make_unique<uapmd_app::McpServer>(mcpPort_);
    mcpServer_->start();
#else
    if (defaults.mcpServerPort > 0) {
        mcpPort_ = defaults.mcpServerPort;
        mcpServer_ = std::make_unique<uapmd_app::McpServer>(mcpPort_);
        mcpServer_->start();
    }
#endif
#endif

    // Register callback for when plugin scanning completes.
    // NOTE: this callback fires from the background scanning thread, so the UI
    // update must be dispatched to the main thread to avoid a data race with
    // render() reading availablePlugins_ at the same time.
    uapmd_app::AppModel::instance().scanningCompleted.push_back(
        [this](bool success, std::string error) {
            if (success) {
                remidy::EventLoop::runTaskOnMainThread([this]() {
                    refreshPluginList();
                    std::cout << "Plugin list refreshed after scanning" << std::endl;
                });
            } else {
                std::cout << "Plugin scanning failed: " << error << std::endl;
            }
        });

    // Register callback for when plugin instances are created (GUI or script)
    uapmd_app::AppModel::instance().instanceCreated.push_back(
        [this](const uapmd_app::AppModel::PluginInstanceResult& result) {
            if (!result.error.empty() || result.instanceId < 0) {
                return;  // Error already logged elsewhere
            }

            // Let buildTrackInstanceInfo initialize the name from the model's label
            // (or plugin name/format), even when no MIDI endpoint exists yet.
            umpDeviceNameBuffers_.erase(result.instanceId);

            // Refresh UI to display new instance
            refreshInstances();
            trackList_.markDirty();
        });

    // Register callback for when plugin instances are removed (GUI or script)
    uapmd_app::AppModel::instance().instanceRemoved.push_back(
        [this](int32_t instanceId) {
            // Cleanup plugin UI windows
#if UAPMD_HAS_JSFX
            // Detach the panel while its plugin is still alive.
            if (uapmd_app::AppModel::instance().isReloadingPlugins())
                framebufferPanels_.erase(instanceId);
#endif
#if defined(__ANDROID__)
            android_plugin_editors_.erase(instanceId);
#endif
            auto windowIt = pluginWindows_.find(instanceId);
            if (windowIt != pluginWindows_.end()) {
                windowIt->second->show(false);
                pluginWindows_.erase(windowIt);
            }
            pluginWindowEmbedded_.erase(instanceId);
            pluginWindowBounds_.erase(instanceId);
            pluginWindowResizeIgnore_.erase(instanceId);

            // Cleanup details window if open
            timelineEditor_.instanceDetails().removeInstance(instanceId);

            // AppModel handles removing from devices_ - we just refresh UI
            refreshInstances();
            trackList_.markDirty();
        });

    // Register callback for when devices are enabled
    uapmd_app::AppModel::instance().enableDeviceCompleted.push_back(
        [this](const uapmd_app::AppModel::DeviceStateResult& result) {
            // AppModel updates DeviceState directly - we just refresh UI
            refreshInstances();
            trackList_.markDirty();
        });

    // Register callback for when devices are disabled
    uapmd_app::AppModel::instance().disableDeviceCompleted.push_back(
        [this](const uapmd_app::AppModel::DeviceStateResult& result) {
            // AppModel updates DeviceState directly - we just refresh UI
            refreshInstances();
            trackList_.markDirty();
        });

    // Register callback for when scripts request to show UI
    uapmd_app::AppModel::instance().uiShowRequested.push_back(
        [this](int32_t instanceId) {
            // Handle the request by calling our handleShowUI method
            handleShowUI(instanceId);
        });

    uapmd_app::AppModel::instance().instanceDetailsShowRequested.push_back(
        [this](int32_t instanceId) {
            timelineEditor_.instanceDetails().showWindow(instanceId);
            trackList_.markDirty();
        });

    uapmd_app::AppModel::instance().trackGraphShowRequested.push_back(
        [this](int32_t trackIndex) {
            if (trackIndex == uapmd::kMasterTrackIndex)
                timelineEditor_.pluginGraphEditor().showMasterTrack();
            else
                timelineEditor_.pluginGraphEditor().showTrack(trackIndex);
        });

    // Register callback for when plugin UIs are shown (from scripts or GUI)
    uapmd_app::AppModel::instance().uiShown.push_back(
        [this](const uapmd_app::AppModel::UIStateResult& result) {
            if (!result.success) {
                // Show error, hide container window if it was created
                std::cout << "Failed to show plugin UI: " << result.error << std::endl;
                auto windowIt = pluginWindows_.find(result.instanceId);
                if (windowIt != pluginWindows_.end()) {
                    windowIt->second->show(false);
                }
                pluginWindowVisible_[result.instanceId] = false;
                pluginWindowEmbedded_.erase(result.instanceId);
                return;
            }

            auto& sequencer = uapmd_app::AppModel::instance().sequencer();
            auto* instance = sequencer.engine()->getPluginInstance(result.instanceId);
            if (!instance) return;

            // Mark as embedded and configure container window if UI was just created
            if (result.wasCreated) {
                pluginWindowEmbedded_[result.instanceId] = true;

                auto windowIt = pluginWindows_.find(result.instanceId);
                if (windowIt != pluginWindows_.end()) {
                    bool canResize = instance->canUIResize();
                    windowIt->second->setResizable(canResize);
                }
            }
            pluginWindowVisible_[result.instanceId] = result.visible;
            trackList_.markDirty();
        });

    // Register callback for when plugin UIs are hidden (from scripts or GUI)
    uapmd_app::AppModel::instance().uiHidden.push_back(
        [this](const uapmd_app::AppModel::UIStateResult& result) {
            if (!result.success) return;

            // Call handleHideUI to process the window state changes
            handleHideUI(result.instanceId);
            trackList_.markDirty();
        });

    // Set up TrackList callbacks
    trackList_.setOnBuildTrackInstance([this](int32_t instanceId) -> std::optional<TrackInstance> {
        return buildTrackInstanceInfo(instanceId);
    });

    trackList_.setOnShowDetails([this](int32_t instanceId) {
        timelineEditor_.instanceDetails().showWindow(instanceId);
        trackList_.markDirty();
    });

    trackList_.setOnHideDetails([this](int32_t instanceId) {
        timelineEditor_.instanceDetails().hideWindow(instanceId);
        trackList_.markDirty();
    });

    trackList_.setOnEnableDevice([this](int32_t instanceId, const std::string& deviceName) {
        handleEnableDevice(instanceId, deviceName);
    });

    trackList_.setOnDisableDevice([this](int32_t instanceId) {
        handleDisableDevice(instanceId);
    });

    trackList_.setOnSaveState([this](int32_t instanceId) {
        savePluginState(instanceId);
    });

    trackList_.setOnLoadState([this](int32_t instanceId) {
        loadPluginState(instanceId);
    });

    trackList_.setOnRemoveInstance([this](int32_t instanceId) {
        handleRemoveInstance(instanceId);
    });

    trackList_.setOnUMPDeviceNameChange([this](int32_t instanceId, const std::string& newName) {
        // Update the UMP device name buffer
        if (umpDeviceNameBuffers_.find(instanceId) != umpDeviceNameBuffers_.end()) {
            std::strncpy(umpDeviceNameBuffers_[instanceId].data(), newName.c_str(),
                        umpDeviceNameBuffers_[instanceId].size() - 1);
            umpDeviceNameBuffers_[instanceId][umpDeviceNameBuffers_[instanceId].size() - 1] = '\0';
        }
    });

    // Track layout change notifications
    uapmd_app::AppModel::instance().trackLayoutChanged.push_back(
        [this](const uapmd_app::AppModel::TrackLayoutChange& change) {
            handleTrackLayoutChange(change);
        });

    // Project-loaded notifications (fires for any successful load, GUI-initiated or scripted)
    uapmd_app::AppModel::instance().projectLoaded.push_back(
        [this]() {
            timelineEditor_.refreshAllSequenceEditorTracks();
            timelineEditor_.setInitialTimelineView();
            timelineEditor_.invalidateMasterTrackSnapshot();
            mixer_window_.resetMeterDisplay();
            trackList_.markDirty();
        });

    save_listener_ = uapmd_app::AppModel::instance().sequencer().engine()->timeline()
        .projectDocumentEvents().addProjectDocumentEventListener(*this);

    // Set up AudioDeviceSettings callbacks
    audioDeviceSettings_.setOnDeviceChanged([this]() {
        handleAudioDeviceChange();
    });

    // Register device change listener with AudioIODeviceManager
    auto audioManager = uapmd::AudioIODeviceManager::instance();
    audioDeviceSettings_.setPlatformProvidesAutoBufferSize(audioManager->platformProvidesAutoBufferSize());
    audioDeviceSettings_.setUseAutoBufferSize(uapmd_app::AppModel::instance().autoBufferSizeEnabled());
    // Fires on miniaudio's device worker thread; enqueue (a blocking dispatch
    // here deadlocks against the main thread reopening the device).
    audioManager->setDeviceChangeCallback([this](int32_t deviceId, AudioIODeviceChange change) {
        remidy::EventLoop::enqueueTaskOnMainThread([this]() {
            refreshDeviceList();
        });
    });

    timelineEditor_.refreshAllSequenceEditorTracks();

    // Set up TimelineEditor callbacks
    timelineEditor_.setCallbacks({
        .buildTrackInstanceInfo = [this](int32_t instanceId) { return buildTrackInstanceInfo(instanceId); },
        .handleRemoveInstance = [this](int32_t instanceId) { handleRemoveInstance(instanceId); },
        .savePluginState = [this](int32_t instanceId) { savePluginState(instanceId); },
        .loadPluginState = [this](int32_t instanceId) { loadPluginState(instanceId); },
        .onInstanceDetailsClosed = [this](int32_t) { trackList_.markDirty(); },
        .toggle_mixer = [this]() { mixer_window_.toggle(); },
        .show_track_in_mixer = [this](int32_t trackIndex) { mixer_window_.showTrack(trackIndex); },
    });

    // Set up child window size helpers for TimelineEditor
    timelineEditor_.setChildWindowSizeHelper(
        [this](const std::string& id, ImVec2 size) { setNextChildWindowSize(id, size); },
        [this](const std::string& id) { updateChildWindowSizeState(id); }
    );

    exporterWindow_.setCallbacks({
        .setChildSize = [this](const std::string& id, ImVec2 size) { setNextChildWindowSize(id, size); },
        .updateChildSizeState = [this](const std::string& id) { updateChildWindowSizeState(id); }
    });

    audioImportWindow_.setCallbacks({
        .setChildSize = [this](const std::string& id, ImVec2 size) { setNextChildWindowSize(id, size); },
        .updateChildSizeState = [this](const std::string& id) { updateChildWindowSizeState(id); },
        .applyImportResult = [this](uapmd::import::AudioImportResult&& result) {
            timelineEditor_.applyAudioImportResult(std::move(result));
        }
    });

    mixerMonitorWindow_.setCallbacks({
        .setChildSize = [this](const std::string& id, ImVec2 size) { setNextChildWindowSize(id, size); },
        .updateChildSizeState = [this](const std::string& id) { updateChildWindowSizeState(id); }
    });
    mixer_window_.setCallbacks({
        .set_child_size = [this](const std::string& id, ImVec2 size) { setNextChildWindowSize(id, size); },
        .update_child_size_state = [this](const std::string& id) { updateChildWindowSizeState(id); },
        .show_latency_monitor = [this]() { mixerMonitorWindow_.toggle(); }
    });
}

void MainWindow::render(void* window) {
#ifdef UAPMD_HAS_MCP_SERVER
    if (mcpServer_)
        mcpServer_->processMainThreadQueue();
#endif

    // Use the entire screen space as the main window (no nested window).
    // On platforms with system UI overlays (Android 15+, iOS notch/home indicator),
    // safeAreaInsets_ shrinks the content area so interactive elements stay reachable.
    ImGuiIO& io = ImGui::GetIO();
    ImVec2 displaySize = io.DisplaySize;

    // Content area = display minus safe-area insets (zero on desktop)
    ImVec2 contentPos(safeAreaInsets_[0], safeAreaInsets_[1]);
    ImVec2 contentSize(
        displaySize.x - safeAreaInsets_[0] - safeAreaInsets_[2],
        displaySize.y - safeAreaInsets_[1] - safeAreaInsets_[3]);

    constexpr float kWindowSizeEpsilon = 1.0f;
    if (contentSize.x > 0.0f && contentSize.y > 0.0f) {
        if (lastWindowSize_.x == 0.0f && lastWindowSize_.y == 0.0f) {
            baseWindowSize_.x = contentSize.x / uiScale_;
            baseWindowSize_.y = contentSize.y / uiScale_;
        }

        const float deltaX = std::fabs(contentSize.x - lastWindowSize_.x);
        const float deltaY = std::fabs(contentSize.y - lastWindowSize_.y);

        if (waitingForWindowResize_) {
            const bool reachedTarget = std::fabs(contentSize.x - requestedWindowSize_.x) < kWindowSizeEpsilon &&
                                       std::fabs(contentSize.y - requestedWindowSize_.y) < kWindowSizeEpsilon;
            if (reachedTarget || (deltaX > kWindowSizeEpsilon || deltaY > kWindowSizeEpsilon)) {
                waitingForWindowResize_ = false;
                baseWindowSize_.x = contentSize.x / uiScale_;
                baseWindowSize_.y = contentSize.y / uiScale_;
            }
        } else if (deltaX > kWindowSizeEpsilon || deltaY > kWindowSizeEpsilon) {
            baseWindowSize_.x = contentSize.x / uiScale_;
            baseWindowSize_.y = contentSize.y / uiScale_;
        }

        lastWindowSize_ = contentSize;
    }
    ImGui::SetNextWindowPos(contentPos);
    ImGui::SetNextWindowSize(contentSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * uiScale_, 8.0f * uiScale_));

    ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                                   ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;

    if (ImGui::Begin("MainAppWindow", nullptr, window_flags)) {
        if (ImGui::BeginChild("MainToolbar", ImVec2(0, 90.0f * uiScale_), false, ImGuiWindowFlags_NoScrollbar)) {
            auto& appModel = uapmd_app::AppModel::instance();
            const bool audioEngineEnabled = appModel.isAudioEngineEnabled();
            const auto audioFault = appModel.sequencer().engine()->audioWorkers().fault();
            const char* audioEngineLabel = audioFault != uapmd::AudioWorkerFault::None
                ? "Audio Engine: Restart" : (audioEngineEnabled ? "Audio Engine: On" : "Audio Engine: Off");
            const ImVec4 onColor(0.25f, 0.58f, 0.33f, 1.0f);
            const ImVec4 onHoverColor(0.30f, 0.66f, 0.39f, 1.0f);
            const ImVec4 onActiveColor(0.20f, 0.50f, 0.26f, 1.0f);
            const ImVec4 offColor(0.58f, 0.27f, 0.21f, 1.0f);
            const ImVec4 offHoverColor(0.67f, 0.32f, 0.26f, 1.0f);
            const ImVec4 offActiveColor(0.48f, 0.20f, 0.19f, 1.0f);
            const ImVec4& baseColor = audioEngineEnabled ? onColor : offColor;
            const ImVec4& hoverColor = audioEngineEnabled ? onHoverColor : offHoverColor;
            const ImVec4& activeColor = audioEngineEnabled ? onActiveColor : offActiveColor;
            ImGui::PushStyleColor(ImGuiCol_Button, baseColor);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hoverColor);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, activeColor);
            if (remidy_imgui::metalButton(audioEngineLabel)) {
                appModel.setAudioEngineEnabled(!audioEngineEnabled);
            }
            ImGui::PopStyleColor(3);
            if (ImGui::IsItemHovered()) {
                if (audioFault == uapmd::AudioWorkerFault::DeadlineExceeded)
                    ImGui::SetTooltip("Audio workers missed their deadline. Use fewer workers or a larger buffer in Settings, then click to restart.");
                else if (audioFault == uapmd::AudioWorkerFault::PluginFailure)
                    ImGui::SetTooltip("A plugin failed during parallel processing. Select Serial in Settings, then click to restart.");
                else
                    ImGui::SetTooltip(audioEngineEnabled ? "Click to turn off the audio engine" : "Click to turn on the audio engine");
            }
            ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
            if (contextActionArrowButton("##AudioEngineActions", ImGuiDir_Down))
                ImGui::OpenPopup("AudioEngineActions");
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Audio engine actions");
            if (ImGui::BeginPopup("AudioEngineActions")) {
                if (contextActionMenuItem("Reload all plugins")) {
                    reload_plugins_message_.clear();
                    remidy::EventLoop::enqueueTaskOnMainThread([this] {
                        uapmd_app::AppModel::instance().reloadAllPlugins([this](std::string message) {
                            std::lock_guard lock(reload_plugins_result_mutex_);
                            reload_plugins_result_ = std::move(message);
                        });
                    });
                }
                ImGui::EndPopup();
            }
            ImGui::SameLine();

            if (contextActionButton("System"))
                ImGui::OpenPopup("SystemActions");
            if (ImGui::BeginPopup("SystemActions")) {
                const auto history = appModel.historyState();
                const auto undoLabel = history.undoDescription.empty()
                    ? std::string{"Undo"}
                    : std::format("Undo {}", history.undoDescription);
                const auto redoLabel = history.redoDescription.empty()
                    ? std::string{"Redo"}
                    : std::format("Redo {}", history.redoDescription);
                if (!history.canUndo || history.busy)
                    ImGui::BeginDisabled();
                if (contextActionMenuItem(undoLabel.c_str()))
                    handleUndo();
                if (!history.canUndo || history.busy)
                    ImGui::EndDisabled();
                if (!history.canRedo || history.busy)
                    ImGui::BeginDisabled();
                if (contextActionMenuItem(redoLabel.c_str()))
                    handleRedo();
                if (!history.canRedo || history.busy)
                    ImGui::EndDisabled();
                if (history.busy)
                    ImGui::TextDisabled("History operation in progress...");
                ImGui::Separator();

                if (contextActionMenuItem("Device Settings", showDeviceSettingsWindow_))
                    showDeviceSettingsWindow_ = !showDeviceSettingsWindow_;

                if (contextActionMenuItem("UAPMD Addins", addinManagerWindow_.isOpen())) {
                    if (addinManagerWindow_.isOpen())
                        addinManagerWindow_.hide();
                    else
                        addinManagerWindow_.show();
                }

                if (contextActionMenuItem("Scripting", scriptEditor_.isOpen())) {
                    if (scriptEditor_.isOpen())
                        scriptEditor_.hide();
                    else
                        scriptEditor_.show();
                }

#if defined(UAPMD_HAS_MCP_SERVER) || defined(__ANDROID__)
                if (contextActionMenuItem("App Settings", show_app_settings_))
                    show_app_settings_ = !show_app_settings_;
#endif

                renderCommandMenuItems(commandRegistry_);
                ImGui::EndPopup();
            }
            ImGui::SameLine();

            const auto history = appModel.historyState();
            const auto& io = ImGui::GetIO();
            const bool primaryModifier = io.KeyCtrl || io.KeySuper;
            if (!io.WantTextInput && primaryModifier
                && ImGui::IsKeyPressed(ImGuiKey_Z, false)) {
                if (io.KeyShift) {
                    if (history.canRedo && !history.busy)
                        handleRedo();
                } else if (history.canUndo && !history.busy) {
                    handleUndo();
                }
            }
            if (!io.WantTextInput && io.KeyCtrl && !io.KeyShift
                && ImGui::IsKeyPressed(ImGuiKey_Y, false)
                && history.canRedo && !history.busy)
                handleRedo();

            if (contextActionButton("Project")) {
                ImGui::OpenPopup("ProjectActions");
            }
            if (ImGui::BeginPopup("ProjectActions")) {
                if (contextActionMenuItem("New Project")) {
                    handleNewProject();
                }
                if (contextActionMenuItem("Load Project")) {
                    handleLoadProject();
                }
#if defined(__ANDROID__)
                if (autosave_) {
                    ImGui::BeginDisabled(!autosave_->canLoad());
                    if (contextActionMenuItem("Load from autosave"))
                        handleLoadAutosave();
                    ImGui::EndDisabled();
                }
#endif
                if (contextActionMenuItem("Save Project")) {
                    handleSaveProject();
                }
                ImGui::Separator();
                if (contextActionMenuItem("Render To File")) {
                    exporterWindow_.open();
                }
                ImGui::Separator();
                if (contextActionMenuItem("Import MIDI Tracks (SMF)")) {
                    timelineEditor_.importMidiTracksWithPicker();
                }
                if (!stemSeparatorRegistry_.empty()) {
                    if (contextActionMenuItem("Import Split Audio Tracks")) {
                        audioImportWindow_.open();
                    }
                }
                renderCommandMenuItems(projectCommandRegistry_);
                ImGui::EndPopup();
            }
            ImGui::SameLine();

            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("UI:");
            ImGui::SameLine();
            int currentScaleIndex = 0;
            for (size_t i = 0; i < kUiScaleOptions.size(); ++i) {
                if (std::fabs(uiScale_ - kUiScaleOptions[i]) < 0.001f) {
                    currentScaleIndex = static_cast<int>(i);
                    break;
                }
            }
            int selectedIndex = currentScaleIndex;
            ImGui::SetNextItemWidth(100.0f * uiScale_);
            if (remidy_imgui::metalBeginCombo("##UiScaleCombo", kUiScaleLabels[currentScaleIndex])) {
                for (int i = 0; i < static_cast<int>(kUiScaleOptions.size()); ++i) {
                    bool isSelected = (selectedIndex == i);
                    if (UapmdSelectable(kUiScaleLabels[i], isSelected)) {
                        selectedIndex = i;
                    }
                    if (isSelected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            if (selectedIndex != currentScaleIndex) {
                applyUiScale(kUiScaleOptions[selectedIndex]);
                requestWindowResize();
            }
            ImGui::SameLine();

            // Theme toggle
            const char* themeLabel = icons::LightDarkSwitch;
            if (remidy_imgui::metalButton(themeLabel)) {
                toggleTheme();
            }

            if (remidy_imgui::metalButton("Plugins")) {
                timelineEditor_.pluginSelector().setTargetNewTrack();
                auto& showSelector = timelineEditor_.showPluginSelectorWindow();
                showSelector = !showSelector;
            }
            ImGui::SameLine();
            // Transport controls
            auto& transport = appModel.transport();
            // Read the transport once for the whole toolbar. isPlaying() is a
            // live query into the engine, and the buttons below change what it
            // answers -- so re-reading it around a BeginDisabled()/EndDisabled()
            // pair can open the scope and then fail to close it, or close one
            // that was never opened, which aborts in ImGui.
            const bool transportPlaying = transport.isPlaying();
            const bool transportPaused = transport.isPaused();
            // Pausing clears isPlaybackActive(), so "playing" alone would call a
            // paused transport idle -- which would offer Play instead of Stop
            // and disable the button that resumes it.
            const bool transportEngaged = transportPlaying || transportPaused;
            if (!audioEngineEnabled)
                ImGui::BeginDisabled();
            const bool recording = transport.isRecording();
            if (recording)
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.88f, 0.20f, 0.20f, 1.0f));
            if (remidy_imgui::metalButton(icons::Record)) {
                auto* engine = appModel.sequencer().engine();
                auto* recorder = dynamic_cast<uapmd::MidiRecorder*>(
                    engine->findPlaybackEngineExtension("midi-recorder"));
                if (recorder && recording) {
                    recorder->stop();
                    transport.record();
                } else if (const auto selected = timelineEditor_.selectedMidiClip(); recorder && selected) {
                    const auto tracks = appModel.getTimelineTracks();
                    const auto [trackIndex, clipId] = *selected;
                    if (trackIndex >= 0 && trackIndex < static_cast<int32_t>(tracks.size()) &&
                        tracks[static_cast<size_t>(trackIndex)] &&
                        recorder->start({tracks[static_cast<size_t>(trackIndex)]->referenceId(), clipId}))
                        transport.record();
                }
            }
            if (recording)
                ImGui::PopStyleColor();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(recording ? "Stop recording" : "Record into the selected MIDI clip");
            ImGui::SameLine();

            // The trailing ##id keeps the two play glyphs distinct when the
            // transport is paused: an icon label alone is the whole ImGui ID.
            const auto playStopLabel =
                std::string(transportEngaged ? icons::Stop : icons::Play)
                    + "##TransportPlayStop";
            if (remidy_imgui::metalButton(playStopLabel.c_str())) {
                if (transportEngaged)
                    transport.stop();
                else
                    transport.play();
            }
            ImGui::SameLine();

            if (!transportEngaged)
                ImGui::BeginDisabled();
            const auto pauseResumeLabel =
                std::string(transportPaused ? icons::Play : icons::Pause)
                    + "##TransportPauseResume";
            if (remidy_imgui::metalButton(pauseResumeLabel.c_str())) {
                if (transportPaused)
                    transport.resume();
                else
                    transport.pause();
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(transportPaused ? "Resume playback" : "Pause playback");
            if (!transportEngaged)
                ImGui::EndDisabled();
            if (!audioEngineEnabled)
                ImGui::EndDisabled();
            ImGui::SameLine();

            // The region is drawn and edited on the timeline ruler; without one, the button loops the bar under the playhead.
            {
                auto& appModel = uapmd_app::AppModel::instance();
                const auto& axis = timelineEditor_.sequenceEditor().axis();
                const bool looping = transport.isLooping();
                const bool hasLoopRegion = transport.loopEndSeconds() > transport.loopStartSeconds();
                if (looping)
                    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
                if (remidy_imgui::metalButton("Loop##TransportLoop")) {
                    if (hasLoopRegion) {
                        transport.setLooping(!looping);
                    } else {
                        const auto bar = axis.barAt(appModel.timeline().playheadPosition.toSeconds(appModel.sampleRate()));
                        transport.setLoop(bar.startSeconds, bar.endSeconds);
                    }
                }
                if (looping)
                    ImGui::PopStyleColor();
                if (ImGui::IsItemHovered()) {
                    const auto range = std::format("{} - {}", axis.formatPosition(transport.loopStartSeconds()),
                        axis.formatPosition(transport.loopEndSeconds()));
                    if (looping)
                        ImGui::SetTooltip("Looping %s. Click to stop looping.", range.c_str());
                    else if (hasLoopRegion)
                        ImGui::SetTooltip("Loop %s. Click to start looping.", range.c_str());
                    else
                        ImGui::SetTooltip("Click to loop the bar under the playhead, or drag on the ruler to draw the loop region.");
                }
            }
            ImGui::SameLine();

            // Spectrum analyzers - shrunken to half size
            ImVec2 spectrumSize = ImVec2(80.0f * uiScale_, 32.0f * uiScale_);
            inputSpectrumAnalyzer_.setSize(spectrumSize);
            outputSpectrumAnalyzer_.setSize(spectrumSize);

            ImGui::AlignTextToFramePadding();
            ImGui::Text("In");
            ImGui::SameLine();
            inputSpectrumAnalyzer_.render("##InputSpectrum");
            ImGui::SameLine();

            ImGui::AlignTextToFramePadding();
            ImGui::Text("Out");
            ImGui::SameLine();
            outputSpectrumAnalyzer_.render("##OutputSpectrum");
            ImGui::SameLine();
            renderTimeStatus();
        }
        ImGui::EndChild();

        ImGui::Separator();
        timelineEditor_.render(uiScale_);

        std::optional<std::string> reloadResult;
        {
            std::lock_guard lock(reload_plugins_result_mutex_);
            reloadResult.swap(reload_plugins_result_);
        }
        if (reloadResult) {
            reload_plugins_message_ = std::move(*reloadResult);
            refreshInstances();
            trackList_.markDirty();
        }
        const bool reloading = uapmd_app::AppModel::instance().isReloadingPlugins();
        if (reloading || !reload_plugins_message_.empty())
            ImGui::OpenPopup("Reload plugins");
        if (ImGui::BeginPopupModal("Reload plugins", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            if (reloading) {
                ImGui::TextUnformatted("Reloading plugins...");
            } else if (!reload_plugins_message_.empty()) {
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 360.0f * uiScale_);
                ImGui::TextUnformatted(reload_plugins_message_.c_str());
                ImGui::PopTextWrapPos();
                if (remidy_imgui::metalButton("OK")) {
                    reload_plugins_message_.clear();
                    ImGui::CloseCurrentPopup();
                }
            } else {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
#if defined(__ANDROID__)
        renderLoadAutosaveDialog();
#endif
    }
    ImGui::End();
    ImGui::PopStyleVar(3);

    // Render floating windows
    timelineEditor_.renderPluginSelectorWindow(uiScale_);
    timelineEditor_.renderPluginGraphWindow(uiScale_);
    renderDeviceSettingsWindow();
#if defined(UAPMD_HAS_MCP_SERVER) || defined(__ANDROID__)
    renderAppSettingsWindow();
#endif
    addinManagerWindow_.render(uiScale_);
    panel_registry_.render();
    renderVirtualMidiDevicesWindow();
    mixer_window_.render(uiScale_);
    mixerMonitorWindow_.render(uiScale_);
    exporterWindow_.render(uiScale_);
    audioImportWindow_.render(uiScale_);
    renderUnsavedProjectDialog();
    renderNewProjectDialog();

    scriptEditor_.render();

#if UAPMD_HAS_JSFX
    jsfxResourcesWindow_.render();

    uapmd_app::JsfxEditorPanel::collectRetiredTextures();
    // Editors that are a pixel buffer rather than a native view are drawn here, with the
    // rest of the application's own windows. Closing one leaves the plugin alone; it is
    // the editor that goes away, which is why the instance is only told to hide.
    {
        // Iterating by key rather than by iterator: hidePluginUI() below runs the
        // application's hide callbacks synchronously, and drawing a panel can open or
        // close another, so the map can be added to or erased from while this loop is
        // running. An iterator into an unordered_map does not survive that.
        std::vector<int32_t> panelIds;
        panelIds.reserve(framebufferPanels_.size());
        for (auto& entry : framebufferPanels_)
            panelIds.emplace_back(entry.first);

        auto& panelSequencer = uapmd_app::AppModel::instance().sequencer();
        for (const int32_t instanceId : panelIds) {
            auto it = framebufferPanels_.find(instanceId);
            if (it == framebufferPanels_.end())
                continue;   // closed while this loop was running

            // A plugin can be deleted while its editor is open, and the editor only
            // borrows a pointer into it. Checking here as well as in refreshInstances()
            // closes the frames in between.
            if (!panelSequencer.engine()->getPluginInstance(instanceId)) {
                it->second->forgetPlugin();
                framebufferPanels_.erase(it);
                continue;
            }

            if (it->second->render())
                continue;

            framebufferPanels_.erase(it);
            uapmd_app::AppModel::instance().hidePluginUI(instanceId);
        }
    }
#endif

#if defined(__ANDROID__)
    std::vector<int32_t> editorIds;
    for (const auto& [id, editor] : android_plugin_editors_)
        if (pluginWindowVisible_[id])
            editorIds.push_back(id);
    for (const auto id : editorIds) {
        const auto editor = android_plugin_editors_.find(id);
        if (editor != android_plugin_editors_.end() && !editor->second->render())
            uapmd_app::AppModel::instance().hidePluginUI(id);
    }
#endif

    uiScaleDirty_ = false;
}

#if defined(__ANDROID__)
void MainWindow::syncAndroidPluginEditors() {
    std::vector<AndroidPluginEditor*> editors;
    for (const auto& [id, editor] : android_plugin_editors_)
        if (pluginWindowVisible_[id])
            editors.push_back(editor.get());
    AndroidPluginEditor::sync(std::move(editors));
}
#endif

void MainWindow::renderTimeStatus() {
    auto& appModel = uapmd_app::AppModel::instance();
    const int32_t sampleRate = appModel.sampleRate();
    const auto& state = appModel.timeline();
    const double playheadSeconds = sampleRate > 0 ? std::max(0.0, state.playheadPosition.toSeconds(sampleRate)) : 0.0;
    const auto bounds = appModel.timelineContentBounds();
    const double endSeconds = bounds.hasContent ? bounds.endSeconds : 0.0;

    std::string status;
    if (timelineEditor_.sequenceEditor().axis().isBeats()) {
        const auto& tempoMap = timelineEditor_.tempoMap();
        const auto [signature, barsBefore] = signatureAt(tempoMap, tempoMap.secondsToBeats(playheadSeconds));
        const auto tempo = tempoMap.hasTempoData() ? std::string{"tempo map"} : std::format("{:.1f} BPM", state.tempo);
        status = std::format("playhead {} \xC2\xB7 end {} \xC2\xB7 {} \xC2\xB7 {}/{}",
            barBeatLabel(tempoMap, playheadSeconds), barBeatLabel(tempoMap, endSeconds),
            tempo, signature.numerator, signature.denominator);
    } else
        status = std::format("playhead {:.2f}s \xC2\xB7 end {:.1f}s", playheadSeconds, endSeconds);

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(status.c_str());
}

bool MainWindow::requestClose() {
#if defined(__ANDROID__)
    if (loading_autosave_)
        return false;
#endif
    if (uapmd_app::AppModel::instance().isReloadingPlugins())
        return false;
    if (noConfirmOnQuit_ || !uapmd_app::AppModel::instance().sequencer().engine()->isProjectDirty()) {
        isOpen_ = false;
        return true;
    }

    closeRequested_ = true;
    closeRequestHandled_ = true;
    showUnsavedProjectDialog_ = true;
    return false;
}

void MainWindow::shutdown() {
#if defined(__ANDROID__)
    android_plugin_editors_.clear();
    AndroidPluginEditor::sync({});
#endif
    uapmd_app::AppModel::instance().sequencer().engine()->timeline()
        .projectDocumentEvents().removeProjectDocumentEventListener(save_listener_);
    timelineEditor_.pluginGraphEditor().hide();
    // Editor instances may contain code from dynamically loaded addins.
    timelineEditor_.setClipEditorRegistry(nullptr);
    addinRuntime_.shutdown();
    uapmd_app::AppModel::instance().showVirtualMidiDevices = {};
    panel_registry_.clearRetainedPanels();

#if UAPMD_HAS_JSFX
    // Framebuffer editors have to go while both the plugins and ImGui are still here:
    // each one detaches itself from its plugin as its UI host, and hands its texture
    // back to ImGui. This window outlives both -- it is a local in runMainLoop, so
    // ~MainWindow runs after ImGui::DestroyContext() and after AppModel::cleanupInstance()
    // -- and destroying the panels there calls into freed plugins.
    framebufferPanels_.clear();
    uapmd_app::JsfxEditorPanel::collectRetiredTextures();
#endif
}

void MainWindow::renderUnsavedProjectDialog() {
    if (showUnsavedProjectDialog_) {
        ImGui::OpenPopup("Unsaved Project");
        showUnsavedProjectDialog_ = false;
    }

    if (ImGui::BeginPopupModal("Unsaved Project", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped("The project has unsaved changes.");
        ImGui::Spacing();

        if (remidy_imgui::metalButton("Save Project", ImVec2(120.0f * uiScale_, 0.0f))) {
            postSaveAction_ = PostSaveAction::Close;
            handleSaveProject();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (remidy_imgui::metalButton("Discard", ImVec2(100.0f * uiScale_, 0.0f))) {
#if defined(__ANDROID__)
            if (autosave_)
                autosave_->discardPendingChanges();
#endif
            uapmd_app::AppModel::instance().sequencer().engine()->clearTrackDirtyState();
            closeRequested_ = false;
            isOpen_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (remidy_imgui::metalButton("Cancel", ImVec2(100.0f * uiScale_, 0.0f))) {
            closeRequested_ = false;
            postSaveAction_ = PostSaveAction::None;
            closeRequestHandled_ = true;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
}

void MainWindow::renderNewProjectDialog() {
    if (showNewProjectDialog_) {
        ImGui::OpenPopup("New Project");
        showNewProjectDialog_ = false;
    }

    if (ImGui::BeginPopupModal("New Project", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped("The project has unsaved changes. Starting a new project discards them.");
        ImGui::Spacing();

        if (remidy_imgui::metalButton("Save Project", ImVec2(120.0f * uiScale_, 0.0f))) {
            postSaveAction_ = PostSaveAction::NewProject;
            handleSaveProject();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (remidy_imgui::metalButton("Discard", ImVec2(100.0f * uiScale_, 0.0f))) {
            startNewProject();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (remidy_imgui::metalButton("Cancel", ImVec2(100.0f * uiScale_, 0.0f))) {
            postSaveAction_ = PostSaveAction::None;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
}

#if defined(UAPMD_HAS_MCP_SERVER) || defined(__ANDROID__)
void MainWindow::renderAppSettingsWindow() {
    if (!show_app_settings_)
        return;

#if defined(__ANDROID__)
    constexpr float minimumWidth = 340.0f;
#else
    constexpr float minimumWidth = 280.0f;
#endif
    ImGui::SetNextWindowSizeConstraints(ImVec2(minimumWidth * uiScale_, 0.0f), ImVec2(FLT_MAX, FLT_MAX));
    if (ImGui::Begin("App Settings", &show_app_settings_)) {
#if defined(__ANDROID__)
        if (autosave_) {
            int seconds = autosave_->intervalSeconds();
            ImGui::SetNextItemWidth(115.0f * uiScale_);
            if (ImGui::InputInt("Autosave (seconds, or 0)", &seconds))
                autosave_->setIntervalSeconds(std::max(0, seconds));
        }
#endif
#if defined(UAPMD_HAS_MCP_SERVER) && defined(__EMSCRIPTEN__)
        ImGui::TextDisabled("MCP  (WebAssembly)");
        ImGui::Separator();
        ImGui::TextWrapped("MCP is always active as a JavaScript export.");
        ImGui::Spacing();
        ImGui::TextUnformatted("JSON-RPC call:");
        ImGui::TextUnformatted("  Module.ccall(");
        ImGui::TextUnformatted("    'uapmd_mcp_call',");
        ImGui::TextUnformatted("    'string',['string'],[req])");
        ImGui::Spacing();
        ImGui::TextUnformatted("JS eval:");
        ImGui::TextUnformatted("  Module.ccall(");
        ImGui::TextUnformatted("    'uapmd_eval',");
        ImGui::TextUnformatted("    'string',['string'],[code])");
#elif defined(UAPMD_HAS_MCP_SERVER)
        ImGui::SeparatorText("MCP");
#ifdef UAPMD_MCP_HAS_HTTP_SERVER
        // Mode selector — only meaningful on desktop.
        ImGui::Text("Mode:");
        ImGui::SameLine();
        remidy_imgui::metalRadioButton("Server", &mcpMode_, 0);
        ImGui::SameLine();
        remidy_imgui::metalRadioButton("Client", &mcpMode_, 1);
        ImGui::Separator();
#endif

        if (mcpMode_ == 0) {
#ifdef UAPMD_MCP_HAS_HTTP_SERVER
            ImGui::InputInt("Port", &mcpPort_);
            if (mcpPort_ < 1024)  mcpPort_ = 1024;
            if (mcpPort_ > 65535) mcpPort_ = 65535;
#endif
        } else {
            ImGui::TextUnformatted("Relay URL");
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
            ImGui::InputText("##mcpRelayUrl", mcpRelayUrl_, sizeof(mcpRelayUrl_));
            remidy_imgui::metalCheckbox("Auto-reconnect", &mcpAutoReconnect_);
        }

        ImGui::Separator();
        if (mcpServer_) {
            const auto status = mcpServer_->statusMessage();
            ImGui::TextUnformatted(status.c_str());
        }

        const bool running = mcpServer_ != nullptr;
        if (remidy_imgui::metalButton(running ? "Disconnect" : "Connect")) {
            if (running) {
                mcpServer_.reset();
            } else {
                if (mcpMode_ == 0) {
#ifdef UAPMD_MCP_HAS_HTTP_SERVER
                    mcpServer_ = std::make_unique<uapmd_app::McpServer>(mcpPort_);
#endif
                } else {
                    mcpServer_ = std::make_unique<uapmd_app::McpServer>(
                        std::string(mcpRelayUrl_), mcpAutoReconnect_);
                }
                if (mcpServer_)
                    mcpServer_->start();
            }
        }
#endif
    }
    ImGui::End();
}
#endif

void MainWindow::renderDeviceSettingsWindow() {
    if (!showDeviceSettingsWindow_) {
        return;
    }

    const std::string windowId = "DeviceSettings";
    setNextChildWindowSize(windowId, ImVec2(620.0f, 520.0f));
    if (ImGui::Begin("Settings", &showDeviceSettingsWindow_)) {
        updateChildWindowSizeState(windowId);
        updateAudioDeviceSettingsData();
        audioDeviceSettings_.render();
#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !(defined(__APPLE__) && TARGET_OS_IPHONE)
        auto* engine = uapmd_app::AppModel::instance().sequencer().engine();
        const auto workerCount = engine->audioWorkers().count();
        const auto workerLabel = workerCount == 0 ? std::string("Serial") : std::to_string(workerCount);
        if (remidy_imgui::metalBeginCombo("Audio Workers", workerLabel.c_str())) {
            const auto cpuCount = std::thread::hardware_concurrency();
            // Worker-pool diagnostics currently have a fixed capacity of 32
            // workers plus the coordinator. Preserve that engine bound while
            // making every useful machine-sized option available.
            const auto maximumWorkers = std::min(cpuCount == 0 ? 4u : cpuCount, 32u);
            std::array<uint32_t, 3> smallCounts{1, 2, 4};
            const auto select = [&](uint32_t count) {
                const auto label = count == 0 ? std::string("Serial") : std::to_string(count);
                if (UapmdSelectable(label.c_str(), workerCount == count)) {
                    audio_worker_settings_error_ = engine->audioWorkers().configure(count)
                        ? "" : "Could not configure audio workers.";
                }
            };
            select(0);
            for (const auto count : smallCounts)
                if (count <= maximumWorkers)
                    select(count);
            for (uint32_t count = 8; count <= maximumWorkers; count += 4)
                select(count);
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Process independent tracks concurrently. The default uses one quarter of the machine's CPU concurrency, up to four workers. Choices include 1, 2, 4, then every multiple of 4 up to the machine's CPU count (maximum 32). Incompatible graph providers or extensions retain serial processing.");
        if (!audio_worker_settings_error_.empty())
            ImGui::TextWrapped("%s", audio_worker_settings_error_.c_str());
        bool stopOnDeadline = engine->audioWorkers().stopOnDeadline();
        if (remidy_imgui::metalCheckbox("Stop audio engine on deadline overrun", &stopOnDeadline))
            engine->audioWorkers().setStopOnDeadline(stopOnDeadline);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Off by default for this session. Late audio blocks are silenced until workers finish, then processing resumes automatically. Enable to require a manual restart after a worker deadline overrun. Overruns are always logged.");
#endif
        ImGui::Separator();
        renderPlatformMidiConnections();
    }
    ImGui::End();
}

void MainWindow::renderPlatformMidiConnections() {
    auto& appModel = uapmd_app::AppModel::instance();
    auto* engine = appModel.sequencer().engine();
    if (!engine)
        return;

    struct TrackChoice {
        uapmd::ProjectObjectId id;
        std::string label;
    };
    std::vector<TrackChoice> tracks;
    const auto timelineTracks = appModel.getTimelineTracks();
    tracks.reserve(timelineTracks.size());
    for (size_t index = 0; index < timelineTracks.size(); ++index)
        if (const auto* track = timelineTracks[index])
            tracks.push_back({track->referenceId(), std::format("{}: {}", index, track->referenceId())});

    const auto renderConnections = [&]<typename Connect, typename Disconnect>(
        const char* title,
        const char* tableId,
        const std::vector<uapmd::MidiPortInfo>& ports,
        const std::vector<uapmd::MidiPortTrackConnection>& connections,
        std::string& selectedPortId,
        Connect&& connect,
        Disconnect&& disconnect) {
        const auto portLabel = [&ports](std::string_view portId) {
            const auto found = std::ranges::find(ports, portId, &uapmd::MidiPortInfo::id);
            return found == ports.end() ? std::string(portId) : found->displayName;
        };
        const auto trackLabel = [&tracks](std::string_view trackId) {
            const auto found = std::ranges::find(tracks, trackId, &TrackChoice::id);
            return found == tracks.end() ? std::string(trackId) : found->label;
        };

        ImGui::TextUnformatted(title);
        const float rowHeight = ImGui::GetFrameHeight() + ImGui::GetStyle().CellPadding.y * 2.0f;
        const float tableHeight = rowHeight * static_cast<float>(std::min<size_t>(connections.size() + 2, 8));
        if (ImGui::BeginTable(tableId, 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY,
                              ImVec2(0, tableHeight))) {
            ImGui::TableSetupColumn("Port");
            ImGui::TableSetupColumn("Action / Track");
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            for (size_t row = 0; row < connections.size(); ++row) {
                const auto& connection = connections[row];
                ImGui::PushID(static_cast<int>(row));
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                if (remidy_imgui::metalBeginCombo("##Port", portLabel(connection.portId).c_str())) {
                    for (size_t option = 0; option < ports.size(); ++option) {
                        const auto& port = ports[option];
                        const bool selected = port.id == connection.portId;
                        ImGui::PushID(static_cast<int>(option));
                        const bool chosen = UapmdSelectable(port.displayName.c_str(), selected);
                        ImGui::PopID();
                        if (chosen && !selected)
                            if (connect(port.id, connection.trackId))
                                disconnect(connection.portId, connection.trackId);
                        if (selected)
                            ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }

                ImGui::TableSetColumnIndex(1);
                if (remidy_imgui::metalBeginCombo("##Action", trackLabel(connection.trackId).c_str())) {
                    if (UapmdSelectable("(close)", false))
                        disconnect(connection.portId, connection.trackId);
                    for (size_t option = 0; option < tracks.size(); ++option) {
                        const auto& track = tracks[option];
                        const bool selected = track.id == connection.trackId;
                        ImGui::PushID(static_cast<int>(option));
                        const bool chosen = UapmdSelectable(track.label.c_str(), selected);
                        ImGui::PopID();
                        if (chosen && !selected)
                            if (connect(connection.portId, track.id))
                                disconnect(connection.portId, connection.trackId);
                        if (selected)
                            ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                ImGui::PopID();
            }

            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const auto portPreview = selectedPortId.empty() ? std::string("Select port") : portLabel(selectedPortId);
            if (remidy_imgui::metalBeginCombo("##NewPort", portPreview.c_str())) {
                for (size_t option = 0; option < ports.size(); ++option) {
                    const auto& port = ports[option];
                    ImGui::PushID(static_cast<int>(option));
                    const bool chosen = UapmdSelectable(port.displayName.c_str(), port.id == selectedPortId);
                    ImGui::PopID();
                    if (chosen)
                        selectedPortId = port.id;
                }
                ImGui::EndCombo();
            }
            ImGui::TableSetColumnIndex(1);
            if (remidy_imgui::metalBeginCombo("##NewAction", "(close)")) {
                for (size_t option = 0; option < tracks.size(); ++option) {
                    const auto& track = tracks[option];
                    ImGui::PushID(static_cast<int>(option));
                    const bool chosen = UapmdSelectable(track.label.c_str(), false);
                    ImGui::PopID();
                    if (chosen && !selectedPortId.empty())
                        connect(selectedPortId, track.id);
                }
                ImGui::EndCombo();
            }
            ImGui::EndTable();
        }
    };

    renderConnections(
        "MIDI Input Connections",
        "##MidiInputConnections",
        appModel.getMidiInputPorts(),
        engine->platformMidiInputConnections(),
        midi_input_port_id_,
        [engine](const std::string& portId, const uapmd::ProjectObjectId& trackId) {
            return engine->connectPlatformMidiInputToTrack(portId, trackId);
        },
        [engine](std::string_view portId, std::string_view trackId) {
            engine->disconnectPlatformMidiInputFromTrack(portId, trackId);
        });
    renderConnections(
        "MIDI Output Connections",
        "##MidiOutputConnections",
        appModel.getMidiOutputPorts(),
        engine->platformMidiOutputConnections(),
        midi_output_port_id_,
        [engine](const std::string& portId, const uapmd::ProjectObjectId& trackId) {
            return engine->connectPlatformMidiOutputToTrack(portId, trackId);
        },
        [engine](std::string_view portId, std::string_view trackId) {
            engine->disconnectPlatformMidiOutputFromTrack(portId, trackId);
        });
}

void MainWindow::renderVirtualMidiDevicesWindow() {
    if (!uapmd_app::AppModel::instance().virtualMidiDevicesEnabled())
        showVirtualMidiDevicesWindow_ = false;
    if (!showVirtualMidiDevicesWindow_) {
        return;
    }

    const std::string windowId = "AudioGraphEditor";
    setNextChildWindowSize(windowId, ImVec2(620.0f, 420.0f));
    if (ImGui::Begin("Virtual MIDI Devices", &showVirtualMidiDevicesWindow_)) {
        updateChildWindowSizeState(windowId);
        auto& appModel = uapmd_app::AppModel::instance();
        bool autoCreateDevices = appModel.autoCreateVirtualMidiDevices();
        if (remidy_imgui::metalCheckbox("Create virtual MIDI 2.0 devices automatically", &autoCreateDevices))
            appModel.setAutoCreateVirtualMidiDevices(autoCreateDevices);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Create devices for subsequently instantiated plugins. Use Enable or Disable below for existing instances.");
        const bool enableAll = remidy_imgui::metalButton("Enable All");
        ImGui::SameLine();
        const bool disableAll = remidy_imgui::metalButton("Disable All");
        if (enableAll || disableAll)
            if (auto* host = appModel.sequencer().engine()->pluginHost())
                for (const auto instanceId : host->instanceIds()) {
                    const auto instance = buildTrackInstanceInfo(instanceId);
                    if (!instance || instance->deviceInstantiating)
                        continue;
                    if (enableAll && instance->deviceSupported && !instance->deviceRunning)
                        handleEnableDevice(instanceId, instance->umpDeviceName);
                    else if (disableAll && instance->deviceRunning)
                        handleDisableDevice(instanceId);
                }
        trackList_.update();
        trackList_.render();
    }
    ImGui::End();
}

void MainWindow::handleTrackLayoutChange(const uapmd_app::AppModel::TrackLayoutChange& change) {
    timelineEditor_.handleTrackLayoutChange(change);
    trackList_.markDirty();
}

void MainWindow::renderCommandMenuItems(const uapmd_addin::CommandRegistry& registry) {
    const auto commands = registry.commands();
    if (commands.empty())
        return;
    ImGui::Separator();
    for (auto* command : commands) {
        if (!command)
            continue;
        const bool enabled = command->enabled();
        if (!enabled)
            ImGui::BeginDisabled();
        const auto label = std::string(command->title()) + "##" + std::string(command->id());
        renderAddinCommand(label.c_str(), dynamic_cast<uapmd_addin::CommandChoices*>(command),
                           nullptr, [command] { command->invoke(); });
        if (!enabled)
            ImGui::EndDisabled();
    }
}

void MainWindow::handleUndo() {
    uapmd_app::AppModel::instance().undo(
        [this](std::string error) {
            // A plug-in can still be asynchronously committing its creation
            // history when a shortcut event from the same frame arrives. The
            // model rejects that race deliberately; do not turn it into a
            // blocking native error dialog, which makes the app look hung.
            if (!error.empty() && error != "A plug-in mutation is still completing")
                platformError("Undo Failed", error);
            else if (error.empty())
                timelineEditor_.refreshAfterHistoryMutation();
        });
}

void MainWindow::handleRedo() {
    uapmd_app::AppModel::instance().redo(
        [this](std::string error) {
            if (!error.empty() && error != "A plug-in mutation is still completing")
                platformError("Redo Failed", error);
            else if (error.empty())
                timelineEditor_.refreshAfterHistoryMutation();
        });
}

void MainWindow::update() {
    panel_registry_.update();
    if (auto* provider = uapmd_app::AppModel::instance().documentProvider())
        provider->tick();
}

void MainWindow::applySystemUiScale(float scale) {
    if (scale <= 0.0f)
        return;
    const float clamped = std::clamp(scale, 0.5f, 4.0f);
    const float snapped = snapScaleToOption(clamped);
    if (std::fabs(snapped - uiScale_) < 0.01f)
        return;
    applyUiScale(snapped);
    requestWindowResize();
}

void MainWindow::setSafeAreaInsets(const float insets[4]) {
    safeAreaInsets_[0] = insets[0];
    safeAreaInsets_[1] = insets[1];
    safeAreaInsets_[2] = insets[2];
    safeAreaInsets_[3] = insets[3];
}

void MainWindow::applyUiScale(float scale) {
    uiScale_ = std::clamp(scale, 0.5f, 4.0f);

    ImGuiStyle& style = ImGui::GetStyle();
    style = baseStyle_;
    style.ScaleAllSizes(uiScale_);

    applyFontScaling();
    uiScaleDirty_ = true;
}

void MainWindow::requestWindowResize() {
    ImGuiIO& io = ImGui::GetIO();
    if (baseWindowSize_.x <= 0.0f || baseWindowSize_.y <= 0.0f) {
        if (io.DisplaySize.x > 0.0f && io.DisplaySize.y > 0.0f) {
            baseWindowSize_.x = io.DisplaySize.x / std::max(uiScale_, 0.0001f);
            baseWindowSize_.y = io.DisplaySize.y / std::max(uiScale_, 0.0001f);
        }
    }

    requestedWindowSize_.x = std::max(200.0f, baseWindowSize_.x * uiScale_);
    requestedWindowSize_.y = std::max(200.0f, baseWindowSize_.y * uiScale_);
    windowSizeRequestPending_ = true;
    waitingForWindowResize_ = true;
}

bool MainWindow::consumePendingWindowResize(ImVec2& size) {
    if (!windowSizeRequestPending_) {
        return false;
    }
    size = requestedWindowSize_;
    windowSizeRequestPending_ = false;
    return true;
}

void MainWindow::captureFontScales() {
    auto& io = ImGui::GetIO();
    baseFontScales_.clear();
    baseFontScales_.reserve(static_cast<size_t>(io.Fonts->Fonts.Size));
    for (int i = 0; i < io.Fonts->Fonts.Size; ++i) {
        baseFontScales_.push_back(io.Fonts->Fonts[i]->Scale);
    }
    fontScalesCaptured_ = true;
}

void MainWindow::applyFontScaling() {
    auto& io = ImGui::GetIO();
    if (!fontScalesCaptured_ || baseFontScales_.size() != static_cast<size_t>(io.Fonts->Fonts.Size)) {
        captureFontScales();
    }
    for (int i = 0; i < io.Fonts->Fonts.Size; ++i) {
        io.Fonts->Fonts[i]->Scale = baseFontScales_[i] * uiScale_;
    }
    io.FontGlobalScale = 1.0f;
}

void MainWindow::setNextChildWindowSize(const std::string& id, ImVec2 defaultBaseSize) {
    auto& state = childWindowSizes_[id];
    if (state.baseSize.x <= 0.0f || state.baseSize.y <= 0.0f) {
        state.baseSize = defaultBaseSize;
    }
    ImVec2 desired = ImVec2(state.baseSize.x * uiScale_, state.baseSize.y * uiScale_);
    ImGuiCond cond = uiScaleDirty_ ? ImGuiCond_Always : ImGuiCond_FirstUseEver;
    ImGui::SetNextWindowSize(desired, cond);
    if (uiScaleDirty_) {
        state.waitingForResize = true;
    }
}

void MainWindow::updateChildWindowSizeState(const std::string& id) {
    auto it = childWindowSizes_.find(id);
    if (it == childWindowSizes_.end()) {
        return;
    }

    auto& state = it->second;
    ImVec2 size = ImGui::GetWindowSize();
    constexpr float epsilon = 1.0f;
    if (state.waitingForResize) {
        ImVec2 target = ImVec2(state.baseSize.x * uiScale_, state.baseSize.y * uiScale_);
        if (std::fabs(size.x - target.x) < epsilon && std::fabs(size.y - target.y) < epsilon) {
            state.waitingForResize = false;
        }
    } else if (std::fabs(size.x - state.lastSize.x) > epsilon ||
               std::fabs(size.y - state.lastSize.y) > epsilon) {
        if (uiScale_ > 0.0f) {
            state.baseSize.x = size.x / uiScale_;
            state.baseSize.y = size.y / uiScale_;
        }
    }
    state.lastSize = size;
}

bool MainWindow::handlePluginResizeRequest(int32_t instanceId, uint32_t width, uint32_t height) {
    auto windowIt = pluginWindows_.find(instanceId);
    if (windowIt == pluginWindows_.end())
        return false;

    auto* window = windowIt->second.get();
    if (!window)
        return false;

    auto& bounds = pluginWindowBounds_[instanceId];
    remidy::gui::Bounds currentBounds = bounds;
    // Keep existing x/y from stored bounds; containers report size via our own state
    bounds.width = static_cast<int>(width);
    bounds.height = static_cast<int>(height);

    pluginWindowResizeIgnore_.insert(instanceId);

    auto& sequencer = uapmd_app::AppModel::instance().sequencer();
    bool success = true;
    remidy::EventLoop::runTaskOnMainThread([window, &bounds, &success]() {
        if (!window) {
            success = false;
            return;
        }
        window->resize(bounds.width, bounds.height);
    });

    if (!success)
        pluginWindowResizeIgnore_.erase(instanceId);

    auto* instance = sequencer.engine()->getPluginInstance(instanceId);
    if (!instance->setUISize(width, height)) {
        uint32_t adjustedWidth = width;
        uint32_t adjustedHeight = height;
        if (instance->getUISize(adjustedWidth, adjustedHeight)) {
            pluginWindowBounds_[instanceId].width = static_cast<int>(adjustedWidth);
            pluginWindowBounds_[instanceId].height = static_cast<int>(adjustedHeight);
            pluginWindowResizeIgnore_.insert(instanceId);
            remidy::EventLoop::runTaskOnMainThread([window, w = static_cast<int>(adjustedWidth), h = static_cast<int>(adjustedHeight)]() {
                if (!window)
                    return;
                window->resize(w, h);
            });
        }
    }

    return success;
}

void MainWindow::onPluginWindowResized(int32_t instanceId) {
    auto windowIt = pluginWindows_.find(instanceId);
    if (windowIt == pluginWindows_.end())
        return;

    // Check if this resize should be ignored (programmatic resize from plugin)
    // Don't erase yet - we only erase after processing a real user resize
    if (pluginWindowResizeIgnore_.find(instanceId) != pluginWindowResizeIgnore_.end()) {
        // Erase from ignore set so the next user resize will be processed
        pluginWindowResizeIgnore_.erase(instanceId);
        return;
    }

    auto* window = windowIt->second.get();
    if (!window)
        return;

    remidy::gui::Bounds currentBounds = pluginWindowBounds_[instanceId];

    auto& sequencer = uapmd_app::AppModel::instance().sequencer();
    pluginWindowBounds_[instanceId] = currentBounds;

    const uint32_t currentWidth = static_cast<uint32_t>(std::max(currentBounds.width, 0));
    const uint32_t currentHeight = static_cast<uint32_t>(std::max(currentBounds.height, 0));

    auto* instance = sequencer.engine()->getPluginInstance(instanceId);
    instance->setUISize(currentWidth, currentHeight);

    // Check if the plugin adjusted the size
    uint32_t adjustedWidth = currentWidth;
    uint32_t adjustedHeight = currentHeight;
    if (!instance->getUISize(adjustedWidth, adjustedHeight))
        return;

    if (adjustedWidth == currentWidth && adjustedHeight == currentHeight)
        return;

    pluginWindowBounds_[instanceId].width = static_cast<int>(adjustedWidth);
    pluginWindowBounds_[instanceId].height = static_cast<int>(adjustedHeight);
    pluginWindowResizeIgnore_.insert(instanceId);

    remidy::EventLoop::runTaskOnMainThread([window, w = static_cast<int>(adjustedWidth), h = static_cast<int>(adjustedHeight)]() {
        if (!window)
            return;
        window->resize(w, h);
    });
}

void MainWindow::onPluginWindowClosed(int32_t instanceId) {
    // Route the close request through AppModel so that all hide callbacks run
    // and our ContainerWindow visibility state stays in sync with the overlay.
    uapmd_app::AppModel::instance().hidePluginUI(instanceId);
}

bool MainWindow::fetchPluginUISize(int32_t instanceId, uint32_t &width, uint32_t &height) {
    auto& sequencer = uapmd_app::AppModel::instance().sequencer();
    auto* instance = sequencer.engine()->getPluginInstance(instanceId);
    if (!instance->hasUISupport())
        return false;
    return instance->getUISize(width, height);
}

void MainWindow::updateAudioDeviceSettingsData() {
    // Update sample rates for the selected devices
    auto manager = uapmd::AudioIODeviceManager::instance();
    audioDeviceSettings_.setUseAutoBufferSize(uapmd_app::AppModel::instance().autoBufferSizeEnabled());

    // Get selected device indices
    int selectedInput = audioDeviceSettings_.getSelectedInputDevice();
    int selectedOutput = audioDeviceSettings_.getSelectedOutputDevice();

    // An empty name queries the system default when the selected index is -1.
    auto devices = manager->devices();

    std::string inputDeviceName;
    std::string outputDeviceName;

    const bool inputDisabled = selectedInput == uapmd_app_gui::AudioDeviceSettings::kInputDisabledIndex;

    if (!inputDisabled) {
        int inputIndex = 0;
        for (auto& d : devices) {
            if (d.directions & UAPMD_AUDIO_DIRECTION_INPUT) {
                if (inputIndex == selectedInput) {
                    inputDeviceName = d.name;
                    break;
                }
                inputIndex++;
            }
        }
    }

    int outputIndex = 0;
    for (auto& d : devices) {
        if (d.directions & UAPMD_AUDIO_DIRECTION_OUTPUT) {
            if (outputIndex == selectedOutput) {
                outputDeviceName = d.name;
                break;
            }
            outputIndex++;
        }
    }

    // Get sample rates for selected devices. No input device is queried when input is disabled.
    auto inputSampleRates = inputDisabled
        ? std::vector<uint32_t>{}
        : manager->getDeviceSampleRates(inputDeviceName, UAPMD_AUDIO_DIRECTION_INPUT);
    auto outputSampleRates = manager->getDeviceSampleRates(outputDeviceName, UAPMD_AUDIO_DIRECTION_OUTPUT);

    audioDeviceSettings_.setInputAvailableSampleRates(inputSampleRates);
    audioDeviceSettings_.setOutputAvailableSampleRates(outputSampleRates);

    // Let the driver constrain the buffer size list (e.g. Web Audio requires multiples of 128).
    auto availBufSizes = manager->getAvailableBufferSizes();
    if (!availBufSizes.empty())
        audioDeviceSettings_.setAvailableBufferSizes(availBufSizes);
}


std::optional<TrackInstance> MainWindow::buildTrackInstanceInfo(int32_t instanceId) {
    auto& sequencer = uapmd_app::AppModel::instance().sequencer();
    auto* instance = sequencer.engine()->getPluginInstance(instanceId);
    if (!instance) {
        return std::nullopt;
    }

    int32_t trackIndex = sequencer.engine()->findTrackIndexForInstance(instanceId);
    std::string pluginName = instance->displayName();
    std::string pluginFormat = instance->formatName();

    if (umpDeviceNameBuffers_.find(instanceId) == umpDeviceNameBuffers_.end()) {
        // Initialize the buffer from device state label if available, otherwise use default
        std::string initialName;
        bool labelFound = false;

        auto deviceState = uapmd_app::AppModel::instance().getDeviceForInstance(instanceId);
        if (deviceState && *deviceState) {
            std::lock_guard guard((*deviceState)->mutex);
            if (!(*deviceState)->label.empty()) {
                initialName = (*deviceState)->label;
                labelFound = true;
            }
        }

        if (!labelFound) {
            initialName = std::format("{} [{}]", pluginName, pluginFormat);
            if (trackIndex >= 0)
                initialName += std::format(" T{}", trackIndex + 1);
            else if (trackIndex == uapmd::kMasterTrackIndex)
                initialName += " Master";
        }

        umpDeviceNameBuffers_[instanceId] = {};
        std::strncpy(umpDeviceNameBuffers_[instanceId].data(), initialName.c_str(),
                     umpDeviceNameBuffers_[instanceId].size() - 1);
        umpDeviceNameBuffers_[instanceId][umpDeviceNameBuffers_[instanceId].size() - 1] = '\0';
    }

    bool deviceRunning = false;
    bool deviceExists = false;
    bool deviceInstantiating = false;
    bool deviceSupported = false;

    auto deviceState = uapmd_app::AppModel::instance().getDeviceForInstance(instanceId);
    if (deviceState && *deviceState) {
        std::lock_guard guard((*deviceState)->mutex);
        deviceExists = true;
        deviceRunning = (*deviceState)->running;
        deviceInstantiating = (*deviceState)->instantiating;
        deviceSupported = uapmd::midiApiSupportsDynamicUmpEndpoints((*deviceState)->apiName);
    }

    TrackInstance ti;
    ti.instanceId = instanceId;
    ti.trackIndex = trackIndex;
    ti.pluginName = pluginName;
    ti.pluginFormat = pluginFormat;
    ti.umpDeviceName = std::string(umpDeviceNameBuffers_[instanceId].data());
    ti.hasUI = instance->hasUISupport();
    // Check if UI is actually visible by checking our visibility tracking
    // We track this ourselves because instance->isUIVisible() may not be reliable
    auto visIt = pluginWindowVisible_.find(instanceId);
    ti.uiVisible = (visIt != pluginWindowVisible_.end() && visIt->second);
    ti.detailsVisible = timelineEditor_.instanceDetails().isVisible(instanceId);
    ti.deviceRunning = deviceRunning;
    ti.deviceExists = deviceExists;
    ti.deviceInstantiating = deviceInstantiating;
    ti.deviceSupported = deviceSupported;

    return ti;
}

void MainWindow::refreshDeviceList() {
    std::vector<std::string> inputDevices;
    std::vector<std::string> outputDevices;

    auto manager = uapmd::AudioIODeviceManager::instance();
    auto devices = manager->devices();

    for (auto& d : devices) {
        if (d.directions & UAPMD_AUDIO_DIRECTION_INPUT) {
            inputDevices.push_back(d.name);
        }
        if (d.directions & UAPMD_AUDIO_DIRECTION_OUTPUT) {
            outputDevices.push_back(d.name);
        }
    }

    audioDeviceSettings_.setInputDevices(inputDevices);
    audioDeviceSettings_.setOutputDevices(outputDevices);

    // Reset selection if out of bounds FIRST
    int selectedInput = audioDeviceSettings_.getSelectedInputDevice();
    int selectedOutput = audioDeviceSettings_.getSelectedOutputDevice();

    if (selectedInput >= static_cast<int>(inputDevices.size()))
        audioDeviceSettings_.setSelectedInputDevice(-1);
    if (selectedOutput >= static_cast<int>(outputDevices.size()))
        audioDeviceSettings_.setSelectedOutputDevice(-1);

    // Get sample rates from the opened audio device and update the UI
    updateAudioDeviceSettingsData();
}

void MainWindow::handleAudioDeviceChange() {
    // Get selected device indices
    int selectedInput = audioDeviceSettings_.getSelectedInputDevice();
    int selectedOutput = audioDeviceSettings_.getSelectedOutputDevice();

    // Get selected sample rate (use output sample rate as the primary)
    uint32_t sampleRate = static_cast<uint32_t>(audioDeviceSettings_.getOutputSampleRate());

    const bool useAutoBuffer = audioDeviceSettings_.isAutoBufferSizeEnabled();
    uapmd_app::AppModel::instance().setAutoBufferSizeEnabled(useAutoBuffer);

    // Get selected buffer size (ignored when auto buffer mode is enabled)
    uint32_t bufferSize = useAutoBuffer
        ? 0u
        : static_cast<uint32_t>(audioDeviceSettings_.getBufferSize());

    // Update the UI with sample rates for the newly selected device
    updateAudioDeviceSettingsData();

    // Reconfigure the audio device in the sequencer with the selected device indices, sample rate, and buffer size
    auto& sequencer = uapmd_app::AppModel::instance().sequencer();
    if (!sequencer.reconfigureAudioDevice(selectedInput, selectedOutput, sampleRate, bufferSize)) {
        std::cerr << "Failed to reconfigure audio device" << std::endl;
    } else {
        std::cout << std::format("Audio device reconfigured: Input Index={}, Output Index={}, Sample Rate={}, Buffer Size={}",
                                selectedInput,
                                selectedOutput,
                                sampleRate,
                                bufferSize) << std::endl;
        uapmd_app::AppModel::instance().updateAudioDeviceSettings(static_cast<int32_t>(sampleRate), bufferSize);
    }
}

void MainWindow::applyDeviceSettings() {
    // TODO: Apply settings to the actual audio system
    // This would typically involve:
    // - Stopping current audio
    // - Reconfiguring the audio system with new settings
    // - Restarting audio

    std::cout << std::format("Applied audio settings: Input Index={}, Output Index={}, Input SR={}, Output SR={}, BS={}",
                            audioDeviceSettings_.getSelectedInputDevice(),
                            audioDeviceSettings_.getSelectedOutputDevice(),
                            audioDeviceSettings_.getInputSampleRate(),
                            audioDeviceSettings_.getOutputSampleRate(),
                            audioDeviceSettings_.getBufferSize()) << std::endl;
}

void MainWindow::refreshInstances() {
    // Get actual instance list from sequencer
    auto& sequencer = uapmd_app::AppModel::instance().sequencer();
    auto instances = sequencer.engine()->pluginHost()->instanceIds();

    for (auto it = pluginWindows_.begin(); it != pluginWindows_.end();) {
        if (std::find(instances.begin(), instances.end(), it->first) == instances.end()) {
#if defined(__ANDROID__)
            android_plugin_editors_.erase(it->first);
#endif
            it = pluginWindows_.erase(it);
        } else {
            ++it;
        }
    }
#if UAPMD_HAS_JSFX
    for (auto it = framebufferPanels_.begin(); it != framebufferPanels_.end();) {
        if (std::find(instances.begin(), instances.end(), it->first) == instances.end()) {
            // The plugin is already gone, so the editor must not call back into it.
            it->second->forgetPlugin();
            it = framebufferPanels_.erase(it);
        } else {
            ++it;
        }
    }
#endif
    for (auto it = pluginWindowEmbedded_.begin(); it != pluginWindowEmbedded_.end();) {
        if (std::find(instances.begin(), instances.end(), it->first) == instances.end()) {
            it = pluginWindowEmbedded_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = pluginWindowBounds_.begin(); it != pluginWindowBounds_.end();) {
        if (std::find(instances.begin(), instances.end(), it->first) == instances.end()) {
            it = pluginWindowBounds_.erase(it);
        } else {
            ++it;
        }
    }
    timelineEditor_.instanceDetails().pruneInvalidInstances(instances);
    std::vector<int32_t> resizeIgnoreRemove{};
    resizeIgnoreRemove.reserve(pluginWindowResizeIgnore_.size());
    for (auto id : pluginWindowResizeIgnore_) {
        if (std::find(instances.begin(), instances.end(), id) == instances.end())
            resizeIgnoreRemove.push_back(id);
    }
    for (auto id : resizeIgnoreRemove)
        pluginWindowResizeIgnore_.erase(id);

}

void MainWindow::refreshPluginList() {
    std::vector<remidy_imgui::PluginEntry> plugins;

    auto* host = uapmd_app::AppModel::instance().sequencer().engine()->pluginHost();
    if (!host) {
        timelineEditor_.pluginSelector().setPlugins(plugins);
        return;
    }

    auto rawEntries = host->pluginCatalogEntries();
    plugins.reserve(rawEntries.size());
    for (auto& plugin : rawEntries) {
        plugins.push_back({
            .format = plugin.format(),
            .id = plugin.pluginId(),
            .name = plugin.displayName(),
            .vendor = plugin.vendorName(),
            .bundle = plugin.bundlePath().string()
        });
    }

    timelineEditor_.pluginSelector().setPlugins(plugins);
}

void MainWindow::savePluginState(int32_t instanceId) {
    auto& sequencer = uapmd_app::AppModel::instance().sequencer();
    auto instance = sequencer.engine()->getPluginInstance(instanceId);

    std::string defaultFilename = std::format("{}.{}.state",
                                              instance->displayName(),
                                              instance->formatName());
    std::ranges::replace(defaultFilename, ' ', '_');

    std::vector<uapmd::DocumentFilter> filters{
        {"Plugin State Files", {}, {"*.state"}},
        {"All Files", {}, {"*"}}
    };

    uapmd_app::AppModel::instance().documentProvider()->pickSaveDocument(
        defaultFilename,
        filters,
        [instanceId](uapmd::DocumentPickResult pickResult) {
            if (!pickResult.success || pickResult.handles.empty())
                return;
            uapmd_app::AppModel::instance().savePluginState(
                instanceId, pickResult.handles[0],
                [](uapmd_app::AppModel::PluginStateResult result) {
                    if (!result.success)
                        platformError("Save Failed",
                                      std::format("Failed to save plugin state:\n{}", result.error));
                });
        }
    );
}

void MainWindow::loadPluginState(int32_t instanceId) {
    std::vector<uapmd::DocumentFilter> filters{
        {"Plugin State Files", {}, {"*.state"}},
        {"All Files", {}, {"*"}}
    };

    uapmd_app::AppModel::instance().documentProvider()->pickOpenDocuments(
        filters,
        false,
        [this, instanceId](uapmd::DocumentPickResult pickResult) {
            if (!pickResult.success || pickResult.handles.empty())
                return;
            uapmd_app::AppModel::instance().loadPluginState(
                instanceId, pickResult.handles[0],
                [this, instanceId](uapmd_app::AppModel::PluginStateResult result) {
                    if (!result.success) {
                        platformError("Load Failed",
                                      std::format("Failed to load plugin state:\n{}", result.error));
                        return;
                    }
                    timelineEditor_.instanceDetails().refreshParametersForInstance(instanceId);
                });
        }
    );
}

void MainWindow::createPluginInstance(const std::string& format, const std::string& pluginId, int32_t trackIndex) {
    uapmd_app::AppModel::PluginInstanceConfig config;

    // Use AppModel's unified creation method with a completion callback
    // to show details window for GUI-initiated creation
    uapmd_app::AppModel::instance().createPluginInstanceAsync(format, pluginId, trackIndex, config,
        [this](const uapmd_app::AppModel::PluginInstanceResult& result) {
            // Only show details on successful creation
            if (result.error.empty() && result.instanceId >= 0) {
                timelineEditor_.instanceDetails().showWindow(result.instanceId);
            }
        });
}


void MainWindow::handleShowUI(int32_t instanceId) {
    auto& sequencer = uapmd_app::AppModel::instance().sequencer();
    auto* instance = sequencer.engine()->getPluginInstance(instanceId);
    if (!instance) return;

    std::string pluginName = instance->displayName();
    std::string pluginFormat = instance->formatName();

#if UAPMD_HAS_JSFX
    // A plugin whose editor is a pixel buffer has no view to put inside a container
    // window, so it gets one of our own windows instead.
    if (auto* framebufferUI = dynamic_cast<uapmd_plugin_hosting::PluginFramebufferUIExtension*>(
            instance->extension(uapmd_plugin_hosting::kPluginFramebufferUIExtensionId))) {
        if (framebufferPanels_.find(instanceId) == framebufferPanels_.end()) {
            std::string windowTitle = pluginName + " (" + pluginFormat + ")###jsfx-editor-" +
                                      std::to_string(instanceId);
            framebufferPanels_[instanceId] =
                    std::make_unique<uapmd_app::JsfxEditorPanel>(instanceId, windowTitle, framebufferUI);
        }
        instance->createUI(false, nullptr, {});
        instance->showUI();
        return;
    }
#endif

    // Create container window if needed
    auto windowIt = pluginWindows_.find(instanceId);
    remidy::gui::ContainerWindow* container = nullptr;
    if (windowIt == pluginWindows_.end()) {
        std::string windowTitle = pluginName + " (" + pluginFormat + ")";
        auto w = remidy::gui::ContainerWindow::create(windowTitle.c_str(), 800, 600, [this, instanceId]() {
            onPluginWindowClosed(instanceId);
        });
        container = w.get();
        w->setResizeCallback([this, instanceId](int width, int height) {
            pluginWindowBounds_[instanceId].width = width;
            pluginWindowBounds_[instanceId].height = height;
            onPluginWindowResized(instanceId);
        });
        pluginWindows_[instanceId] = std::move(w);
        pluginWindowBounds_[instanceId] = remidy::gui::Bounds{100, 100, 800, 600};
    } else {
        container = windowIt->second.get();
        if (pluginWindowBounds_.find(instanceId) == pluginWindowBounds_.end())
            pluginWindowBounds_[instanceId] = remidy::gui::Bounds{100, 100, 800, 600};
    }

    if (!container) {
        std::cout << "Failed to create container window for instance " << instanceId << std::endl;
        return;
    }

#if defined(__ANDROID__)
    auto& editor = android_plugin_editors_[instanceId];
    if (!editor)
        editor = std::make_shared<AndroidPluginEditor>(container->getHandle(), pluginName + " (" + pluginFormat + ")");
    editor->raise();
#endif
    container->show(true);
    void* parentHandle = container->getHandle();

    // Check if we need to create the UI (first time) or just show it (after hide)
    bool needsCreate = (pluginWindowEmbedded_.find(instanceId) == pluginWindowEmbedded_.end());

    // Call AppModel to create/show the UI - it will handle createUI() (if needed) and showUI()
    uapmd_app::AppModel::instance().showPluginUI(instanceId, needsCreate, false, parentHandle,
        [this, instanceId](uint32_t w, uint32_t h){ return handlePluginResizeRequest(instanceId, w, h); });

    // UI visibility is updated from AppModel::uiShown after create/show succeeds.
}

void MainWindow::handleHideUI(int32_t instanceId) {
    // AppModel::hidePluginUI() has already called instance->hideUI()
    // We just need to hide the window container - keep it so we can show again later
    auto windowIt = pluginWindows_.find(instanceId);
    if (windowIt != pluginWindows_.end()) {
        windowIt->second->show(false);
    }

    // Mark as not visible
    pluginWindowVisible_[instanceId] = false;

    // DO NOT erase pluginWindows_ or pluginWindowEmbedded_
    // The plugin UI and container still exist, just hidden
    // They will be destroyed when the plugin instance is actually removed
}

void MainWindow::handleEnableDevice(int32_t instanceId, const std::string& deviceName) {
    // Update device label in AppModel
    uapmd_app::AppModel::instance().updateDeviceLabel(instanceId, deviceName);

    // Enable device (AppModel will update state and trigger callback for UI refresh)
    uapmd_app::AppModel::instance().enableUmpDevice(instanceId, deviceName);
}

void MainWindow::handleDisableDevice(int32_t instanceId) {
    // Disable device (AppModel will update state and trigger callback for UI refresh)
    uapmd_app::AppModel::instance().disableUmpDevice(instanceId);
}

void MainWindow::handleRemoveInstance(int32_t instanceId) {
    // Remove the plugin instance from AppModel
    // This will:
    // 1. Hide and destroy plugin UI (in AppModel)
    // 2. Remove virtual MIDI device (in AppModel)
    // 3. Remove from sequencer (in AppModel)
    // 4. Trigger instanceRemoved callback which cleans up UI windows and devices list
    uapmd_app::AppModel::instance().removePluginInstance(instanceId);

    std::cout << "Removed plugin instance: " << instanceId << std::endl;
}

// Sequence Editor helpers
void MainWindow::handleSaveProject() {
    std::vector<uapmd::DocumentFilter> filters{
        {"UAPMD Project Archive", {}, {"*.uapmdz"}},
        {"All Files", {}, {"*"}}
    };

    uapmd_app::AppModel::instance().documentProvider()->pickSaveDocument(
        "project.uapmdz",
        filters,
        [this](uapmd::DocumentPickResult pickResult) {
            if (!pickResult.success || pickResult.handles.empty()) {
#if defined(__ANDROID__)
                if (postSaveAction_ == PostSaveAction::LoadFromAutosave)
                    cancelLoadAutosave();
#endif
                postSaveAction_ = PostSaveAction::None;
                return;
            }

            auto handle = pickResult.handles[0];

            uapmd_app::AppModel::instance().saveProjectToDocument(
                std::move(handle),
                [this](uapmd::DocumentIOResult ioResult) {
                    if (!ioResult.success) {
#if defined(__ANDROID__)
                        if (postSaveAction_ == PostSaveAction::LoadFromAutosave)
                            cancelLoadAutosave();
#endif
                        postSaveAction_ = PostSaveAction::None;
                        platformError("Save Failed", ioResult.error);
                        return;
                    }
                    if (!save_warning_.empty())
                        platformWarning("Project Saved with Warnings", save_warning_);
                    const auto pending = postSaveAction_;
                    postSaveAction_ = PostSaveAction::None;
                    switch (pending) {
                        case PostSaveAction::Close:
                            closeRequested_ = false;
                            isOpen_ = false;
                            break;
                        case PostSaveAction::NewProject:
                            startNewProject();
                            break;
#if defined(__ANDROID__)
                        case PostSaveAction::LoadFromAutosave:
                            startLoadAutosave();
                            break;
#endif
                        case PostSaveAction::None:
                            break;
                    }
                });
        }
    );
}

void MainWindow::handleNewProject() {
    if (uapmd_app::AppModel::instance().sequencer().engine()->isProjectDirty()) {
        showNewProjectDialog_ = true;
        return;
    }
    startNewProject();
}

void MainWindow::startNewProject() {
    auto& appModel = uapmd_app::AppModel::instance();
    // Replacing the project tears down every plugin instance, so the audio
    // engine stops for it exactly as it does for a load.
    const bool wasEnabled = appModel.isAudioEngineEnabled();
    if (wasEnabled)
        appModel.setAudioEngineEnabled(false);
    appModel.newProject([wasEnabled](uapmd_app::AppModel::ProjectResult result) {
        if (wasEnabled)
            uapmd_app::AppModel::instance().setAudioEngineEnabled(true);
        if (!result.success) {
            platformError("New Project Failed", result.error);
            return;
        }
        // GUI refresh happens generically via AppModel::projectLoaded,
        // registered in the constructor.
    });
}

void MainWindow::handleLoadProject() {
    std::vector<uapmd::DocumentFilter> filters{
        {"UAPMD Project Archive", {}, {"*.uapmdz"}},
        {"Legacy UAPMD Project", {}, {"*.uapmd"}},
        {"All Files", {}, {"*"}}
    };

    uapmd_app::AppModel::instance().documentProvider()->pickOpenDocuments(
        filters,
        false,
        [](uapmd::DocumentPickResult pickResult) {
            if (!pickResult.success || pickResult.handles.empty())
                return;
            uapmd_app::AppModel::instance().loadProjectFromDocument(pickResult.handles[0],
                [](uapmd_app::AppModel::ProjectResult result) {
                    if (!result.success) {
                        platformError("Load Failed", result.error);
                        return;
                    }
                    // GUI refresh (including the initial timeline view) happens generically
                    // via AppModel::projectLoaded, registered in the constructor -- fires
                    // for any successful load, GUI-initiated or scripted.
                });
        }
    );
}

#if defined(__ANDROID__)
void MainWindow::handleLoadAutosave() {
    autosave_->setPaused(true);
    if (uapmd_app::AppModel::instance().sequencer().engine()->isProjectDirty()) {
        confirm_autosave_load_ = true;
        return;
    }
    startLoadAutosave();
}

void MainWindow::startLoadAutosave() {
    loading_autosave_ = true;
    remidy::EventLoop::enqueueTaskOnMainThread([this] {
        autosave_->load([this](uapmd_app::AppModel::ProjectResult result) {
            loading_autosave_ = false;
            autosave_->setPaused(false);
            if (!result.success)
                autosave_load_error_ = std::move(result.error);
        });
    });
}

void MainWindow::cancelLoadAutosave() {
    autosave_->setPaused(false);
}

void MainWindow::renderLoadAutosaveDialog() {
    constexpr auto confirmTitle = "Load from autosave##confirmAutosave";
    if (confirm_autosave_load_) {
        ImGui::OpenPopup(confirmTitle);
        confirm_autosave_load_ = false;
    }

    if (ImGui::BeginPopupModal(confirmTitle, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("The current project has unsaved changes.\nLoading the autosave replaces it.");
        if (remidy_imgui::metalButton("Save Project")) {
            postSaveAction_ = PostSaveAction::LoadFromAutosave;
            handleSaveProject();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (remidy_imgui::metalButton("Discard")) {
            startLoadAutosave();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (remidy_imgui::metalButton("Cancel")) {
            cancelLoadAutosave();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (loading_autosave_ && !ImGui::IsPopupOpen("Loading autosave"))
        ImGui::OpenPopup("Loading autosave");
    if (ImGui::BeginPopupModal("Loading autosave", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (loading_autosave_)
            ImGui::TextUnformatted("Restoring project and plug-ins…");
        else
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (!autosave_load_error_.empty() && !loading_autosave_
        && !ImGui::IsPopupOpen("Load Autosave Failed"))
        ImGui::OpenPopup("Load Autosave Failed");
    if (ImGui::BeginPopupModal("Load Autosave Failed", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 340.0f * uiScale_);
        ImGui::TextUnformatted(autosave_load_error_.c_str());
        ImGui::PopTextWrapPos();
        if (remidy_imgui::metalButton("OK")) {
            autosave_load_error_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}
#endif

void MainWindow::toggleTheme() {
    currentTheme_ = (currentTheme_ == remidy_imgui::ThemeMode::Dark) ? remidy_imgui::ThemeMode::Light : remidy_imgui::ThemeMode::Dark;
    applyTheme(currentTheme_);
}

void MainWindow::applyTheme(remidy_imgui::ThemeMode mode) {
    currentTheme_ = mode;
    remidy_imgui::SetupImGuiStyle(mode);
    baseStyle_ = ImGui::GetStyle();
    applyUiScale(uiScale_);
    timelineEditor_.sequenceEditor().invalidateTimeline();
}

}  // namespace uapmd_app_gui
