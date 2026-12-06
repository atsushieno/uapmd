#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include "remidy/remidy.hpp"
#include "../CommonTypes.hpp"

namespace uapmd_plugin_hosting {
    enum class AudioProcessingMode {
        Realtime,
        Offline
    };

    struct ParameterNamedValue {
        double value;
        std::string name;
    };

    struct ParameterMetadata {
        uint32_t index;
        std::string stableId;
        std::string name;
        std::string path;
        double defaultPlainValue;
        double minPlainValue;
        double maxPlainValue;
        bool automatable;
        bool hidden;
        bool discrete;
        std::vector<ParameterNamedValue> namedValues{};
    };

    struct PresetsMetadata {
        uint8_t bank;
        uint32_t index;
        std::string stableId;
        std::string name;
        std::string path;
    };

    class AudioPluginInstanceExtension {
    public:
        virtual ~AudioPluginInstanceExtension() = default;
        virtual std::string_view extensionId() const = 0;
    };

    // usable only in LV2 and CLAP. VST3 and AU have no concept for them.
    enum class StateContextType {
        Remember, // LV2_STATE_IS_NATIVE
        Copyable, // LV2_STATE_IS_POD
        Preset,
        Project,  // LV2_STATE_IS_PORTABLE?
    };

    class AudioPluginInstanceAPI {
        AudioProcessingMode processing_mode_{AudioProcessingMode::Realtime};

    public:
        virtual ~AudioPluginInstanceAPI() = default;
        virtual std::string& displayName() const = 0;
        virtual std::string& formatName() const = 0;
        virtual std::string& pluginId() const = 0;
        virtual bool bypassed() const = 0;
        virtual void bypassed(bool value) = 0;
        virtual uapmd_status_t startProcessing() = 0;
        virtual uapmd_status_t stopProcessing() = 0;
        // Query on the control thread. An offline mode request can reveal a realtime requirement.
        virtual bool requiresRealTimeProcessing() const = 0;
        // Select while processing is stopped, before startProcessing(). Formats
        // with mode-independent DSP can use the default implementation.
        // Overrides call the base implementation to publish the selected mode.
        virtual void setAudioProcessingMode(AudioProcessingMode mode) { processing_mode_ = mode; }
        AudioProcessingMode audioProcessingMode() const { return processing_mode_; }
        virtual uapmd_status_t processAudio(remidy::AudioProcessContext &process) = 0;
        virtual uint32_t latencyInSamples() const = 0;
        virtual double tailLengthInSeconds() const = 0;
        virtual bool requiresReplacingProcess() const = 0;
        virtual std::vector<ParameterMetadata> parameterMetadataList() = 0;
        virtual std::vector<ParameterMetadata> perNoteControllerMetadataList(remidy::PerNoteControllerContextTypes contextType, uint32_t context) = 0;
        virtual std::vector<PresetsMetadata> presetMetadataList() = 0;
        virtual void loadPreset(int32_t presetIndex) = 0;
        virtual void loadPreset(int32_t presetIndex, std::function<void(std::string error, void* callbackContext)> completed) = 0;


        // OBSOLETE: use `requestState()` with appropriate callback instead.
        virtual std::vector<uint8_t> saveStateSync() = 0;
        // OBSOLETE: use `loadState()` with appropriate callback instead.
        virtual void loadStateSync(std::vector<uint8_t>& state) = 0;
        // Asynchronously get the current state. The callback is invoked exactly once.
        // Success is indicated by an empty error string; empty state data is valid.
        virtual void requestState(
                StateContextType stateContextType,
                bool includeUiState,
                void* callbackContext,
                std::function<void(std::vector<uint8_t> state, std::string error, void* callbackContext)> receiver) = 0;
        // Asynchronously set the current state. The callback is invoked exactly once.
        // Success is indicated by an empty error string.
        virtual void loadState(
                std::vector<uint8_t> state,
                StateContextType stateContextType,
                bool includeUiState,
                void* callbackContext,
                std::function<void(std::string error, void* callbackContext)> completed) = 0;

        virtual double getParameterValue(int32_t index) = 0;
        // set parameter value from non-RT thread (such as GUI).
        virtual void setParameterValue(int32_t index, double value) = 0;
        // enqueue parameter value on RT thread (such as UmpInputDispatcher message processor).
        virtual void enqueueParameterValueRT(int32_t index, double value, uapmd_timestamp_t timestamp) = 0;
        virtual std::string getParameterValueString(int32_t index, double value) = 0;

        // set per-note controller value from non-RT thread (such as GUI).
        virtual void setPerNoteControllerValue(uint8_t note, uint8_t index, double value) = 0;
        // Retrieves a per-note controller value when the hosting format can
        // query it without going through PluginParameterSupport.  The
        // default keeps existing third-party adapters source-compatible;
        // adapters with richer support should override it.
        virtual bool getPerNoteControllerValue(uint8_t note, uint8_t index, double* value) {
            (void) note;
            (void) index;
            (void) value;
            return false;
        }
        // enqueue per-note controller value on RT thread (such as UmpInputDispatcher message processor).
        virtual void enqueuePerNoteControllerValueRT(uint8_t note, uint8_t index, double value, uapmd_timestamp_t timestamp) = 0;
        virtual std::string getPerNoteControllerValueString(uint8_t node, uint8_t index, double value) = 0;

        virtual bool hasUISupport() = 0;
        virtual bool createUI(bool isFloating, void* parentHandle, std::function<bool(uint32_t, uint32_t)> resizeHandler) = 0;
        virtual void destroyUI() = 0;
        virtual bool showUI() = 0;
        virtual void hideUI() = 0;
        virtual bool isUIVisible() const = 0;
        virtual bool setUISize(uint32_t width, uint32_t height) = 0;
        virtual bool getUISize(uint32_t &width, uint32_t &height) = 0;
        virtual bool canUIResize() = 0;
        virtual remidy::PluginParameterSupport* parameterSupport() = 0;

        virtual remidy::PluginAudioBuses* audioBuses() = 0;

        virtual remidy::EventListenerId addTimingInfoChangeListener(
            std::function<void(remidy::PluginTimingInfoChange)> listener) = 0;
        virtual void removeTimingInfoChangeListener(remidy::EventListenerId listenerId) = 0;

        virtual AudioPluginInstanceExtension* extension(std::string_view extensionId) {
            (void) extensionId;
            return nullptr;
        }
    };

}
