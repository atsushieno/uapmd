#pragma once

#include <vector>
#include <string>
#include <memory>
#include <mutex>
#include <unordered_map>
#include "JsfxEditorPanel.hpp"
#include "JsfxResourcesWindow.hpp"
#include <unordered_set>
#include <chrono>
#include <optional>
#include <array>
#include <filesystem>
#include <imgui.h>
#include <uapmd-midi-service/uapmd-midi-service.hpp>
#include "PluginList.hpp"
#include "TimelineEditor.hpp"
#include "TrackList.hpp"
#include "AudioImportWindow.hpp"
#include "ExporterWindow.hpp"
#include "AudioDeviceSettings.hpp"
#include "ScriptEditor.hpp"
#include "SpectrumAnalyzer.hpp"
#include "InstanceDetails.hpp"
#include "MixerMonitorWindow.hpp"
#include "MixerWindow.hpp"
#include "AddinManagerWindow.hpp"
#include <remidy-gui/remidy-gui.hpp>
#include <PluginUIHelpers.hpp>
#include <uapmd-app-model/uapmd-app-model.hpp>
#include "SharedTheme.hpp"
#ifdef UAPMD_HAS_MCP_SERVER
#ifndef UAPMD_MCP_HAS_HTTP_SERVER
// On platforms without an embedded HTTP server, default to client mode.
#define UAPMD_MCP_DEFAULT_MODE 1
#else
#define UAPMD_MCP_DEFAULT_MODE 0
#endif
#endif

// Forward declarations for different window types
struct SDL_Window;
struct GLFWwindow;

#if defined(__ANDROID__)
namespace uapmd_app { class AndroidSessionPersistence; }
#endif

namespace uapmd_app_gui {

#if defined(__ANDROID__)
class AndroidPluginEditor;
#endif

struct GuiDefaults {
    std::string pluginName;
    std::string formatName;
    std::string apiName;
    std::string deviceName;
    int mcpServerPort = -1;  // < 0 means do not auto-start MCP server
    bool noConfirmOnQuit = false;
};

class MainWindow : private uapmd::ProjectDocumentEventListener {
        bool isOpen_ = true;
        bool closeRequested_ = false;
        bool closeRequestHandled_ = false;
        // What a save started from a confirmation dialog is meant to unblock.
        enum class PostSaveAction {
            None,
            Close,
            NewProject,
#if defined(__ANDROID__)
            LoadFromAutosave
#endif
        };
        PostSaveAction postSaveAction_ = PostSaveAction::None;
        uapmd::ProjectDocumentEventListenerToken save_listener_{};
        // Reported by a save before its document is written, shown afterwards.
        std::string save_warning_;
        void projectSaved(const uapmd::ProjectDocumentEvent& event) override {
            save_warning_ = event.details().getAs<std::string>("warning").value_or("");
        }
        bool showUnsavedProjectDialog_ = false;
        bool showNewProjectDialog_ = false;
        bool noConfirmOnQuit_ = false;
#if defined(__ANDROID__)
        uapmd_app::AndroidSessionPersistence* autosave_{};
        bool confirm_autosave_load_{};
        bool loading_autosave_{};
        std::string autosave_load_error_;
#endif

        // Device settings
        bool showDeviceSettingsWindow_ = false;
        AudioDeviceSettings audioDeviceSettings_;
        std::string audio_worker_settings_error_;
        std::string midi_input_port_id_;
        std::string midi_output_port_id_;

#if defined(UAPMD_HAS_MCP_SERVER) || defined(__ANDROID__)
        bool show_app_settings_ = false;
#endif
#ifdef UAPMD_HAS_MCP_SERVER
        std::unique_ptr<uapmd_app::McpServer> mcpServer_;
        // 0 = Server (desktop only), 1 = Client
        int  mcpMode_          = UAPMD_MCP_DEFAULT_MODE;
        int  mcpPort_          = 37373;
        char mcpRelayUrl_[256] = "ws://localhost:8765/mcp";
        bool mcpAutoReconnect_ = true;
#endif

        bool showVirtualMidiDevicesWindow_ = false;

        // Spectrum analyzers
        SpectrumAnalyzer inputSpectrumAnalyzer_;
        SpectrumAnalyzer outputSpectrumAnalyzer_;

        TrackList trackList_;
        ExporterWindow exporterWindow_;
        AudioImportWindow audioImportWindow_;
        MixerMonitorWindow mixerMonitorWindow_;
        MixerWindow mixer_window_;
        uapmd_addin::CommandRegistry commandRegistry_;
        uapmd_addin::CommandRegistry projectCommandRegistry_;
        uapmd_addin::PanelRegistry panel_registry_;
        uapmd_addin::ClipCommandRegistry clipCommandRegistry_;
        uapmd_addin::ClipEditorRegistry clipEditorRegistry_;
        uapmd::import::StemSeparatorRegistry stemSeparatorRegistry_;
        uapmd_addin::AddinManager addinRuntime_;
        AddinManagerWindow addinManagerWindow_{addinRuntime_};

        // Plugin selection

        // Script editor
        ScriptEditor scriptEditor_;

        // Timeline editor (encapsulates track list, clips, tempo)
        TimelineEditor timelineEditor_;

        // Virtual MIDI device state tracking
        // Device state structures moved to AppModel - use AppModel::DeviceState, etc.

        std::unordered_map<int32_t, std::unique_ptr<remidy::gui::ContainerWindow>> pluginWindows_;
#if defined(__ANDROID__)
        std::unordered_map<int32_t, std::shared_ptr<AndroidPluginEditor>> android_plugin_editors_;
#endif
#if UAPMD_HAS_JSFX
        uapmd_app::JsfxResourcesWindow jsfxResourcesWindow_;
        // JSFX is built in rather than loaded as an addin, so it has nothing of its own to
        // contribute this with. The application contributes it to the registry an addin
        // would have used, which is what puts it in the same menu.
        class JsfxResourcesCommand : public uapmd_addin::Command {
            MainWindow& owner_;

        public:
            explicit JsfxResourcesCommand(MainWindow& owner) : owner_(owner) {}
            std::string_view id() const noexcept override { return "uapmd.jsfx.resources"; }
            std::string_view title() const noexcept override { return "JSFX Settings"; }
            void invoke() noexcept override { owner_.jsfxResourcesWindow_.toggle(); }
        };
        JsfxResourcesCommand jsfxResourcesCommand_{*this};

        // Editors that draw into a pixel buffer rather than a native view. They are our
        // own windows, so they live here rather than among the container windows.
        std::unordered_map<int32_t, std::unique_ptr<uapmd_app::JsfxEditorPanel>> framebufferPanels_;
#endif
        std::unordered_map<int32_t, bool> pluginWindowEmbedded_;
        std::unordered_map<int32_t, bool> pluginWindowVisible_;  // Track which plugin UIs are currently visible
        std::unordered_map<int32_t, remidy::gui::Bounds> pluginWindowBounds_;
        std::vector<int32_t> pluginWindowsPendingClose_;
        std::unordered_set<int32_t> pluginWindowResizeIgnore_;

        ImGuiStyle baseStyle_{};
        float uiScale_ = 1.0f;
        bool uiScaleDirty_ = false;
        remidy_imgui::ThemeMode currentTheme_ = remidy_imgui::ThemeMode::Dark;
        ImVec2 baseWindowSize_ = ImVec2(800.0f, 800.0f);
        ImVec2 lastWindowSize_ = ImVec2(0.0f, 0.0f);
        // Safe area insets (left, top, right, bottom) in logical points.
        // Non-zero on platforms with system UI overlays (Android 15+, iOS).
        float safeAreaInsets_[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        bool windowSizeRequestPending_ = false;
        bool waitingForWindowResize_ = false;
        ImVec2 requestedWindowSize_ = ImVec2(0.0f, 0.0f);
        std::vector<float> baseFontScales_;
        bool fontScalesCaptured_ = false;
        struct ChildWindowSizeState {
            ImVec2 baseSize{0.0f, 0.0f};
            ImVec2 lastSize{0.0f, 0.0f};
            bool waitingForResize = false;
        };
        std::unordered_map<std::string, ChildWindowSizeState> childWindowSizes_;

        // UMP device name buffers for each instance
        std::unordered_map<int32_t, std::array<char, 128>> umpDeviceNameBuffers_;
        std::string reload_plugins_message_;
        std::mutex reload_plugins_result_mutex_;
        std::optional<std::string> reload_plugins_result_;

    public:
        explicit MainWindow(GuiDefaults defaults = {});
#if defined(__ANDROID__)
        void setAutosave(uapmd_app::AndroidSessionPersistence& autosave) { autosave_ = &autosave; }
#endif
        void render(void* window);  // Generic window pointer
#if defined(__ANDROID__)
        void syncAndroidPluginEditors();
#endif
        void update();
        bool& isOpen() { return isOpen_; }
        bool requestClose();
        void shutdown();
        bool closeRequestHandled() const { return closeRequestHandled_; }
        bool consumePendingWindowResize(ImVec2& size);
        void applySystemUiScale(float scale);
        void setSafeAreaInsets(const float insets[4]);

    private:
        // No native embedding; we use dedicated windows for plugin UIs
        // Device settings
        void updateAudioDeviceSettingsData();
        void refreshDeviceList();
        void applyDeviceSettings();
        void handleAudioDeviceChange();
        void renderPlatformMidiConnections();

        // Track UI
        void renderVirtualMidiDevicesWindow();
        void refreshInstances();
        void handleTrackLayoutChange(const uapmd_app::AppModel::TrackLayoutChange& change);
        bool handlePluginResizeRequest(int32_t instanceId, uint32_t width, uint32_t height);
        void onPluginWindowResized(int32_t instanceId);
        void onPluginWindowClosed(int32_t instanceId);
        bool fetchPluginUISize(int32_t instanceId, uint32_t &width, uint32_t &height);

        // State save/load
        void savePluginState(int32_t instanceId);
        void loadPluginState(int32_t instanceId);

        // Plugin selection
        void refreshPluginList();

        // Virtual MIDI device management
        void createPluginInstance(const std::string& format, const std::string& pluginId, int32_t trackIndex);

        // TrackList helper methods
        std::optional<TrackInstance> buildTrackInstanceInfo(int32_t instanceId);
        void handleShowUI(int32_t instanceId);
        void handleHideUI(int32_t instanceId);
        void handleEnableDevice(int32_t instanceId, const std::string& deviceName);
        void handleDisableDevice(int32_t instanceId);
        void handleRemoveInstance(int32_t instanceId);

        // Sequence Editor helpers
        void handleSaveProject();
        void handleLoadProject();
#if defined(__ANDROID__)
        void handleLoadAutosave();
        void startLoadAutosave();
        void cancelLoadAutosave();
        void renderLoadAutosaveDialog();
#endif
        // Confirms first when there is anything to lose; startNewProject()
        // is the answer to that confirmation and replaces unconditionally.
        void handleNewProject();
        void startNewProject();
        void handleUndo();
        void handleRedo();
        void renderCommandMenuItems(const uapmd_addin::CommandRegistry& registry);

#if defined(UAPMD_HAS_MCP_SERVER) || defined(__ANDROID__)
        void renderAppSettingsWindow();
#endif
        void renderDeviceSettingsWindow();
        void renderTimeStatus();
        void applyUiScale(float scale);
        void requestWindowResize();
        void captureFontScales();
        void applyFontScaling();
        void setNextChildWindowSize(const std::string& id, ImVec2 defaultBaseSize);
        void updateChildWindowSizeState(const std::string& id);
        void toggleTheme();
        void applyTheme(remidy_imgui::ThemeMode mode);
        void renderUnsavedProjectDialog();
        void renderNewProjectDialog();
    };
}
