#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <uapmd-midi-service/uapmd-midi-service.hpp>
#include <uapmd-plugin-hosting/uapmd-plugin-hosting.hpp>
#include <imgui.h>

#include "../../remidy-imgui-shared/MidiKeyboard.hpp"
#include "ParameterList.hpp"
#include "TrackList.hpp"

namespace uapmd_app_gui {

class InstanceDetails {
public:
    struct RenderContext {
        std::function<std::optional<TrackInstance>(int32_t instanceId)> buildTrackInstance;
        std::function<void(int32_t instanceId)> savePluginState;
        std::function<void(int32_t instanceId)> loadPluginState;
        std::function<void(int32_t instanceId)> removeInstance;
        std::function<void(const std::string& windowId, ImVec2 defaultBaseSize)> setNextChildWindowSize;
        std::function<void(const std::string& windowId)> updateChildWindowSizeState;
        std::function<void(int32_t instanceId)> onWindowClosed;
        float uiScale = 1.0f;
    };

    void showWindow(int32_t instanceId);
    void hideWindow(int32_t instanceId);
    void removeInstance(int32_t instanceId);
    void pruneInvalidInstances(const std::vector<int32_t>& validInstanceIds);
    bool isVisible(int32_t instanceId) const;
    void render(const RenderContext& context);
    void refreshParametersForInstance(int32_t instanceId);

private:
    enum KeyboardDragMode {
        KEYBOARD_DRAG_SWITCH_NOTES,
        KEYBOARD_DRAG_CONTROLLER,
        KEYBOARD_DRAG_PER_NOTE_CONTROLLER
    };

    struct DetailsWindowState {
        remidy_imgui::MidiKeyboard midiKeyboard;
        ParameterList parameterList;
        bool visible = false;
        std::vector<uapmd_plugin_hosting::PresetsMetadata> presets;
        int selectedPreset = -1;
        int keyboardDragMode = 0; // KeyboardDragMode
        bool channelExpressionSent = false; // channel pitchbend/pressure must be reset at note-off
        uapmd::EventListenerId parameterListenerId = 0; // For parameter update events
        uapmd::EventListenerId metadataListenerId = 0; // For parameter metadata refresh events
    };

    std::unordered_map<int32_t, DetailsWindowState> windows_;

    void refreshParameters(int32_t instanceId, DetailsWindowState& state);
    void refreshPresets(int32_t instanceId, DetailsWindowState& state);
    void loadSelectedPreset(int32_t instanceId, DetailsWindowState& state);
    void renderParameterControls(int32_t instanceId, DetailsWindowState& state);
};

}
