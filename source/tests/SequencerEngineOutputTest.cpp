#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <tuple>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <queue>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <choc/audio/choc_AudioFileFormat_WAV.h>

#include "uapmd-engine/uapmd-engine.hpp"
#include "uapmd-graph/uapmd-graph.hpp"
#include "../uapmd-engine/src/sequencer/AudioTrackWorkerPool.hpp"

using namespace uapmd_graph;

namespace fs = std::filesystem;

namespace {

class TestEventLoop final : public remidy::EventLoop {
protected:
    void initializeOnUIThreadImpl() override {}

    bool runningOnMainThreadImpl() override {
        return std::this_thread::get_id() == main_thread_id_;
    }

    void enqueueTaskOnMainThreadImpl(std::function<void()>&& task) override {
        std::lock_guard lock(mutex_);
        tasks_.push(std::move(task));
    }

    void startImpl() override {}
    void stopImpl() override {}

    void processQueuedTasksImpl() override {
        std::queue<std::function<void()>> tasks;
        {
            std::lock_guard lock(mutex_);
            std::swap(tasks, tasks_);
        }
        while (!tasks.empty()) {
            auto task = std::move(tasks.front());
            tasks.pop();
            task();
        }
    }

private:
    std::thread::id main_thread_id_{std::this_thread::get_id()};
    std::mutex mutex_;
    std::queue<std::function<void()>> tasks_;
};

class ScopedTestEventLoop final {
public:
    ScopedTestEventLoop() {
        remidy::EventLoop::initializeOnUIThread();
        previous_ = remidy::getEventLoop();
        remidy::setEventLoop(&event_loop_);
    }

    ~ScopedTestEventLoop() {
        remidy::setEventLoop(previous_);
    }

private:
    remidy::EventLoop* previous_;
    TestEventLoop event_loop_;
};

// Joins on scope exit, including early ASSERT_* returns; std::jthread is missing on the macOS CI libc++.
class ScopedThread final {
public:
    template<typename Fn>
    explicit ScopedThread(Fn&& fn) : thread_(std::forward<Fn>(fn)) {}

    ScopedThread(const ScopedThread&) = delete;
    ScopedThread& operator=(const ScopedThread&) = delete;

    ~ScopedThread() {
        if (thread_.joinable())
            thread_.join();
    }

private:
    std::thread thread_;
};

struct RenderedAudio {
    choc::audio::AudioFileProperties properties{};
    std::vector<std::vector<float>> channels{};
};

class SineAudioFileReader final : public uapmd::AudioFileReader {
public:
    SineAudioFileReader(uint64_t numFrames, uint32_t numChannels, uint32_t sampleRate, double frequency, float amplitude)
        : properties_{numFrames, numChannels, sampleRate}
        , frequency_(frequency)
        , amplitude_(amplitude) {
    }

    Properties getProperties() const override {
        return properties_;
    }

    void readFrames(uint64_t startFrame,
                    uint64_t framesToRead,
                    float* const* dest,
                    uint32_t numChannels) override {
        const auto channels = std::min(numChannels, properties_.numChannels);
        for (uint64_t frame = 0; frame < framesToRead; ++frame) {
            const auto phase =
                2.0 * std::numbers::pi * frequency_ *
                static_cast<double>(startFrame + frame) / static_cast<double>(properties_.sampleRate);
            const auto sample = amplitude_ * static_cast<float>(std::sin(phase));
            for (uint32_t ch = 0; ch < channels; ++ch)
                dest[ch][frame] = sample;
        }
        for (uint32_t ch = channels; ch < numChannels; ++ch)
            std::fill_n(dest[ch], framesToRead, 0.0f);
    }

private:
    Properties properties_{};
    double frequency_{440.0};
    float amplitude_{0.25f};
};

class TestAudioBuses final : public remidy::PluginAudioBuses {
public:
    TestAudioBuses()
        : input_definition_("Input", remidy::AudioBusRole::Main, {remidy::AudioChannelLayout::stereo()})
        , output_definition_("Output", remidy::AudioBusRole::Main, {remidy::AudioChannelLayout::stereo()})
        , input_configuration_(input_definition_)
        , output_configuration_(output_definition_) {
        input_buses_.push_back(&input_configuration_);
        output_buses_.push_back(&output_configuration_);
    }

    bool hasEventInputs() override { return event_inputs_; }
    void eventInputs(bool value) { event_inputs_ = value; }
    bool hasEventOutputs() override { return false; }
    const std::vector<remidy::AudioBusConfiguration*>& audioInputBuses() const override {
        return input_buses_;
    }
    const std::vector<remidy::AudioBusConfiguration*>& audioOutputBuses() const override {
        return output_buses_;
    }

private:
    remidy::AudioBusDefinition input_definition_;
    remidy::AudioBusDefinition output_definition_;
    remidy::AudioBusConfiguration input_configuration_;
    remidy::AudioBusConfiguration output_configuration_;
    std::vector<remidy::AudioBusConfiguration*> input_buses_;
    std::vector<remidy::AudioBusConfiguration*> output_buses_;
    bool event_inputs_{false};
};

class TestPluginParameterSupport final : public remidy::PluginParameterSupport {
public:
    std::vector<remidy::PluginParameter*>& parameters() override { return parameters_; }

    std::vector<remidy::PluginParameter*>& perNoteControllers(
        remidy::PerNoteControllerContextTypes,
        remidy::PerNoteControllerContext) override {
        return parameters_;
    }

    remidy::StatusCode setParameter(uint32_t index, double value) override {
        parameter_values_[static_cast<int32_t>(index)] = value;
        return remidy::StatusCode::OK;
    }

    remidy::StatusCode enqueueParameterRT(uint32_t index, double value, uint64_t) override {
        return setParameter(index, value);
    }

    remidy::StatusCode getParameter(uint32_t index, double* value) override {
        if (!value)
            return remidy::StatusCode::INVALID_PARAMETER_OPERATION;
        *value = parameter_values_[static_cast<int32_t>(index)];
        return remidy::StatusCode::OK;
    }

    remidy::StatusCode setPerNoteController(
        remidy::PerNoteControllerContext context,
        uint32_t index,
        double value) override {
        per_note_values_[{static_cast<uint8_t>(context.note), static_cast<uint8_t>(index)}] = value;
        return remidy::StatusCode::OK;
    }

    remidy::StatusCode enqueuePerNoteControllerRT(
        remidy::PerNoteControllerContext context,
        uint32_t index,
        double value,
        uint64_t) override {
        return setPerNoteController(context, index, value);
    }

    remidy::StatusCode getPerNoteController(
        remidy::PerNoteControllerContext context,
        uint32_t index,
        double* value) override {
        if (!value)
            return remidy::StatusCode::INVALID_PARAMETER_OPERATION;
        *value = per_note_values_[{
            static_cast<uint8_t>(context.note), static_cast<uint8_t>(index)}];
        return remidy::StatusCode::OK;
    }

    std::string valueToString(uint32_t, double value) override {
        return std::to_string(value);
    }

    std::string valueToStringPerNote(
        remidy::PerNoteControllerContext,
        uint32_t,
        double value) override {
        return std::to_string(value);
    }

private:
    std::vector<remidy::PluginParameter*> parameters_{};
    std::map<int32_t, double> parameter_values_{};
    std::map<std::pair<uint8_t, uint8_t>, double> per_note_values_{};
};

class MutableTimingPlugin final : public uapmd_plugin_hosting::AudioPluginInstanceAPI {
public:
    explicit MutableTimingPlugin(bool deferStateLoad = false)
        : defer_state_load_(deferStateLoad) {
    }

    uint32_t latencyInSamples() const override {
        return latency_in_samples_.load(std::memory_order_acquire);
    }

    void latencyInSamples(uint32_t value) {
        latency_in_samples_.store(value, std::memory_order_release);
    }

    std::string& displayName() const override { return display_name_; }
    std::string& formatName() const override { return format_name_; }
    std::string& pluginId() const override { return plugin_id_; }
    bool bypassed() const override { return bypassed_; }
    void bypassed(bool value) override { bypassed_ = value; }
    uapmd_status_t startProcessing() override {
        processing_ = true;
        return 0;
    }
    uapmd_status_t stopProcessing() override {
        processing_ = false;
        voices_.clear();
        return 0;
    }
    // Makes this a sine instrument that plays each note from its JR Timestamp
    // position. Like a deactivated plugin, it is silent while processing is stopped.
    void synthesizeNotes(bool enabled) {
        synthesize_notes_ = enabled;
        audio_buses_.eventInputs(enabled);
    }
    uapmd_status_t processAudio(remidy::AudioProcessContext& process) override {
        if (on_process_)
            on_process_();
        if (synthesize_notes_) {
            renderNotes(process);
            return 0;
        }
        process.copyInputsToOutputs();
        if (output_nrpn_) {
            uapmd_ump_t words[]{static_cast<uint32_t>(*output_nrpn_ >> 32), static_cast<uint32_t>(*output_nrpn_)};
            std::memcpy(process.eventOut().getMessages(), words, sizeof(words));
            process.eventOut().position(sizeof(words));
        }
        return 0;
    }
    void outputNrpn(uint64_t message) { output_nrpn_ = message; }
    void onProcess(std::function<void()> callback) { on_process_ = std::move(callback); }
    double tailLengthInSeconds() const override { return 0.0; }
    bool requiresRealTimeProcessing() const override { return false; }
    bool requiresReplacingProcess() const override { return false; }
    std::vector<uapmd_plugin_hosting::ParameterMetadata> parameterMetadataList() override { return {}; }
    std::vector<uapmd_plugin_hosting::ParameterMetadata> perNoteControllerMetadataList(
        remidy::PerNoteControllerContextTypes,
        uint32_t) override {
        return {};
    }
    std::vector<uapmd_plugin_hosting::PresetsMetadata> presetMetadataList() override {
        return std::vector<uapmd_plugin_hosting::PresetsMetadata>(preset_count_);
    }
    void onPreset(size_t count, std::function<void(int32_t)> callback) {
        preset_count_ = count;
        on_preset_ = std::move(callback);
    }
    void loadPreset(int32_t presetIndex) override {
        if (on_preset_)
            on_preset_(presetIndex);
        state_ = {static_cast<uint8_t>(presetIndex)};
        externallySetParameter(2, static_cast<double>(presetIndex) / 10.0);
    }
    void loadPreset(
        int32_t presetIndex,
        std::function<void(std::string, void*)> completed) override {
        loadPreset(presetIndex);
        if (completed)
            completed({}, nullptr);
    }
    void setStateFromHost(std::vector<uint8_t> state) {
        state_ = std::move(state);
    }
    std::vector<uint8_t> saveStateSync() override { return state_; }
    void loadStateSync(std::vector<uint8_t>& state) override { state_ = state; }
    void requestState(
        uapmd_plugin_hosting::StateContextType,
        bool,
        void* callbackContext,
        std::function<void(std::vector<uint8_t>, std::string, void*)> receiver) override {
        receiver(state_, {}, callbackContext);
    }
    void loadState(
        std::vector<uint8_t> state,
        uapmd_plugin_hosting::StateContextType,
        bool,
        void* callbackContext,
        std::function<void(std::string, void*)> completed) override {
        if (defer_state_load_) {
            pending_state_ = std::move(state);
            pending_state_context_ = callbackContext;
            pending_state_callback_ = std::move(completed);
            return;
        }
        state_ = std::move(state);
        if (emit_parameter_during_state_load_ && !state_.empty())
            externallySetParameter(2, static_cast<double>(state_.front()) / 10.0);
        completed({}, callbackContext);
        if (notify_parameter_after_state_completion_)
            scheduleStateCompletionParameterNotification(
                parameter_notification_delay_turns_);
    }

    bool stateLoadPending() const { return static_cast<bool>(pending_state_callback_); }

    void completeStateLoad(std::string error = {}) {
        if (!pending_state_callback_)
            return;
        auto completed = std::move(pending_state_callback_);
        auto* context = pending_state_context_;
        pending_state_context_ = nullptr;
        if (error.empty()) {
            state_ = std::move(pending_state_);
            if (emit_parameter_during_state_load_ && !state_.empty())
                externallySetParameter(2, static_cast<double>(state_.front()) / 10.0);
        } else
            pending_state_.clear();
        const bool succeeded = error.empty();
        completed(std::move(error), context);
        if (succeeded && notify_parameter_after_state_completion_)
            scheduleStateCompletionParameterNotification(
                parameter_notification_delay_turns_);
    }

    void notifyParameterAfterStateCompletion(bool value) {
        notify_parameter_after_state_completion_ = value;
    }
    void parameterAfterStateCompletionValue(std::optional<double> value) {
        parameter_after_state_completion_value_ = value;
    }
    void parameterNotificationDelayTurns(uint32_t value) {
        parameter_notification_delay_turns_ = value;
    }
    void parameterNotificationFromWorker(bool value) {
        parameter_notification_from_worker_ = value;
    }
    void emitParameterDuringStateLoad(bool value) {
        emit_parameter_during_state_load_ = value;
    }
    double getParameterValue(int32_t index) override {
        double value = 0.0;
        parameter_support_.getParameter(static_cast<uint32_t>(index), &value);
        return value;
    }
    void setParameterValue(int32_t index, double value) override {
        parameter_support_.setParameter(static_cast<uint32_t>(index), value);
    }
    void enqueueParameterValueRT(int32_t, double, uapmd_timestamp_t) override {}
    std::string getParameterValueString(int32_t, double) override { return {}; }
    void setPerNoteControllerValue(uint8_t note, uint8_t index, double value) override {
        parameter_support_.setPerNoteController(
            {.note = note, .channel = 0, .group = 0, .extra = 0}, index, value);
    }
    bool getPerNoteControllerValue(uint8_t note, uint8_t index, double* value) override {
        return parameter_support_.getPerNoteController(
                   {.note = note, .channel = 0, .group = 0, .extra = 0}, index, value)
            == remidy::StatusCode::OK;
    }
    void enqueuePerNoteControllerValueRT(uint8_t, uint8_t, double, uapmd_timestamp_t) override {}
    std::string getPerNoteControllerValueString(uint8_t, uint8_t, double) override { return {}; }
    bool hasUISupport() override { return false; }
    bool createUI(bool, void*, std::function<bool(uint32_t, uint32_t)>) override { return false; }
    void destroyUI() override {}
    bool showUI() override { return false; }
    void hideUI() override {}
    bool isUIVisible() const override { return false; }
    bool setUISize(uint32_t, uint32_t) override { return false; }
    bool getUISize(uint32_t&, uint32_t&) override { return false; }
    bool canUIResize() override { return false; }
    remidy::PluginParameterSupport* parameterSupport() override { return &parameter_support_; }
    remidy::PluginAudioBuses* audioBuses() override { return &audio_buses_; }
    remidy::EventListenerId addTimingInfoChangeListener(
        std::function<void(remidy::PluginTimingInfoChange)>) override {
        return 0;
    }
    void removeTimingInfoChangeListener(remidy::EventListenerId) override {}

    void externallySetParameter(int32_t index, double value) {
        parameter_support_.setParameter(static_cast<uint32_t>(index), value);
        parameter_support_.parameterChangeEvent().notify(
            static_cast<uint32_t>(index), value);
    }

private:
    struct Voice {
        uint8_t note;
        uint64_t age;
    };

    void renderNotes(remidy::AudioProcessContext& process) {
        const auto frames = std::max(0, process.frameCount());
        const auto sampleRate = static_cast<double>(process.masterContext().sampleRate());
        struct NoteEvent {
            int32_t frame;
            uint32_t word0;
            uint32_t word1;
        };
        std::vector<NoteEvent> events;
        const auto* words = static_cast<const uint32_t*>(process.eventIn().getMessages());
        const size_t count = process.eventIn().position() / sizeof(uint32_t);
        uint64_t ticks = 0;
        for (size_t i = 0; i < count;) {
            const auto type = words[i] >> 28;
            const size_t size = std::max<size_t>(1, umppi::umpSizeInInts(static_cast<uint8_t>(type)));
            if (type == 0 && ((words[i] >> 16) & 0xF0u) == 0x20u)
                ticks += words[i] & 0xFFFFu;
            else if (type == 4 && i + 1 < count)
                events.push_back({std::min(frames - 1, static_cast<int32_t>(ticks * sampleRate / 31250)),
                                  words[i], words[i + 1]});
            i += size;
        }

        size_t next = 0;
        for (int32_t frame = 0; frame < frames; ++frame) {
            for (; next < events.size() && events[next].frame <= frame; ++next) {
                const auto status = (events[next].word0 >> 20) & 0xFu;
                const auto index = static_cast<uint8_t>((events[next].word0 >> 8) & 0x7Fu);
                if (status == 0x9u && (events[next].word1 >> 16) != 0)
                    voices_.push_back({index, 0});
                else if (status == 0x8u || status == 0x9u)
                    std::erase_if(voices_, [index](const Voice& voice) { return voice.note == index; });
                else if (status == 0xBu && (index == 120 || index == 123))
                    voices_.clear();
            }
            float sample = 0.0f;
            for (auto& voice : voices_) {
                const auto hz = 110.0 * std::pow(2.0, (voice.note - 45) / 12.0);
                sample += 0.2f * static_cast<float>(std::sin(2.0 * std::numbers::pi * hz * voice.age++ / sampleRate));
            }
            if (!processing_)
                sample = 0.0f;
            for (uint32_t channel = 0; channel < process.outputChannelCount(0); ++channel)
                process.getFloatOutBuffer(0, channel)[frame] = sample;
        }
        if (!processing_)
            voices_.clear();
    }

    void scheduleStateCompletionParameterNotification(uint32_t remainingTurns) {
        if (remainingTurns != 0) {
            remidy::EventLoop::enqueueTaskOnMainThread(
                [this, remainingTurns] {
                    scheduleStateCompletionParameterNotification(
                        remainingTurns - 1);
                });
            return;
        }
        const auto notify = [this] {
            externallySetParameter(
                2,
                parameter_after_state_completion_value_.value_or(
                    getParameterValue(2)));
        };
        if (!parameter_notification_from_worker_) {
            notify();
            return;
        }
        std::thread worker(notify);
        worker.join();
    }

    mutable std::string display_name_{"Test Plugin"};
    std::optional<uint64_t> output_nrpn_;
    std::function<void()> on_process_;
    size_t preset_count_{};
    std::function<void(int32_t)> on_preset_;
    mutable std::string format_name_{"Test"};
    mutable std::string plugin_id_{"test.plugin"};
    bool bypassed_{false};
    std::atomic<uint32_t> latency_in_samples_{0};
    std::vector<uint8_t> state_{};
    TestPluginParameterSupport parameter_support_{};
    TestAudioBuses audio_buses_{};
    bool processing_{true};
    bool synthesize_notes_{false};
    std::vector<Voice> voices_{};
    bool defer_state_load_{false};
    std::vector<uint8_t> pending_state_{};
    void* pending_state_context_{nullptr};
    std::function<void(std::string, void*)> pending_state_callback_{};
    bool notify_parameter_after_state_completion_{false};
    std::optional<double> parameter_after_state_completion_value_{};
    uint32_t parameter_notification_delay_turns_{1};
    bool parameter_notification_from_worker_{false};
    bool emit_parameter_during_state_load_{true};
};

class TestPluginHostingAPI final : public uapmd_plugin_hosting::AudioPluginHostingAPI {
public:
    explicit TestPluginHostingAPI(
        bool deferCreation = false,
        bool deferStateLoad = false)
        : defer_creation_(deferCreation),
          defer_state_load_(deferStateLoad) {
    }

    std::vector<uapmd_plugin_hosting::AudioPluginCatalogEntry> pluginCatalogEntries() override { return {}; }
    void addPluginFormat(uapmd_plugin_hosting::AudioPluginFormat*) override {}
    std::vector<uapmd_plugin_hosting::AudioPluginFormat*> pluginFormats() override { return {}; }
    void savePluginCatalogToFile(std::filesystem::path) override {}
    void performPluginScanning(bool) override {}
    void reloadPluginCatalogFromCache() override {}

    void createPluginInstance(
        uint32_t,
        uint32_t,
        std::optional<uint32_t>,
        std::optional<uint32_t>,
        bool,
        std::string&,
        std::string&,
        std::function<void(int32_t, std::string)>&& callback) override {
        createInstance(next_instance_id_++, std::move(callback));
    }

    void recreatePluginInstance(
        int32_t instanceId,
        uint32_t,
        uint32_t,
        std::optional<uint32_t>,
        std::optional<uint32_t>,
        bool,
        const std::string&,
        const std::string&,
        std::function<void(std::string)> completed) override {
        if (instanceId < 100 || instanceId >= next_instance_id_ || instances_.contains(instanceId)) {
            completed("The instance ID is unavailable for recreation");
            return;
        }
        createInstance(instanceId, [completed = std::move(completed)](int32_t, std::string error) {
            completed(std::move(error));
        });
    }

private:
    void createInstance(int32_t instanceId, std::function<void(int32_t, std::string)> callback) {
        auto plugin = std::make_unique<MutableTimingPlugin>(defer_state_load_);
        plugin->notifyParameterAfterStateCompletion(
            notify_parameter_after_state_completion_);
        plugin->parameterAfterStateCompletionValue(
            parameter_after_state_completion_value_);
        plugin->parameterNotificationDelayTurns(
            parameter_notification_delay_turns_);
        plugin->parameterNotificationFromWorker(
            parameter_notification_from_worker_);
        instances_[instanceId] = std::move(plugin);
        if (defer_creation_) {
            pending_creations_.push_back({instanceId, std::move(callback)});
            return;
        }
        callback(instanceId, {});
    }

public:
    void deletePluginInstance(int32_t instanceId) override {
        instances_.erase(instanceId);
    }

    uapmd_plugin_hosting::AudioPluginInstanceAPI* getInstance(int32_t instanceId) override {
        const auto it = instances_.find(instanceId);
        return it == instances_.end() ? nullptr : it->second.get();
    }

    remidy::EventListenerId addPluginStateChangeListener(
        std::function<void(int32_t)> listener) override {
        plugin_state_change_listener_ = std::move(listener);
        return 1;
    }

    void removePluginStateChangeListener(remidy::EventListenerId) override {
        plugin_state_change_listener_ = {};
    }

    void notifyPluginStateChanged(int32_t instanceId) {
        if (plugin_state_change_listener_)
            plugin_state_change_listener_(instanceId);
    }

    std::vector<int32_t> instanceIds() override {
        std::vector<int32_t> result;
        result.reserve(instances_.size());
        for (const auto& [instanceId, instance] : instances_)
            if (instance)
                result.push_back(instanceId);
        return result;
    }

    bool creationPending() const { return !pending_creations_.empty(); }

    void completeNextCreation(std::string error = {}) {
        if (pending_creations_.empty())
            return;
        auto pending = std::move(pending_creations_.front());
        pending_creations_.erase(pending_creations_.begin());
        if (!error.empty()) {
            instances_.erase(pending.instanceId);
            pending.callback(-1, std::move(error));
            return;
        }
        pending.callback(pending.instanceId, {});
    }

    MutableTimingPlugin* mutableInstance(int32_t instanceId) {
        const auto it = instances_.find(instanceId);
        return it == instances_.end()
            ? nullptr
            : dynamic_cast<MutableTimingPlugin*>(it->second.get());
    }

    void configureStateCompletionParameterNotification(
        bool notify,
        std::optional<double> value,
        uint32_t delayTurns = 1,
        bool fromWorker = false) {
        notify_parameter_after_state_completion_ = notify;
        parameter_after_state_completion_value_ = value;
        parameter_notification_delay_turns_ = delayTurns;
        parameter_notification_from_worker_ = fromWorker;
        for (auto& [instanceId, instance] : instances_)
            if (auto* plugin = dynamic_cast<MutableTimingPlugin*>(instance.get())) {
                plugin->notifyParameterAfterStateCompletion(notify);
                plugin->parameterAfterStateCompletionValue(value);
                plugin->parameterNotificationDelayTurns(delayTurns);
                plugin->parameterNotificationFromWorker(fromWorker);
            }
    }

private:
    struct PendingCreation {
        int32_t instanceId{-1};
        std::function<void(int32_t, std::string)> callback;
    };

    int32_t next_instance_id_{100};
    std::map<int32_t, std::unique_ptr<MutableTimingPlugin>> instances_{};
    bool defer_creation_{false};
    bool defer_state_load_{false};
    bool notify_parameter_after_state_completion_{false};
    std::optional<double> parameter_after_state_completion_value_{};
    uint32_t parameter_notification_delay_turns_{1};
    bool parameter_notification_from_worker_{false};
    std::vector<PendingCreation> pending_creations_{};
    std::function<void(int32_t)> plugin_state_change_listener_{};
};

RenderedAudio readRenderedAudioFile(const fs::path& outputPath) {
    auto stream = std::make_shared<std::ifstream>(outputPath, std::ios::binary);
    EXPECT_TRUE(*stream);
    if (!*stream)
        return {};
    auto reader = choc::audio::WAVAudioFileFormat<false>().createReader(stream);
    EXPECT_NE(reader, nullptr);
    if (!reader)
        return {};

    RenderedAudio rendered{};
    rendered.properties = reader->getProperties();
    rendered.channels.assign(
        rendered.properties.numChannels,
        std::vector<float>(rendered.properties.numFrames, 0.0f));

    std::vector<float*> channelPointers;
    channelPointers.reserve(rendered.channels.size());
    for (auto& channel : rendered.channels)
        channelPointers.push_back(channel.data());

    const bool readSuccess = reader->readFrames(
        0,
        choc::buffer::createChannelArrayView(
            channelPointers.data(),
            rendered.properties.numChannels,
            rendered.properties.numFrames));
    EXPECT_TRUE(readSuccess);
    return rendered;
}

float peakInFrameRange(const RenderedAudio& rendered, uint64_t startFrame, uint64_t endFrame) {
    float peak = 0.0f;
    const uint64_t clampedEnd = std::min<uint64_t>(endFrame, rendered.properties.numFrames);
    for (const auto& channel : rendered.channels)
        for (uint64_t frame = startFrame; frame < clampedEnd; ++frame)
            peak = std::max(peak, std::fabs(channel[frame]));
    return peak;
}

class SequencerEngineOutputTest : public ::testing::Test {
protected:
    fs::path test_dir_;

    std::unique_ptr<uapmd::SequencerEngine> createWorkerTestEngine(
        uint32_t bufferSize, std::vector<MutableTimingPlugin*>& plugins) {
        auto host = std::make_unique<TestPluginHostingAPI>();
        auto* hostPtr = host.get();
        auto engine = uapmd::SequencerEngine::createWithPluginHost(48000, bufferSize, 4096, std::move(host));
        engine->setEngineActive(true);
        for (int32_t index = 0; index < 2; ++index) {
            EXPECT_EQ(engine->addEmptyTrack(), index);
            std::string format = "Test";
            std::string pluginId = "test.plugin";
            int32_t instanceId = -1;
            engine->addPluginToTrack(index, format, pluginId,
                [&](int32_t id, int32_t, std::string error) {
                    EXPECT_TRUE(error.empty());
                    instanceId = id;
                });
            if (instanceId < 0)
                return {};
            plugins.push_back(hostPtr->mutableInstance(instanceId));
            EXPECT_TRUE(engine->timeline().addAudioClipToTrack(
                index, uapmd::TimelinePosition::fromSamples(0, 48000),
                std::make_unique<SineAudioFileReader>(48000, 2, 48000, 440.0, 0.1f),
                "synthetic://worker-sine").success);
        }
        return engine;
    }

    void SetUp() override {
        test_dir_ = fs::temp_directory_path() / "uapmd_engine_output_test";
        fs::create_directories(test_dir_);
    }

    void TearDown() override {
        if (fs::exists(test_dir_))
            fs::remove_all(test_dir_);
    }
};

TEST_F(
    SequencerEngineOutputTest,
    FreezePolicyCanChangeDuringPlaybackWithoutStartingRender) {
    constexpr int32_t sampleRate = 48000;
    constexpr uint32_t bufferSize = 256;
    constexpr uint32_t umpBufferSize = 65536;

    ScopedTestEventLoop eventLoop;
    auto engine = uapmd::SequencerEngine::create(
        sampleRate, bufferSize, umpBufferSize);
    ASSERT_NE(engine, nullptr);
    engine->setEngineActive(true);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);

    engine->startPlayback();
    auto& manager = engine->frozenTrackManager();
    EXPECT_TRUE(manager.setFreezePolicyForTrack(
        trackIndex, uapmd::FrozenTrackManager::FreezePolicy::On));
    EXPECT_EQ(
        manager.freezePolicyForTrack(trackIndex),
        uapmd::FrozenTrackManager::FreezePolicy::On);
    EXPECT_EQ(
        manager.runtimeStateForTrack(trackIndex),
        uapmd::FrozenTrackManager::RuntimeState::Live);

    EXPECT_TRUE(manager.setFreezePolicyForTrack(
        trackIndex, uapmd::FrozenTrackManager::FreezePolicy::Off));
    EXPECT_EQ(
        manager.freezePolicyForTrack(trackIndex),
        uapmd::FrozenTrackManager::FreezePolicy::Off);
    EXPECT_EQ(
        manager.runtimeStateForTrack(trackIndex),
        uapmd::FrozenTrackManager::RuntimeState::Live);

    EXPECT_TRUE(manager.setFreezePolicyForTrack(
        trackIndex, uapmd::FrozenTrackManager::FreezePolicy::On));
    EXPECT_EQ(
        manager.runtimeStateForTrack(trackIndex),
        uapmd::FrozenTrackManager::RuntimeState::Live);
    engine->stopPlayback();

    remidy::AudioProcessContext process(
        engine->data().masterContext(), umpBufferSize);
    process.configureMainBus(2, 2, bufferSize);
    process.frameCount(bufferSize);
    constexpr auto kSilenceBlocks = sampleRate / 4 / bufferSize + 1;
    for (int block = 0; block < kSilenceBlocks; ++block)
        engine->processAudio(process);

    // The quiet notification crosses the tail-manager dispatch thread before
    // it is posted to the main event loop, where it begins the deferred render.
    for (int attempt = 0;
         attempt < 100 &&
         manager.runtimeStateForTrack(trackIndex) !=
             uapmd::FrozenTrackManager::RuntimeState::Rendering;
         ++attempt) {
        remidy::EventLoop::processQueuedTasks();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(
        manager.runtimeStateForTrack(trackIndex),
        uapmd::FrozenTrackManager::RuntimeState::Rendering);
}

TEST_F(SequencerEngineOutputTest, FreezingContinuesAfterAudioEngineShutdown) {
    constexpr int32_t sampleRate = 48000;
    constexpr uint32_t bufferSize = 256;
    ScopedTestEventLoop eventLoop;
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        sampleRate, bufferSize, 65536, std::make_unique<TestPluginHostingAPI>());
    ASSERT_NE(engine, nullptr);
    engine->setEngineActive(true);
    for (int32_t index = 0; index < 3; ++index) {
        ASSERT_EQ(engine->addEmptyTrack(), index);
        ASSERT_TRUE(engine->timeline().addAudioClipToTrack(
            index, uapmd::TimelinePosition::fromSamples(0, sampleRate),
            std::make_unique<SineAudioFileReader>(
                sampleRate / 10, 2, sampleRate, 440.0, 0.25f),
            "synthetic://freeze-shutdown").success);
    }

    auto& manager = engine->frozenTrackManager();
    using FreezePolicy = uapmd::FrozenTrackManager::FreezePolicy;
    using RuntimeState = uapmd::FrozenTrackManager::RuntimeState;
    engine->startPlayback();
    ASSERT_TRUE(manager.setFreezePolicyForTrack(0, FreezePolicy::On));
    EXPECT_EQ(manager.runtimeStateForTrack(0), RuntimeState::Live);
    engine->resetProcessingState();
    EXPECT_FALSE(engine->tailProcessManager().isTransportQuiet());

    // Match engine shutdown before the callback has reported a quiet tail.
    // Once disabled there are no more callbacks to complete that detection.
    engine->stopPlayback();
    engine->setEngineActive(false);
    engine->resetProcessingState();
    EXPECT_TRUE(engine->tailProcessManager().isTransportQuiet());

    auto waitForFrozen = [&](int32_t trackIndex) {
        for (int attempt = 0;
             attempt < 200 &&
             manager.runtimeStateForTrack(trackIndex) != RuntimeState::Frozen;
             ++attempt) {
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        EXPECT_EQ(manager.runtimeStateForTrack(trackIndex), RuntimeState::Frozen)
            << manager.errorMessageForTrack(trackIndex);
    };
    waitForFrozen(0);

    // New requests work with the device off and again after it is enabled.
    ASSERT_TRUE(manager.setFreezePolicyForTrack(1, FreezePolicy::On));
    waitForFrozen(1);
    engine->setEngineActive(true);
    ASSERT_TRUE(manager.setFreezePolicyForTrack(2, FreezePolicy::On));
    waitForFrozen(2);

    remidy::AudioProcessContext process(engine->data().masterContext(), 65536);
    process.configureMainBus(2, 2, bufferSize);
    process.frameCount(bufferSize);
    engine->startPlayback();
    float peak = 0.0f;
    for (int block = 0; block < 4; ++block) {
        ASSERT_EQ(engine->processAudio(process), 0);
        for (uint32_t frame = 0; frame < bufferSize; ++frame)
            peak = std::max(peak, std::abs(process.getFloatOutBuffer(0, 0)[frame]));
    }
    EXPECT_GT(peak, 0.1f);
    for (int32_t index = 0; index < 3; ++index)
        EXPECT_EQ(manager.runtimeStateForTrack(index), RuntimeState::Frozen);
}

TEST_F(SequencerEngineOutputTest, QueuedFreezingSurvivesPlaybackAndShutdown) {
    constexpr uint32_t bufferSize = 256;
    // Queue before Play, while Play is waiting for plugin restoration, and
    // during playback. Also shut down before the deferred Play can start.
    for (const auto& [scenario, name] : {
             std::pair{0, "queued before Play"},
             std::pair{1, "queued during playback"},
             std::pair{2, "queued while Play awaits restoration"},
             std::pair{3, "shutdown before deferred Play starts"}}) {
        SCOPED_TRACE(name);
        ScopedTestEventLoop eventLoop;
        std::vector<MutableTimingPlugin*> plugins;
        auto engine = createWorkerTestEngine(bufferSize, plugins);
        ASSERT_NE(engine, nullptr);
        // Keep the first render in flight while Play and another freeze are
        // queued, independently of how many cheap blocks fit in a UI turn.
        plugins.front()->onProcess([remaining = 20]() mutable {
            if (remaining > 0) {
                --remaining;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        auto& manager = engine->frozenTrackManager();
        using FreezePolicy = uapmd::FrozenTrackManager::FreezePolicy;
        using RuntimeState = uapmd::FrozenTrackManager::RuntimeState;
        auto pumpUntil = [&](const auto& done) {
            for (int attempt = 0; attempt < 200 && !done(); ++attempt) {
                remidy::EventLoop::processQueuedTasks();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return done();
        };

        ASSERT_TRUE(manager.setFreezePolicyForTrack(0, FreezePolicy::On));
        remidy::EventLoop::processQueuedTasks();
        ASSERT_TRUE(manager.renderProgressForTrack(0).has_value());
        if (scenario == 0) {
            ASSERT_TRUE(manager.setFreezePolicyForTrack(1, FreezePolicy::On));
            remidy::EventLoop::processQueuedTasks();
            ASSERT_EQ(manager.runtimeStateForTrack(1), RuntimeState::Live);
        }
        engine->startPlayback();
        EXPECT_FALSE(engine->isPlaybackActive()); // Restoration precedes Play.
        if (scenario >= 2)
            ASSERT_TRUE(manager.setFreezePolicyForTrack(1, FreezePolicy::On));
        if (scenario != 3) {
            ASSERT_TRUE(pumpUntil([&] { return engine->isPlaybackActive(); }));
            if (scenario == 1)
                ASSERT_TRUE(manager.setFreezePolicyForTrack(1, FreezePolicy::On));
        }
        engine->stopPlayback();
        engine->setEngineActive(false);
        engine->resetProcessingState();

        EXPECT_TRUE(pumpUntil([&] {
            return manager.runtimeStateForTrack(0) == RuntimeState::Frozen &&
                manager.runtimeStateForTrack(1) == RuntimeState::Frozen;
        }));
        for (int32_t index = 0; index < 2; ++index) {
            EXPECT_EQ(manager.runtimeStateForTrack(index), RuntimeState::Frozen)
                << manager.errorMessageForTrack(index);
            EXPECT_EQ(manager.freezePolicyForTrack(index), FreezePolicy::On);
        }
        EXPECT_FALSE(engine->isPlaybackActive());
        EXPECT_FALSE(manager.hasBusyTrack());
    }
}

namespace {
    // At 31250 Hz a JR Timestamp tick is exactly one frame, so a note keeps the
    // same frame whether it falls in a 256-frame live block or an 8192-frame
    // freeze block, and frozen output must equal live output sample by sample.
    constexpr int32_t kSynthSampleRate = 31250;
    constexpr uint32_t kSynthCapacity = uapmd::kAudioBlockCapacityInFrames;
    constexpr uint32_t kLiveBlock = 256;

    struct SynthNote {
        uint8_t note;
        uint64_t startTick;
        uint64_t lengthTicks;
    };

    // One synth track per entry; the clips use 480 ticks per quarter at 120 BPM.
    std::unique_ptr<uapmd::SequencerEngine> createSynthEngine(
        const std::vector<std::vector<SynthNote>>& tracks,
        std::vector<int32_t>& instanceIds) {
        auto host = std::make_unique<TestPluginHostingAPI>();
        auto* hostPtr = host.get();
        auto engine = uapmd::SequencerEngine::createWithPluginHost(
            kSynthSampleRate, kSynthCapacity, 65536, std::move(host));
        engine->setEngineActive(true);
        for (const auto& notes : tracks) {
            const auto trackIndex = engine->addEmptyTrack();
            std::string format = "Test";
            std::string pluginId = "test.plugin";
            int32_t instanceId = -1;
            engine->addPluginToTrack(trackIndex, format, pluginId,
                [&](int32_t id, int32_t, std::string error) {
                    EXPECT_TRUE(error.empty());
                    instanceId = id;
                });
            if (instanceId < 0)
                return {};
            hostPtr->mutableInstance(instanceId)->synthesizeNotes(true);
            instanceIds.push_back(instanceId);

            struct Message { uint64_t tick; uapmd_ump_t word0; uapmd_ump_t word1; };
            std::vector<Message> messages;
            for (const auto& n : notes) {
                messages.push_back({n.startTick, 0x40900000u | (uint32_t{n.note} << 8), 0x80000000u});
                messages.push_back({n.startTick + n.lengthTicks, 0x40800000u | (uint32_t{n.note} << 8), 0u});
            }
            std::stable_sort(messages.begin(), messages.end(),
                [](const Message& a, const Message& b) { return a.tick < b.tick; });
            std::vector<uapmd_ump_t> ump;
            std::vector<uint64_t> ticks;
            for (const auto& m : messages) {
                ump.insert(ump.end(), {m.word0, m.word1});
                ticks.insert(ticks.end(), {m.tick, m.tick});
            }
            EXPECT_TRUE(engine->timeline().addMidiClipToTrack(
                trackIndex, uapmd::TimelinePosition::fromSamples(0, kSynthSampleRate),
                ump, ticks, 480, 120.0, {}, {}, "Synth notes").success);
        }
        return engine;
    }

    // Plays from the start in live-sized blocks, then lets the stopped transport
    // go quiet so that a freeze can begin.
    std::vector<float> playAndCapture(uapmd::SequencerEngine& engine, int32_t blocks) {
        remidy::AudioProcessContext process(engine.data().masterContext(), 65536);
        process.configureMainBus(2, 2, kSynthCapacity);
        process.frameCount(kLiveBlock);
        engine.startPlayback();
        for (int attempt = 0; attempt < 200 && !engine.isPlaybackActive(); ++attempt) {
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        EXPECT_TRUE(engine.isPlaybackActive());
        std::vector<float> output;
        for (int32_t block = 0; block < blocks; ++block) {
            EXPECT_EQ(engine.processAudio(process), 0);
            const auto* left = process.getFloatOutBuffer(0, 0);
            output.insert(output.end(), left, left + kLiveBlock);
        }
        engine.stopPlayback();
        for (int32_t block = 0; block < kSynthSampleRate / 4 / static_cast<int32_t>(kLiveBlock) + 2; ++block)
            engine.processAudio(process);
        return output;
    }

    bool waitForFrozen(uapmd::FrozenTrackManager& manager, int32_t trackIndex) {
        using RuntimeState = uapmd::FrozenTrackManager::RuntimeState;
        for (int attempt = 0; attempt < 2000; ++attempt) {
            const auto state = manager.runtimeStateForTrack(trackIndex);
            if (state == RuntimeState::Frozen || state == RuntimeState::Error)
                break;
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return manager.runtimeStateForTrack(trackIndex) == RuntimeState::Frozen;
    }
}

TEST_F(SequencerEngineOutputTest, FrozenTrackMixedWithLiveTrackMatchesAllLiveOutput) {
    ScopedTestEventLoop eventLoop;
    std::vector<int32_t> instanceIds;
    // Notes start and end inside blocks of both sizes, several in one freeze block.
    auto engine = createSynthEngine({
        {{57, 3, 20}, {60, 41, 30}, {64, 97, 25}, {67, 170, 40}, {69, 251, 20}, {62, 520, 60}},
        {{45, 7, 60}, {52, 133, 50}, {48, 260, 30}, {50, 515, 40}}}, instanceIds);
    ASSERT_NE(engine, nullptr);
    constexpr int32_t blocks = kSynthSampleRate * 2 / 3 / static_cast<int32_t>(kLiveBlock);

    const auto allLive = playAndCapture(*engine, blocks);
    float livePeak = 0.0f;
    for (const auto sample : allLive)
        livePeak = std::max(livePeak, std::abs(sample));
    ASSERT_GT(livePeak, 0.1f);

    auto& manager = engine->frozenTrackManager();
    ASSERT_TRUE(manager.setFreezePolicyForTrack(0, uapmd::FrozenTrackManager::FreezePolicy::On));
    ASSERT_TRUE(waitForFrozen(manager, 0)) << manager.errorMessageForTrack(0);
    const auto frozenAudio = manager.frozenAudioSummaryForTrack(0);
    ASSERT_TRUE(frozenAudio.has_value());
    EXPECT_GT(frozenAudio->peak, 0.1f);

    const auto frozenAndLive = playAndCapture(*engine, blocks);
    ASSERT_EQ(frozenAndLive.size(), allLive.size());
    size_t mismatches = 0;
    std::string firstMismatches;
    for (size_t i = 0; i < allLive.size(); ++i)
        if (std::abs(frozenAndLive[i] - allLive[i]) > 1e-6f && ++mismatches <= 4)
            firstMismatches += std::format(" frame {}: {} vs {};", i, frozenAndLive[i], allLive[i]);
    EXPECT_EQ(mismatches, 0u) << "frozen+live vs all-live:" << firstMismatches;
}

TEST_F(SequencerEngineOutputTest, FreezeAfterSwitchingEngineOffKeepsNotesInFirstRenderBlock) {
    ScopedTestEventLoop eventLoop;
    std::vector<int32_t> instanceIds;
    // Both notes fall in the first 8192-frame freeze block.
    auto engine = createSynthEngine({{{48, 10, 100}, {55, 10, 100}}}, instanceIds);
    ASSERT_NE(engine, nullptr);
    playAndCapture(*engine, 8);

    // What the app does when the audio engine is switched off: stop the
    // transport, then stop every plugin and reset the processing state, with no
    // further audio callbacks.
    engine->startPlayback();
    engine->stopPlayback();
    engine->setEngineActive(false);
    for (const auto id : instanceIds)
        engine->getPluginInstance(id)->stopProcessing();
    engine->resetProcessingState();

    auto& manager = engine->frozenTrackManager();
    ASSERT_TRUE(manager.setFreezePolicyForTrack(0, uapmd::FrozenTrackManager::FreezePolicy::On));
    ASSERT_TRUE(waitForFrozen(manager, 0)) << manager.errorMessageForTrack(0);
    const auto frozenAudio = manager.frozenAudioSummaryForTrack(0);
    ASSERT_TRUE(frozenAudio.has_value());
    EXPECT_GT(frozenAudio->peak, 0.1f) << "the frozen track is silent";
}

TEST_F(SequencerEngineOutputTest, OfflineRenderProducesAudibleSamples) {
    constexpr int32_t sampleRate = 48000;
    constexpr uint32_t bufferSize = 256;
    constexpr uint32_t outputChannels = 2;
    constexpr uint32_t umpBufferSize = 65536;
    constexpr uint64_t clipFrames = sampleRate / 10; // 100 ms

    auto engine = uapmd::SequencerEngine::create(sampleRate, bufferSize, umpBufferSize);
    ASSERT_NE(engine, nullptr);
    engine->setEngineActive(true);

    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);

    auto addResult = engine->timeline().addAudioClipToTrack(
        trackIndex,
        uapmd::TimelinePosition::fromSamples(0, sampleRate),
        std::make_unique<SineAudioFileReader>(clipFrames, outputChannels, sampleRate, 440.0, 0.25f),
        "synthetic://sine");
    ASSERT_TRUE(addResult.success) << addResult.error;

    const auto outputPath = test_dir_ / "render.wav";
    uapmd::OfflineRenderSettings settings;
    settings.outputPath = outputPath;
    settings.startSeconds = 0.0;
    settings.endSeconds = 0.1;
    settings.sampleRate = sampleRate;
    settings.bufferSize = bufferSize;
    settings.outputChannels = outputChannels;
    settings.umpBufferSize = umpBufferSize;
    settings.infiniteTailPolicy = uapmd::OfflineInfiniteTailPolicy::LATENCY_FALLBACK;

    const auto result = uapmd::renderOfflineProject(*engine, settings);
    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_TRUE(fs::exists(outputPath));

    const auto rendered = readRenderedAudioFile(outputPath);
    ASSERT_EQ(rendered.properties.numChannels, outputChannels);
    ASSERT_GT(rendered.properties.numFrames, 0u);
    EXPECT_GT(peakInFrameRange(rendered, 0, rendered.properties.numFrames), 0.01f);
}

TEST_F(SequencerEngineOutputTest, TimingBackpressureDoesNotInterruptAudioProcessing) {
    constexpr int32_t sampleRate = 48000;
    constexpr uint32_t bufferSize = 64;
    constexpr uint32_t umpBufferSize = 4096;
    auto engine = uapmd::SequencerEngine::create(sampleRate, bufferSize, umpBufferSize);
    engine->setEngineActive(true);
    ASSERT_GE(engine->addEmptyTrack(), 0);
    remidy::AudioProcessContext process(engine->data().masterContext(), umpBufferSize);
    process.configureMainBus(2, 2, bufferSize);
    process.frameCount(bufferSize);
    process.clearAudioInputs();

    // Default operation maintains counters without generating detailed records.
    ASSERT_EQ(engine->processAudio(process), 0);
    uapmd::AudioProcessingTiming timing;
    EXPECT_FALSE(engine->audioPerformanceCounter().tryDequeue(timing));
    EXPECT_EQ(engine->audioPerformanceCounter().counters().realtime_blocks, 1u);

    engine->audioPerformanceCounter().setEnabled(true);
    // Deliberately stop consuming until the bounded queue overflows.
    for (int block = 0; block < 1800; ++block) {
        for (uint32_t channel = 0; channel < 2; ++channel)
            std::fill_n(process.getFloatOutBuffer(0, channel), bufferSize, 1.0f);
        ASSERT_EQ(engine->processAudio(process), 0);
        for (uint32_t channel = 0; channel < 2; ++channel)
            for (uint32_t frame = 0; frame < bufferSize; ++frame)
                ASSERT_FLOAT_EQ(process.getFloatOutBuffer(0, channel)[frame], 0.0f);
    }
    const auto counters = engine->audioPerformanceCounter().counters();
    EXPECT_EQ(counters.realtime_blocks, 1801u);
    EXPECT_GT(counters.dropped_records, 0u);
    bool sawTrack = false;
    bool sawCallback = false;
    uint64_t previousBlock = 0;
    while (engine->audioPerformanceCounter().tryDequeue(timing)) {
        EXPECT_GE(timing.block_number, previousBlock);
        previousBlock = timing.block_number;
        EXPECT_EQ(timing.sample_rate, sampleRate);
        EXPECT_EQ(timing.frame_count, bufferSize);
        EXPECT_FALSE(timing.offline);
        if (timing.stage == uapmd::AudioProcessingStage::Track) {
            sawTrack = true;
            EXPECT_EQ(timing.track_index, 0);
        }
        sawCallback = sawCallback || timing.stage == uapmd::AudioProcessingStage::Callback;
    }
    EXPECT_TRUE(sawTrack);
    EXPECT_TRUE(sawCallback);

    // A drained queue accepts records again; offline work must not inflate
    // realtime deadline statistics even when detailed capture is enabled.
    engine->offlineRendering(true);
    ASSERT_EQ(engine->processAudio(process), 0);
    ASSERT_TRUE(engine->audioPerformanceCounter().tryDequeue(timing));
    EXPECT_TRUE(timing.offline);
    while (engine->audioPerformanceCounter().tryDequeue(timing))
        EXPECT_TRUE(timing.offline);
    EXPECT_EQ(engine->audioPerformanceCounter().counters().realtime_blocks, counters.realtime_blocks);
    EXPECT_EQ(engine->audioPerformanceCounter().counters().deadline_misses, counters.deadline_misses);
    engine->offlineRendering(false);
    engine->audioPerformanceCounter().setEnabled(false);
    ASSERT_EQ(engine->processAudio(process), 0);
    EXPECT_FALSE(engine->audioPerformanceCounter().tryDequeue(timing));
}

TEST_F(SequencerEngineOutputTest, TrackOutputCaptureCopiesMessagesAndBoundsOverflow) {
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        48000, 64, 16, std::make_unique<TestPluginHostingAPI>());
    engine->addEmptyTrack();
    engine->addEmptyTrack();
    auto* first = engine->tracks()[0];
    auto* second = engine->tracks()[1];
    const auto nrpn = umppi::UmpFactory::midi2NRPN(0, 0, 0, 2, 0xFFFFFFFFu);
    uapmd_ump_t words[]{static_cast<uint32_t>(nrpn >> 32), static_cast<uint32_t>(nrpn)};
    first->capturePluginOutput(100, words, sizeof(words));
    second->capturePluginOutput(101, words, sizeof(words));
    words[1] = 0; // Capture must own the payload after the plugin reuses its buffer.
    ASSERT_EQ(first->pluginOutputEvents().size(), 1u);
    ASSERT_EQ(second->pluginOutputEvents().size(), 1u);
    EXPECT_EQ(first->pluginOutputEvents()[0].instance_id, 100);
    EXPECT_EQ(first->pluginOutputEvents()[0].words[1], 0xFFFFFFFFu);
    for (int i = 0; i < 100; ++i)
        first->capturePluginOutput(100, words, sizeof(words));
    EXPECT_GT(first->droppedPluginOutputEventCount(), 0u);
    EXPECT_EQ(second->droppedPluginOutputEventCount(), 0u);
    EXPECT_EQ(second->pluginOutputEvents().size(), 1u);
    first->clearPluginOutputEvents();
    // A truncated message must not leave a partial UMP in the output buffer.
    first->capturePluginOutput(100, words, sizeof(words[0]));
    EXPECT_TRUE(first->pluginOutputEvents().empty());
    first->capturePluginOutput(100, words, sizeof(words));
    EXPECT_EQ(first->pluginOutputEvents().size(), 1u);
}

TEST_F(SequencerEngineOutputTest, PluginOutputParametersReachMainThreadInTrackOrder) {
    class NullMidiIO final : public uapmd_midi_service::MidiIOFeature {
    public:
        void addInputHandler(uapmd::ump_receiver_t, void*) override {}
        void removeInputHandler(uapmd::ump_receiver_t) override {}
        void send(uapmd_ump_t*, size_t, uapmd_timestamp_t) override {}
    };
    class NullMidiManager final : public uapmd_midi_service::MidiIOManagerFeature {
    public:
        std::shared_ptr<uapmd_midi_service::MidiIOFeature> createMidiIOFeature(
            std::string, std::string, std::string, std::string) override {
            return std::make_shared<NullMidiIO>();
        }
    } midiManager;
    ScopedTestEventLoop eventLoop;
    auto host = std::make_unique<TestPluginHostingAPI>();
    auto* hostPtr = host.get();
    auto engine = uapmd::SequencerEngine::createWithPluginHost(48000, 64, 4096, std::move(host));
    engine->setEngineActive(true);
    engine->functionBlockManager()->setMidiIOManager(&midiManager);
    const auto deviceIndex = engine->functionBlockManager()->create();
    const auto mainThread = std::this_thread::get_id();
    std::vector<int32_t> notifiedTracks;
    for (int32_t trackIndex = 0; trackIndex < 2; ++trackIndex) {
        ASSERT_EQ(engine->addEmptyTrack(), trackIndex);
        int32_t instanceId = -1;
        std::string format = "Test";
        std::string pluginId = "test.plugin";
        engine->addPluginToTrack(trackIndex, format, pluginId,
            [&](int32_t id, int32_t, std::string error) {
                EXPECT_TRUE(error.empty());
                instanceId = id;
            });
        ASSERT_GE(instanceId, 0);
        auto* node = engine->tracks()[trackIndex]->graph().getPluginNode(instanceId);
        ASSERT_NE(node, nullptr);
        ASSERT_TRUE(engine->functionBlockManager()->getFunctionDeviceByIndex(deviceIndex)
            ->createFunctionBlock("test", node, instanceId, "test", "test", "1"));
        hostPtr->mutableInstance(instanceId)->outputNrpn(
            umppi::UmpFactory::midi2NRPN(0, 0, 0, 2, 0xFFFFFFFFu));
        node->parameterUpdateEvent().addListener([&, trackIndex](int32_t parameter, double value) {
            EXPECT_EQ(std::this_thread::get_id(), mainThread);
            EXPECT_EQ(parameter, 2);
            EXPECT_DOUBLE_EQ(value, 1.0);
            notifiedTracks.push_back(trackIndex);
        });
    }
    remidy::AudioProcessContext process(engine->data().masterContext(), 4096);
    process.configureMainBus(2, 2, 64);
    process.frameCount(64);
    process.clearAudioInputs();
    std::thread audio([&] { EXPECT_EQ(engine->processAudio(process), 0); });
    audio.join();
    EXPECT_TRUE(notifiedTracks.empty());
    for (int attempt = 0; attempt < 100 && notifiedTracks.size() < 2; ++attempt) {
        remidy::EventLoop::processQueuedTasks();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(notifiedTracks, (std::vector<int32_t>{0, 1}));
    EXPECT_EQ(engine->droppedPluginParameterNotificationCount(), 0u);
    // A queued delivery must not retain a destroyed engine or call its listeners.
    EXPECT_EQ(engine->processAudio(process), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    engine.reset();
    remidy::EventLoop::processQueuedTasks();
    EXPECT_EQ(notifiedTracks.size(), 2u);
}

TEST(AudioWorkerThreadSetupTest, ContextLeavesOnItsWorkerAndFailuresUnwind) {
    std::atomic<int> entered{0}, retired{0};
    struct Context {
        std::thread::id owner = std::this_thread::get_id();
        std::atomic<int>& retired;
        explicit Context(std::atomic<int>& count) : retired(count) {}
        ~Context() {
            EXPECT_EQ(owner, std::this_thread::get_id());
            retired.fetch_add(1);
        }
    };
    {
        uapmd::AudioTrackWorkerPool pool(2, [&]() -> std::shared_ptr<void> {
            entered.fetch_add(1);
            return std::make_shared<Context>(retired);
        });
        EXPECT_EQ(entered.load(), 2);
        EXPECT_EQ(retired.load(), 0);
    }
    EXPECT_EQ(retired.load(), 2);
    entered.store(0);
    retired.store(0);
    EXPECT_THROW((uapmd::AudioTrackWorkerPool(2, [&]() -> std::shared_ptr<void> {
        if (entered.fetch_add(1) == 0)
            throw std::runtime_error("platform setup failure");
        return std::make_shared<Context>(retired);
    })), std::runtime_error);
    EXPECT_EQ(entered.load(), 2);
    EXPECT_EQ(retired.load(), 1);
}

TEST(AudioBatchAdmissionTest, SleepingWorkersDoNotOwnCompletedOrReusedBatches) {
    uapmd::AudioBatchAdmission admission;
    EXPECT_FALSE(admission.busy());
    admission.begin();
    const auto sleepingWorkerTicket = admission.ticket();
    admission.close(); // Coordinator claimed and completed every job.
    admission.leave();
    EXPECT_FALSE(admission.busy()); // No acknowledgement from sleeper required.
    EXPECT_FALSE(admission.tryEnter(sleepingWorkerTicket));

    // Reused job storage must remain inaccessible through an old ticket even
    // when the next batch is open for admissions.
    admission.begin();
    EXPECT_FALSE(admission.tryEnter(sleepingWorkerTicket));
    EXPECT_TRUE(admission.tryEnter(admission.ticket()));
    admission.close();
    admission.leave(); // Coordinator finished, but admitted worker still owns it.
    EXPECT_TRUE(admission.busy());
    EXPECT_EQ(admission.activeCount(), 1u);
    admission.leave();
    EXPECT_FALSE(admission.busy());

    // If the coordinator times out before all jobs are claimed, keep admission
    // open so a late worker can finish them while the fault retains storage.
    admission.begin();
    admission.leave();
    EXPECT_EQ(admission.activeCount(), 0u);
    EXPECT_TRUE(admission.busy());
    EXPECT_TRUE(admission.tryEnter(admission.ticket()));
    admission.close();
    admission.leave();
    EXPECT_FALSE(admission.busy());
}

TEST_F(SequencerEngineOutputTest, ParallelTracksMatchSerialOutputAndRespectExtensionOptIn) {
    ScopedTestEventLoop eventLoop;
    std::vector<MutableTimingPlugin*> plugins;
    auto engine = createWorkerTestEngine(64, plugins);
    ASSERT_NE(engine, nullptr);
    engine->offlineRendering(true);
    engine->startPlayback();
    remidy::AudioProcessContext process(engine->data().masterContext(), 4096);
    process.configureMainBus(2, 2, 64);
    process.frameCount(64);
    process.clearAudioInputs();
    ASSERT_EQ(engine->processAudio(process), 0);
    std::vector<float> serial(process.getFloatOutBuffer(0, 0), process.getFloatOutBuffer(0, 0) + 64);
    EXPECT_GT(*std::max_element(serial.begin(), serial.end()), 0.01f);
    engine->jumpPlayback(0.0);
    std::atomic<int> entered{0};
    for (auto* plugin : plugins)
        plugin->onProcess([&] {
            EXPECT_TRUE(remidy::isAudioThread());
            entered.fetch_add(1);
            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (entered.load() < 2 && std::chrono::steady_clock::now() < limit)
                std::this_thread::yield();
            EXPECT_EQ(entered.load(), 2);
        });
    ASSERT_TRUE(engine->audioWorkers().configure(1));
    EXPECT_EQ(engine->processAudio(process), 0);
    EXPECT_EQ(engine->audioWorkers().fault(), uapmd::AudioWorkerFault::None);
    EXPECT_EQ(entered.load(), 2);
    EXPECT_FALSE(remidy::isAudioThread());
    for (size_t frame = 0; frame < serial.size(); ++frame)
        EXPECT_FLOAT_EQ(process.getFloatOutBuffer(0, 0)[frame], serial[frame]);
    for (auto* plugin : plugins)
        plugin->onProcess({});

    class SerialHandler final : public uapmd::AudioProcessingEventHandler {
    public:
        std::vector<int32_t> order;
        // Opting out forces the serial path, which interleaves before/after per track.
        bool supportsParallelTrackProcessing() const noexcept override { return false; }
        void beforeTrackProcess(const uapmd::TrackAudioProcessingEvent& event) noexcept override {
            order.push_back(event.track_index * 2);
        }
        void afterTrackProcess(const uapmd::TrackAudioProcessingEvent& event) noexcept override {
            order.push_back(event.track_index * 2 + 1);
        }
    } handler;
    handler.order.reserve(4);
    engine->addAudioProcessingEventHandler(handler);
    EXPECT_EQ(engine->processAudio(process), 0);
    EXPECT_EQ(handler.order, (std::vector<int32_t>{0, 1, 2, 3}));
    engine->removeAudioProcessingEventHandler(handler);

    // A throwing plugin must retire its job and fault the engine, not terminate
    // a worker or strand a participant count indefinitely.
    plugins[0]->onProcess([] { throw std::runtime_error("test DSP failure"); });
    EXPECT_NE(engine->processAudio(process), 0);
    EXPECT_EQ(engine->audioWorkers().fault(), uapmd::AudioWorkerFault::PluginFailure);
    plugins[0]->onProcess({});
    engine->audioWorkers().resetFault();
    EXPECT_EQ(engine->audioWorkers().fault(), uapmd::AudioWorkerFault::None);
    EXPECT_TRUE(engine->audioWorkers().configure(0));
}

TEST_F(SequencerEngineOutputTest, LateWorkerRetainsBuffersUntilControlThreadRecovery) {
    ScopedTestEventLoop eventLoop;
    std::vector<MutableTimingPlugin*> plugins;
    auto engine = createWorkerTestEngine(256, plugins);
    ASSERT_NE(engine, nullptr);
    engine->audioWorkers().setStopOnDeadline(true);
    EXPECT_TRUE(engine->audioWorkers().stopOnDeadline());
    ASSERT_TRUE(engine->audioWorkers().configure(1));
    std::atomic<bool> workerEntered{false};
    std::atomic<bool> releaseWorker{false};
    std::atomic<int> calls{0};
    const auto coordinator = std::this_thread::get_id();
    for (auto* plugin : plugins)
        plugin->onProcess([&] {
            ++calls;
            if (std::this_thread::get_id() != coordinator) {
                workerEntered.store(true);
                while (!releaseWorker.load())
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } else {
                const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
                while (!workerEntered.load() && std::chrono::steady_clock::now() < limit)
                    std::this_thread::yield();
            }
        });
    // Always release the deliberately stalled fake plugin, including failure
    // paths. Production plugins are never canceled or processed twice.
    ScopedThread release([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        releaseWorker.store(true);
    });
    remidy::AudioProcessContext process(engine->data().masterContext(), 4096);
    process.configureMainBus(2, 2, 256);
    process.frameCount(256);
    process.clearAudioInputs();
    EXPECT_NE(engine->processAudio(process), 0);
    EXPECT_TRUE(workerEntered.load());
    EXPECT_FALSE(releaseWorker.load());
    EXPECT_EQ(engine->audioWorkers().fault(), uapmd::AudioWorkerFault::DeadlineExceeded);
    const auto diagnostic = engine->audioWorkers().diagnostic();
    EXPECT_EQ(diagnostic.fault, uapmd::AudioWorkerFault::DeadlineExceeded);
    EXPECT_TRUE(diagnostic.engine_stopped);
    EXPECT_EQ(diagnostic.at_fault.track_count, 2u);
    EXPECT_EQ(diagnostic.at_fault.completed_jobs, 1u);
    EXPECT_GT(diagnostic.at_fault.participants[1].acknowledged_ns, 0u);
    EXPECT_GE(diagnostic.at_fault.participants[1].current_track, 0);
    EXPECT_FALSE(diagnostic.completion_available);
    engine->setEngineActive(true); // Enabling alone must not bypass the fault.
    process.eventOut().position(sizeof(uint32_t));
    EXPECT_EQ(engine->processAudio(process), 0);
    EXPECT_EQ(process.eventOut().position(), 0u);
    EXPECT_EQ(calls.load(), 2);
    for (uint32_t frame = 0; frame < 256; ++frame)
        EXPECT_FLOAT_EQ(process.getFloatOutBuffer(0, 0)[frame], 0.0f);
    EXPECT_TRUE(engine->removeTrack(0)); // Must wait for worker ownership to end.
    EXPECT_TRUE(releaseWorker.load());
    const auto completed = engine->audioWorkers().diagnostic();
    EXPECT_TRUE(completed.completion_available);
    EXPECT_EQ(completed.after_completion.completed_jobs, 2u);
    EXPECT_EQ(completed.after_completion.pending_participants, 0u);
    EXPECT_GT(completed.after_completion.participants[1].retired_ns, 0u);
    engine->audioWorkers().resetFault();
    EXPECT_EQ(engine->audioWorkers().diagnostic().block_number, diagnostic.block_number);
    EXPECT_EQ(engine->audioWorkers().fault(), uapmd::AudioWorkerFault::None);
    EXPECT_TRUE(engine->audioWorkers().configure(0));
    engine->setEngineActive(true);
    EXPECT_EQ(engine->processAudio(process), 0);
    EXPECT_EQ(calls.load(), 3);
    EXPECT_FALSE(remidy::isAudioThread());
}

TEST_F(SequencerEngineOutputTest, DeadlineOverrunsResumeAutomaticallyAndStillDetectLatePluginFailures) {
    ScopedTestEventLoop eventLoop;
    std::vector<MutableTimingPlugin*> plugins;
    auto engine = createWorkerTestEngine(256, plugins);
    ASSERT_NE(engine, nullptr);
    EXPECT_FALSE(engine->audioWorkers().stopOnDeadline());
    ASSERT_TRUE(engine->audioWorkers().configure(1));
    engine->startPlayback();
    remidy::AudioProcessContext process(engine->data().masterContext(), 4096);
    process.configureMainBus(2, 2, 256);
    process.frameCount(256);
    process.clearAudioInputs();
    const auto coordinator = std::this_thread::get_id();
    uint64_t previousBlock = 0;

    // Exercise repeated recovery, enough blocks to reuse every pump slot, then
    // a plugin exception that only becomes visible after the missed deadline.
    for (int attempt = 0; attempt < 3; ++attempt) {
        const bool failLateJob = attempt == 2;
        std::atomic<bool> workerEntered{false};
        std::atomic<bool> releaseWorker{false};
        std::atomic<bool> stall{true};
        std::atomic<int> calls{0};
        for (auto* plugin : plugins)
            plugin->onProcess([&] {
                ++calls;
                if (!stall.load())
                    return;
                if (std::this_thread::get_id() != coordinator) {
                    workerEntered.store(true);
                    while (!releaseWorker.load())
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    if (failLateJob)
                        throw std::runtime_error("late DSP failure");
                } else {
                    const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
                    while (!workerEntered.load() && std::chrono::steady_clock::now() < limit)
                        std::this_thread::yield();
                }
            });
        ScopedThread watchdog([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            releaseWorker.store(true);
        });
        const auto position = engine->renderPlaybackPosition();
        EXPECT_EQ(engine->processAudio(process), 0);
        EXPECT_TRUE(workerEntered.load());
        EXPECT_FALSE(releaseWorker.load());
        EXPECT_EQ(engine->audioWorkers().fault(), uapmd::AudioWorkerFault::None);
        EXPECT_EQ(engine->renderPlaybackPosition(), position + 256);
        const auto diagnostic = engine->audioWorkers().diagnostic();
        EXPECT_EQ(diagnostic.fault, uapmd::AudioWorkerFault::DeadlineExceeded);
        EXPECT_FALSE(diagnostic.engine_stopped);
        EXPECT_FALSE(diagnostic.completion_available);
        EXPECT_GT(diagnostic.block_number, previousBlock);
        previousBlock = diagnostic.block_number;
        const auto contexts = engine->data().tracks;
        for (int block = 0; block < 3; ++block) {
            process.eventOut().position(sizeof(uint32_t));
            EXPECT_EQ(engine->processAudio(process), 0);
            EXPECT_EQ(process.eventOut().position(), 0u);
            EXPECT_EQ(calls.load(), 2);
            EXPECT_EQ(engine->data().tracks, contexts);
            EXPECT_EQ(engine->renderPlaybackPosition(), position + 256);
            for (int frame = 0; frame < 256; ++frame)
                EXPECT_FLOAT_EQ(process.getFloatOutBuffer(0, 0)[frame], 0.0f);
        }
        stall.store(false);
        releaseWorker.store(true);
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (calls.load() == 2 && engine->audioWorkers().fault() == uapmd::AudioWorkerFault::None &&
               std::chrono::steady_clock::now() < limit) {
            engine->processAudio(process);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto completed = engine->audioWorkers().diagnostic();
        EXPECT_EQ(completed.block_number, diagnostic.block_number);
        EXPECT_TRUE(completed.completion_available);
        EXPECT_EQ(completed.after_completion.completed_jobs, 2u);
        EXPECT_EQ(completed.after_completion.pending_participants, 0u);
        if (failLateJob) {
            EXPECT_EQ(calls.load(), 2);
            EXPECT_EQ(engine->audioWorkers().fault(), uapmd::AudioWorkerFault::PluginFailure);
            EXPECT_EQ(completed.fault, uapmd::AudioWorkerFault::PluginFailure);
            EXPECT_TRUE(completed.engine_stopped);
            EXPECT_GE(completed.failed_track, 0);
        } else {
            EXPECT_EQ(calls.load(), 4);
            EXPECT_EQ(engine->audioWorkers().fault(), uapmd::AudioWorkerFault::None);
            EXPECT_FALSE(completed.engine_stopped);
            EXPECT_GT(*std::max_element(process.getFloatOutBuffer(0, 0),
                                       process.getFloatOutBuffer(0, 0) + 256), 0.01f);
            EXPECT_EQ(engine->renderPlaybackPosition(), position + 512);
            for (int block = 0; block < 10; ++block)
                EXPECT_EQ(engine->processAudio(process), 0);
            EXPECT_EQ(calls.load(), 24);
        }
        // Safe teardown even on assertion failures: closures must not outlive
        // their local synchronization state or mutate a running std::function.
        engine->audioWorkers().wait();
        for (auto* plugin : plugins)
            plugin->onProcess({});
    }
}

TEST_F(SequencerEngineOutputTest, MidiPresetsAreAppliedOnControlThreadAndCanceledOnReset) {
    ScopedTestEventLoop eventLoop;
    std::vector<MutableTimingPlugin*> plugins;
    auto engine = createWorkerTestEngine(4096, plugins);
    ASSERT_NE(engine, nullptr);
    ASSERT_TRUE(engine->audioWorkers().configure(1));
    const auto mainThread = std::this_thread::get_id();
    std::vector<int32_t> loaded;
    for (auto* plugin : plugins)
        plugin->onPreset(8, [&](int32_t index) {
            EXPECT_EQ(std::this_thread::get_id(), mainThread);
            EXPECT_FALSE(remidy::isAudioThread());
            loaded.push_back(index);
        });
    remidy::AudioProcessContext process(engine->data().masterContext(), 4096);
    process.configureMainBus(2, 2, 4096);
    process.frameCount(4096);
    process.clearAudioInputs();
    const auto enqueuePreset = [&](int32_t track, uint32_t preset) {
        // MIDI 2.0 Program Change, group/channel zero, no bank selection.
        uapmd_ump_t words[]{0x40C00000u, preset << 24};
        engine->enqueueUmp(engine->tracks()[track]->orderedInstanceIds().front(), words, sizeof(words), 0);
    };
    const auto drain = [] {
        for (int attempt = 0; attempt < 30; ++attempt) {
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    // Exercise linear, migrated DAG, and custom-topology DAG paths.
    for (int phase = 0; phase < 3; ++phase) {
        if (phase == 1)
            for (int32_t track = 0; track < 2; ++track)
                ASSERT_TRUE(engine->timeline().commands().replaceTrackGraphType(
                    track, "urn:uapmd-graph:common/graph/dag/v1", 4096));
        if (phase == 2)
            for (auto& track : engine->tracks()) {
                auto* graph = track->graph().getExtension<GraphConnectionExtension>();
                ASSERT_NE(graph, nullptr);
                const auto connections = graph->connections();
                ASSERT_FALSE(connections.empty());
                // Reconnect an existing edge to compile a custom topology.
                ASSERT_TRUE(graph->disconnect(connections.front().id));
                ASSERT_EQ(graph->connect(connections.front()), 0);
            }
        drain();
        loaded.clear();
        enqueuePreset(0, 2);
        enqueuePreset(1, 3);
        std::thread audio([&] { EXPECT_EQ(engine->processAudio(process), 0); });
        audio.join();
        EXPECT_TRUE(loaded.empty());
        drain();
        EXPECT_EQ(loaded, (std::vector<int32_t>{2, 3}));
        EXPECT_EQ(engine->audioWorkers().fault(), uapmd::AudioWorkerFault::None);
    }
    loaded.clear();
    enqueuePreset(0, 4);
    ASSERT_EQ(engine->processAudio(process), 0);
    engine->resetProcessingState();
    drain();
    EXPECT_TRUE(loaded.empty());

    engine->offlineRendering(true);
    enqueuePreset(0, 5);
    ASSERT_EQ(engine->processAudio(process), 0);
    engine->offlineRendering(false);
    drain();
    EXPECT_TRUE(loaded.empty());
    EXPECT_EQ(engine->droppedPluginPresetRequestCount(), 1u);

    enqueuePreset(0, 6);
    ASSERT_EQ(engine->processAudio(process), 0);
    ASSERT_TRUE(engine->removeTrack(0));
    drain();
    EXPECT_TRUE(loaded.empty());
    enqueuePreset(0, 7);
    ASSERT_EQ(engine->processAudio(process), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    engine.reset();
    drain();
    EXPECT_TRUE(loaded.empty());
}

TEST_F(SequencerEngineOutputTest, OfflineRenderIsIdenticalBeforeAndAfterTrackDAGMigration) {
    ScopedTestEventLoop eventLoop;
    constexpr int32_t sampleRate = 48000;
    constexpr uint32_t bufferSize = 256;
    constexpr uint32_t outputChannels = 2;
    constexpr uint32_t umpBufferSize = 65536;
    constexpr uint64_t clipFrames = sampleRate / 10;

    auto pluginHost = std::make_unique<TestPluginHostingAPI>();
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        sampleRate, bufferSize, umpBufferSize, std::move(pluginHost));
    ASSERT_NE(engine, nullptr);
    engine->setEngineActive(true);

    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();
    ASSERT_TRUE(timeline.addAudioClipToTrack(
                    trackIndex,
                    uapmd::TimelinePosition::fromSamples(0, sampleRate),
                    std::make_unique<SineAudioFileReader>(
                        clipFrames, outputChannels, sampleRate, 440.0, 0.25f),
                    "synthetic://migration-sine")
                    .success);

    std::optional<int32_t> instanceId;
    std::string addError;
    std::string format = "Test";
    std::string pluginId = "test.plugin";
    engine->addPluginToTrack(
        trackIndex,
        format,
        pluginId,
        [&](int32_t id, int32_t, std::string error) {
            instanceId = id;
            addError = std::move(error);
        });
    ASSERT_TRUE(instanceId.has_value()) << addError;
    ASSERT_NE(engine->getPluginInstance(*instanceId), nullptr);
    remidy::EventLoop::processQueuedTasks();

    auto render = [&](const fs::path& path) {
        uapmd::OfflineRenderSettings settings;
        settings.outputPath = path;
        settings.startSeconds = 0.0;
        settings.endSeconds = 0.1;
        settings.sampleRate = sampleRate;
        settings.bufferSize = bufferSize;
        settings.outputChannels = outputChannels;
        settings.umpBufferSize = umpBufferSize;
        settings.infiniteTailPolicy = uapmd::OfflineInfiniteTailPolicy::LATENCY_FALLBACK;
        return uapmd::renderOfflineProject(*engine, settings);
    };

    const auto simplePath = test_dir_ / "simple-migration-render.wav";
    const auto dagPath = test_dir_ / "dag-migration-render.wav";
    auto simpleResult = render(simplePath);
    ASSERT_TRUE(simpleResult.success) << simpleResult.errorMessage;

    ASSERT_TRUE(timeline.commands().replaceTrackGraphType(
        trackIndex,
        "urn:uapmd-graph:common/graph/dag/v1",
        umpBufferSize));
    ASSERT_NE(engine->tracks()[static_cast<size_t>(trackIndex)]
                  ->graph().getExtension<uapmd_graph::GraphConnectionExtension>(),
              nullptr);

    auto dagResult = render(dagPath);
    ASSERT_TRUE(dagResult.success) << dagResult.errorMessage;
    const auto simple = readRenderedAudioFile(simplePath);
    const auto dag = readRenderedAudioFile(dagPath);
    ASSERT_EQ(simple.properties.numChannels, dag.properties.numChannels);
    ASSERT_EQ(simple.properties.numFrames, dag.properties.numFrames);
    ASSERT_EQ(simple.properties.sampleRate, dag.properties.sampleRate);
    for (uint32_t channel = 0; channel < simple.properties.numChannels; ++channel)
        for (uint64_t frame = 0; frame < simple.properties.numFrames; ++frame)
            ASSERT_FLOAT_EQ(simple.channels[channel][frame], dag.channels[channel][frame])
                << "channel=" << channel << " frame=" << frame;
}

TEST_F(SequencerEngineOutputTest, Project4First20SecondsRemainEquivalentAfterDAGMigration) {
#if !defined(__APPLE__) && !defined(__linux__) && !defined(_WIN32)
    GTEST_SKIP() << "project archive rendering is only enabled on desktop platforms";
#else
    ScopedTestEventLoop eventLoop;
    constexpr int32_t sampleRate = 48000;
    constexpr uint32_t bufferSize = 256;
    constexpr uint32_t outputChannels = 2;
    constexpr uint32_t umpBufferSize = 65536;
    constexpr double renderSeconds = 20.0;
    const auto archivePath = fs::path(__FILE__).parent_path().parent_path().parent_path() /
        "samples/project4.uapmdz";
    ASSERT_TRUE(fs::exists(archivePath)) << archivePath;

    const auto simpleProjectDir = test_dir_ / "project4-simple";
    ASSERT_TRUE(fs::create_directories(simpleProjectDir) || fs::exists(simpleProjectDir));
    const auto simpleArchive = uapmd::ProjectArchive::extractArchive(archivePath, simpleProjectDir);
    ASSERT_TRUE(simpleArchive.success) << simpleArchive.error;

    auto loadProject = [](uapmd::SequencerEngine& engine, const fs::path& projectPath) {
        std::optional<uapmd::TimelineFacade::ProjectResult> loadResult;
        engine.timeline().loadProject(projectPath, [&](auto result) {
            loadResult = std::move(result);
        });
        for (int attempt = 0; attempt < 10000 && !loadResult.has_value(); ++attempt) {
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return loadResult;
    };

    auto simpleEngine = uapmd::SequencerEngine::create(sampleRate, bufferSize, umpBufferSize);
    ASSERT_NE(simpleEngine, nullptr);
    simpleEngine->setEngineActive(true);
    // The application populates the plug-in catalog before loading a project.
    // SequencerEngine::create() intentionally leaves scanning to its owner.
    simpleEngine->pluginHost()->performPluginScanning(false);

    auto simpleLoad = loadProject(*simpleEngine, simpleArchive.projectFile);
    ASSERT_TRUE(simpleLoad.has_value());
    ASSERT_TRUE(simpleLoad->success) << simpleLoad->error;

    auto convertAllGraphs = [](uapmd::SequencerEngine& engine, const std::string& graphType) {
        auto& timeline = engine.timeline();
        for (int32_t trackIndex = 0;
             trackIndex < static_cast<int32_t>(engine.tracks().size());
             ++trackIndex) {
            if (!timeline.commands().replaceTrackGraphType(trackIndex, graphType, engine.umpBufferSizeInBytes()))
                return false;
        }
        return timeline.commands().replaceTrackGraphType(
            uapmd::kMasterTrackIndex, graphType, engine.umpBufferSizeInBytes());
    };
    ASSERT_TRUE(convertAllGraphs(*simpleEngine, ""));

    std::vector<std::pair<int32_t, std::vector<uint8_t>>> initialPluginStates;
    for (const auto instanceId : simpleEngine->pluginHost()->instanceIds())
        if (auto* instance = simpleEngine->getPluginInstance(instanceId))
            initialPluginStates.emplace_back(instanceId, instance->saveStateSync());

    auto render = [&](uapmd::SequencerEngine& engine, const fs::path& outputPath) {
        uapmd::OfflineRenderSettings settings;
        settings.outputPath = outputPath;
        settings.startSeconds = 0.0;
        settings.endSeconds = renderSeconds;
        settings.sampleRate = sampleRate;
        settings.bufferSize = bufferSize;
        settings.outputChannels = outputChannels;
        settings.umpBufferSize = umpBufferSize;
        settings.infiniteTailPolicy = uapmd::OfflineInfiniteTailPolicy::LATENCY_FALLBACK;
        std::promise<uapmd::OfflineRenderResult> promise;
        auto result = promise.get_future();
        std::thread renderThread([&engine, settings, promise = std::move(promise)]() mutable {
            promise.set_value(uapmd::renderOfflineProject(engine, settings));
        });
        while (result.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
            remidy::EventLoop::processQueuedTasks();
        renderThread.join();
        remidy::EventLoop::processQueuedTasks();
        return result.get();
    };
    const auto simpleOutput = test_dir_ / "project4-simple.wav";
    const auto dagOutput = test_dir_ / "project4-dag.wav";
    auto simpleRender = render(*simpleEngine, simpleOutput);
    ASSERT_TRUE(simpleRender.success) << simpleRender.errorMessage;

    for (const auto& [instanceId, state] : initialPluginStates)
        if (auto* instance = simpleEngine->getPluginInstance(instanceId))
            instance->stopProcessing();
    for (auto& [instanceId, state] : initialPluginStates)
        if (auto* instance = simpleEngine->getPluginInstance(instanceId))
            instance->loadStateSync(state);
    for (const auto& [instanceId, state] : initialPluginStates)
        if (auto* instance = simpleEngine->getPluginInstance(instanceId))
            instance->startProcessing();
    simpleEngine->resetProcessingState();

    ASSERT_TRUE(convertAllGraphs(*simpleEngine, "urn:uapmd-graph:common/graph/dag/v1"));
    auto dagRender = render(*simpleEngine, dagOutput);
    ASSERT_TRUE(dagRender.success) << dagRender.errorMessage;

    const auto simpleAudio = readRenderedAudioFile(simpleOutput);
    const auto dagAudio = readRenderedAudioFile(dagOutput);
    const auto framesToCompare = static_cast<uint64_t>(sampleRate * renderSeconds);
    ASSERT_EQ(simpleAudio.properties.numChannels, dagAudio.properties.numChannels);
    ASSERT_EQ(simpleAudio.properties.sampleRate, dagAudio.properties.sampleRate);
    ASSERT_GE(simpleAudio.properties.numFrames, framesToCompare);
    ASSERT_GE(dagAudio.properties.numFrames, framesToCompare);
    const auto simplePeak = peakInFrameRange(
        simpleAudio, 0, framesToCompare);
    const auto dagPeak = peakInFrameRange(
        dagAudio, 0, framesToCompare);
    if (simplePeak <= 0.001f && dagPeak <= 0.001f)
        GTEST_SKIP() << "project4 rendered silence because its instrument plug-ins are unavailable";
    ASSERT_GT(simplePeak, 0.001f);
    ASSERT_GT(dagPeak, 0.001f);
    constexpr uint64_t comparisonWindowFrames = sampleRate / 10;
    double maximumChannelRmsRelativeDifference = 0.0;
    double maximumWindowRmsRelativeDifference = 0.0;
    for (uint32_t channel = 0; channel < simpleAudio.properties.numChannels; ++channel) {
        double simpleTotalSquares = 0.0;
        double dagTotalSquares = 0.0;
        for (uint64_t windowStart = 0;
             windowStart < framesToCompare;
             windowStart += comparisonWindowFrames) {
            const auto windowEnd = std::min(
                framesToCompare, windowStart + comparisonWindowFrames);
            double simpleWindowSquares = 0.0;
            double dagWindowSquares = 0.0;
            for (uint64_t frame = windowStart; frame < windowEnd; ++frame) {
                const auto simpleSample = static_cast<double>(simpleAudio.channels[channel][frame]);
                const auto dagSample = static_cast<double>(dagAudio.channels[channel][frame]);
                simpleWindowSquares += simpleSample * simpleSample;
                dagWindowSquares += dagSample * dagSample;
            }
            simpleTotalSquares += simpleWindowSquares;
            dagTotalSquares += dagWindowSquares;
            const auto windowFrames = static_cast<double>(windowEnd - windowStart);
            const auto simpleWindowRms = std::sqrt(simpleWindowSquares / windowFrames);
            const auto dagWindowRms = std::sqrt(dagWindowSquares / windowFrames);
            const auto referenceWindowRms = std::max(simpleWindowRms, dagWindowRms);
            if (referenceWindowRms > 1.0e-4)
                maximumWindowRmsRelativeDifference = std::max(
                    maximumWindowRmsRelativeDifference,
                    std::fabs(simpleWindowRms - dagWindowRms) / referenceWindowRms);
        }
        const auto simpleRms = std::sqrt(simpleTotalSquares / static_cast<double>(framesToCompare));
        const auto dagRms = std::sqrt(dagTotalSquares / static_cast<double>(framesToCompare));
        maximumChannelRmsRelativeDifference = std::max(
            maximumChannelRmsRelativeDifference,
            std::fabs(simpleRms - dagRms) / std::max(simpleRms, dagRms));
    }
    // project4 contains oscillator/physical-model synths whose serialized
    // state does not reproduce sample-identical phases even for simple-to-
    // simple renders. These limits cover that measured control variance while
    // still rejecting the pre-fix DAG result (10.6% channel RMS divergence).
    ASSERT_LT(maximumChannelRmsRelativeDifference, 0.05);
    ASSERT_LT(maximumWindowRmsRelativeDifference, 0.50);
#endif
}

TEST_F(SequencerEngineOutputTest, FullDAGraphUpdatesReportedLatencyAfterNotification) {
    MutableTimingPlugin plugin;
    plugin.latencyInSamples(64);

    auto graph = AudioPluginFullDAGraph::create(4096);
    ASSERT_NE(graph, nullptr);
    auto* busesLayout = graph->getExtension<AudioBusesLayoutExtension>();
    ASSERT_NE(busesLayout, nullptr);
    busesLayout->applyBusesLayout({1, 1, 1, 1});

    ASSERT_EQ(graph->appendNodeSimple(1, &plugin, [] {}), 0);
    EXPECT_EQ(graph->mainOutputLatencyInSamples(), 64u);

    plugin.latencyInSamples(256);
    graph->notifyLatencyChanged();
    EXPECT_EQ(graph->mainOutputLatencyInSamples(), 256u);
}

TEST_F(SequencerEngineOutputTest, SimpleAndFullDAGRenderIdenticalLinearChain) {
    constexpr uint32_t eventBufferSize = 4096;
    constexpr int32_t frameCount = 8;

    MutableTimingPlugin simplePlugin;
    MutableTimingPlugin dagPlugin;
    auto simple = AudioPluginGraph::create(eventBufferSize);
    auto dag = AudioPluginFullDAGraph::create(eventBufferSize);
    ASSERT_NE(simple, nullptr);
    ASSERT_NE(dag, nullptr);

    AudioGraphNodeDescriptor gain;
    gain.node_id = "builtin:track_gain";
    gain.node_type = std::string(webaudio_compat::kGainNodeType);
    gain.parameters.emplace("gain", 0.5);
    ASSERT_EQ(simple->appendNodeSimple(1, &simplePlugin, [] {}), 0);
    ASSERT_EQ(simple->appendBuiltInNodeSimple(gain), 0);
    ASSERT_EQ(dag->appendNodeSimple(2, &dagPlugin, [] {}), 0);
    ASSERT_EQ(dag->appendBuiltInNodeSimple(gain), 0);
    ASSERT_NE(dag->getExtension<AudioBusesLayoutExtension>(), nullptr);
    dag->getExtension<AudioBusesLayoutExtension>()->applyBusesLayout({1, 1, 1, 1});

    remidy::MasterContext simpleMaster;
    remidy::MasterContext dagMaster;
    remidy::AudioProcessContext simpleProcess(simpleMaster, eventBufferSize);
    remidy::AudioProcessContext dagProcess(dagMaster, eventBufferSize);
    simpleProcess.configureMainBus(2, 2, frameCount);
    dagProcess.configureMainBus(2, 2, frameCount);
    simpleProcess.frameCount(frameCount);
    dagProcess.frameCount(frameCount);
    for (uint32_t channel = 0; channel < 2; ++channel) {
        auto* simpleInput = simpleProcess.getFloatInBuffer(0, channel);
        auto* dagInput = dagProcess.getFloatInBuffer(0, channel);
        for (int32_t frame = 0; frame < frameCount; ++frame) {
            const auto sample = static_cast<float>((channel + 1) * (frame + 1));
            simpleInput[frame] = sample;
            dagInput[frame] = sample;
        }
    }

    ASSERT_EQ(simple->processAudio(simpleProcess), 0);
    ASSERT_EQ(dag->processAudio(dagProcess), 0);
    for (uint32_t channel = 0; channel < 2; ++channel)
        for (int32_t frame = 0; frame < frameCount; ++frame)
            EXPECT_FLOAT_EQ(
                simpleProcess.getFloatOutBuffer(0, channel)[frame],
                dagProcess.getFloatOutBuffer(0, channel)[frame]);
}

TEST_F(SequencerEngineOutputTest, OfflineRenderKeepsWarpedTailAudible) {
    constexpr int32_t sampleRate = 48000;
    constexpr uint32_t bufferSize = 256;
    constexpr uint32_t outputChannels = 2;
    constexpr uint32_t umpBufferSize = 65536;
    constexpr uint64_t clipFrames = sampleRate / 10; // 100 ms

    auto engine = uapmd::SequencerEngine::create(sampleRate, bufferSize, umpBufferSize);
    ASSERT_NE(engine, nullptr);
    engine->setEngineActive(true);

    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);

    auto timelineTracks = engine->timeline().tracks();
    ASSERT_LT(static_cast<size_t>(trackIndex), timelineTracks.size());
    auto* timelineTrack = timelineTracks[static_cast<size_t>(trackIndex)];
    ASSERT_NE(timelineTrack, nullptr);

    std::vector<uapmd::AudioWarpPoint> warps{
        uapmd::AudioWarpPoint{0.0, 1.0, uapmd::AudioWarpReferenceType::ClipStart, {}, {}},
        uapmd::AudioWarpPoint{0.05, 0.5, uapmd::AudioWarpReferenceType::ClipStart, {}, {}},
    };

    constexpr int32_t sourceNodeId = 1001;
    auto sourceNode = std::make_unique<uapmd::AudioFileSourceNode>(
        sourceNodeId,
        std::make_unique<SineAudioFileReader>(clipFrames, outputChannels, sampleRate, 440.0, 0.25f),
        static_cast<double>(sampleRate),
        warps);

    uapmd::ClipData clip;
    clip.position = uapmd::TimelinePosition::fromSamples(0, sampleRate);
    clip.durationSamples = sourceNode->totalLength();
    clip.sourceNodeInstanceId = sourceNodeId;
    clip.filepath = "synthetic://warped-sine";
    clip.audioWarps = warps;
    clip.setTimeReference(uapmd::TimeReference::fromContainerStart({}, 0.0), sampleRate);

    const int32_t clipId = timelineTrack->addClip(clip, std::move(sourceNode));
    ASSERT_GE(clipId, 0);

    const auto outputPath = test_dir_ / "warped_render.wav";
    uapmd::OfflineRenderSettings settings;
    settings.outputPath = outputPath;
    settings.startSeconds = 0.0;
    settings.endSeconds = 0.15;
    settings.sampleRate = sampleRate;
    settings.bufferSize = bufferSize;
    settings.outputChannels = outputChannels;
    settings.umpBufferSize = umpBufferSize;
    settings.infiniteTailPolicy = uapmd::OfflineInfiniteTailPolicy::LATENCY_FALLBACK;

    const auto result = uapmd::renderOfflineProject(*engine, settings);
    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_TRUE(fs::exists(outputPath));

    const auto rendered = readRenderedAudioFile(outputPath);
    ASSERT_EQ(rendered.properties.numChannels, outputChannels);
    ASSERT_GT(rendered.properties.numFrames, static_cast<uint64_t>(sampleRate * 0.14));

    const uint64_t stretchedTailStart = static_cast<uint64_t>(sampleRate * 0.11);
    const uint64_t stretchedTailEnd = static_cast<uint64_t>(sampleRate * 0.145);
    EXPECT_GT(peakInFrameRange(rendered, stretchedTailStart, stretchedTailEnd), 0.01f);
}

// ── Clip fragments ────────────────────────────────────────────────────────────

namespace {
    // Two MIDI 2.0 channel voice messages, two words each, a beat apart.
    const std::vector<uapmd_ump_t> kFragmentUmp{
        0x40903C00u, 0x7FFF0000u,
        0x40803C00u, 0x00000000u
    };
    const std::vector<uint64_t> kFragmentTicks{0, 0, 480, 480};

    uapmd::TimelineFacade::ClipAddResult addFragmentTestClip(
        uapmd::SequencerEngine& engine, int32_t trackIndex, int32_t sampleRate) {
        return engine.timeline().addMidiClipToTrack(
            trackIndex,
            uapmd::TimelinePosition::fromSamples(0, sampleRate),
            kFragmentUmp,
            kFragmentTicks,
            480,
            120.0,
            {},
            {},
            "Fragment Source");
    }

    std::optional<uapmd::ProjectUndoResult> moveHistory(
        uapmd::TimelineFacade& timeline,
        bool redo) {
        std::optional<uapmd::ProjectUndoResult> result;
        auto completion = [&result](uapmd::ProjectUndoResult completed) {
            result = std::move(completed);
        };
        if (redo)
            timeline.commands().history().redo(std::move(completion));
        else
            timeline.commands().history().undo(std::move(completion));
        return result;
    }

    class SizedUndoOperation final : public uapmd::ProjectUndoableOperation {
    public:
        SizedUndoOperation(std::string description, size_t sizeInBytes)
            : description_(std::move(description))
            , size_in_bytes_(sizeInBytes) {
        }

        std::string description() const override {
            return description_;
        }

        size_t historySizeInBytes() const override {
            return size_in_bytes_;
        }

        void perform(
            const uapmd::ProjectUndoExecutionContext&,
            uapmd::ProjectUndoCompletion completion) override {
            complete(std::move(completion));
        }

        void undo(
            const uapmd::ProjectUndoExecutionContext&,
            uapmd::ProjectUndoCompletion completion) override {
            complete(std::move(completion));
        }

        void redo(
            const uapmd::ProjectUndoExecutionContext&,
            uapmd::ProjectUndoCompletion completion) override {
            complete(std::move(completion));
        }

    private:
        static void complete(uapmd::ProjectUndoCompletion completion) {
            if (completion)
                completion(uapmd::ProjectUndoResult::success());
        }

        std::string description_;
        size_t size_in_bytes_;
    };
}

TEST(ProjectUndoEngineTest, EvictsOldestCompleteStepsWithinMemoryBudget) {
    uapmd::ProjectUndoEngine undoEngine({
        .maximumHistorySizeInBytes = 10
    });

    undoEngine.perform(std::make_shared<SizedUndoOperation>("First", 6));
    EXPECT_EQ(undoEngine.state().historySizeInBytes, 6u);
    undoEngine.perform(std::make_shared<SizedUndoOperation>("Second", 6));

    // The oldest complete step is evicted as a whole. The newest step remains
    // undoable even though two six-byte estimates do not fit in the budget.
    auto state = undoEngine.state();
    EXPECT_EQ(state.historySizeInBytes, 6u);
    EXPECT_EQ(state.undoDescription, "Second");

    std::optional<uapmd::ProjectUndoResult> result;
    undoEngine.undo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    state = undoEngine.state();
    EXPECT_FALSE(state.canUndo);
    EXPECT_TRUE(state.canRedo);
    EXPECT_EQ(state.redoDescription, "Second");
}

TEST(ProjectUndoEngineTest, RetainsCompoundStepsAsAtomicBudgetUnits) {
    uapmd::ProjectUndoEngine undoEngine({
        .maximumHistorySizeInBytes = 10
    });

    undoEngine.perform(std::make_shared<SizedUndoOperation>("Before compound", 6));
    ASSERT_TRUE(undoEngine.beginCompound("Compound").succeeded());
    undoEngine.perform(std::make_shared<SizedUndoOperation>("Child one", 6));
    undoEngine.perform(std::make_shared<SizedUndoOperation>("Child two", 6));

    auto state = undoEngine.state();
    EXPECT_TRUE(state.compoundOpen);
    EXPECT_EQ(state.historySizeInBytes, 18u);

    std::optional<uapmd::ProjectUndoResult> result;
    undoEngine.endCompound([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    state = undoEngine.state();
    // The compound's own description/container overhead is part of its
    // estimate, so it may exceed the budget as one indivisible step.
    EXPECT_GT(state.historySizeInBytes, state.maximumHistorySizeInBytes);
    EXPECT_EQ(state.undoDescription, "Compound");

    result.reset();
    undoEngine.undo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_FALSE(undoEngine.state().canUndo);
    EXPECT_TRUE(undoEngine.state().canRedo);
    EXPECT_EQ(undoEngine.state().redoDescription, "Compound");
}

TEST_F(SequencerEngineOutputTest, ClipPropertyMutationsUndoAndRedoIndividually) {
    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();
    const auto added = addFragmentTestClip(*engine, trackIndex, sampleRate);
    ASSERT_TRUE(added.success) << added.error;

    auto exercise = [&](auto mutate, auto verifyBefore, auto verifyAfter) {
        const auto before = timeline.captureClipFragment(trackIndex, added.clipId);
        ASSERT_TRUE(before.has_value());
        ASSERT_TRUE(mutate());
        const auto after = timeline.captureClipFragment(trackIndex, added.clipId);
        ASSERT_TRUE(after.has_value());

        const auto undone = moveHistory(timeline, false);
        ASSERT_TRUE(undone.has_value());
        ASSERT_TRUE(undone->succeeded()) << undone->error;
        const auto restored = timeline.captureClipFragment(trackIndex, added.clipId);
        ASSERT_TRUE(restored.has_value());
        verifyBefore(*before, *restored);

        const auto redone = moveHistory(timeline, true);
        ASSERT_TRUE(redone.has_value());
        ASSERT_TRUE(redone->succeeded()) << redone->error;
        const auto reapplied = timeline.captureClipFragment(trackIndex, added.clipId);
        ASSERT_TRUE(reapplied.has_value());
        verifyAfter(*after, *reapplied);
    };

    exercise(
        [&] { return timeline.commands().setClipEnabled(trackIndex, added.clipId, false); },
        [](const auto& before, const auto& actual) {
            EXPECT_EQ(actual.clip.enabled, before.clip.enabled);
        },
        [](const auto& after, const auto& actual) {
            EXPECT_EQ(actual.clip.enabled, after.clip.enabled);
        });
    exercise(
        [&] {
            return timeline.commands().setClipAnchor(
                trackIndex,
                added.clipId,
                uapmd::TimeReference::fromContainerEnd({}, 0.25));
        },
        [](const auto& before, const auto& actual) {
            EXPECT_EQ(actual.clip.timeReference(48000), before.clip.timeReference(48000));
        },
        [](const auto& after, const auto& actual) {
            EXPECT_EQ(actual.clip.timeReference(48000), after.clip.timeReference(48000));
        });
    exercise(
        [&] { return timeline.commands().setClipGain(trackIndex, added.clipId, 0.25); },
        [](const auto& before, const auto& actual) {
            EXPECT_DOUBLE_EQ(actual.clip.gain, before.clip.gain);
        },
        [](const auto& after, const auto& actual) {
            EXPECT_DOUBLE_EQ(actual.clip.gain, after.clip.gain);
        });
    exercise(
        [&] { return timeline.commands().setClipMuted(trackIndex, added.clipId, true); },
        [](const auto& before, const auto& actual) {
            EXPECT_EQ(actual.clip.muted, before.clip.muted);
        },
        [](const auto& after, const auto& actual) {
            EXPECT_EQ(actual.clip.muted, after.clip.muted);
        });
    exercise(
        [&] { return timeline.commands().resizeClip(trackIndex, added.clipId, 12345); },
        [](const auto& before, const auto& actual) {
            EXPECT_EQ(actual.clip.durationSamples, before.clip.durationSamples);
        },
        [](const auto& after, const auto& actual) {
            EXPECT_EQ(actual.clip.durationSamples, after.clip.durationSamples);
        });
    exercise(
        [&] { return timeline.commands().setClipName(trackIndex, added.clipId, "Renamed"); },
        [](const auto& before, const auto& actual) {
            EXPECT_EQ(actual.clip.name, before.clip.name);
        },
        [](const auto& after, const auto& actual) {
            EXPECT_EQ(actual.clip.name, after.clip.name);
        });
    exercise(
        [&] { return timeline.commands().setClipFilepath(trackIndex, added.clipId, "edited.mid"); },
        [](const auto& before, const auto& actual) {
            EXPECT_EQ(actual.clip.filepath, before.clip.filepath);
        },
        [](const auto& after, const auto& actual) {
            EXPECT_EQ(actual.clip.filepath, after.clip.filepath);
        });
    exercise(
        [&] {
            // Renaming a MIDI clip above already set this flag, so flip whatever it is now.
            const auto current = timeline.captureClipFragment(trackIndex, added.clipId)->clip.needsFileSave;
            return timeline.commands().setClipNeedsFileSave(trackIndex, added.clipId, !current);
        },
        [](const auto& before, const auto& actual) {
            EXPECT_EQ(actual.clip.needsFileSave, before.clip.needsFileSave);
        },
        [](const auto& after, const auto& actual) {
            EXPECT_EQ(actual.clip.needsFileSave, after.clip.needsFileSave);
        });

    const std::vector<uapmd::ClipMarker> markers{
        {"marker", 480, uapmd::AudioWarpReferenceType::ClipStart, {}, {}, "Marker"}};
    exercise(
        [&] { return timeline.commands().setClipMarkers(trackIndex, added.clipId, markers); },
        [](const auto& before, const auto& actual) {
            EXPECT_EQ(actual.clip.markers.size(), before.clip.markers.size());
        },
        [](const auto& after, const auto& actual) {
            ASSERT_EQ(actual.clip.markers.size(), after.clip.markers.size());
            EXPECT_EQ(actual.clip.markers[0].markerId, after.clip.markers[0].markerId);
        });

    const std::vector<uapmd::AudioWarpPoint> warps{
        {0.0, 1.0, uapmd::AudioWarpReferenceType::ClipStart, {}, {}},
        {0.5, 0.75, uapmd::AudioWarpReferenceType::ClipStart, {}, {}},
    };
    exercise(
        [&] { return timeline.commands().setClipAudioWarps(trackIndex, added.clipId, warps); },
        [](const auto& before, const auto& actual) {
            EXPECT_EQ(actual.clip.audioWarps.size(), before.clip.audioWarps.size());
        },
        [](const auto& after, const auto& actual) {
            ASSERT_EQ(actual.clip.audioWarps.size(), after.clip.audioWarps.size());
            EXPECT_DOUBLE_EQ(actual.clip.audioWarps[1].speedRatio, after.clip.audioWarps[1].speedRatio);
        });
}

TEST_F(SequencerEngineOutputTest, MasterTrackMarkersAreOwnedByTheEngine) {
    auto engine = uapmd::SequencerEngine::create(48000, 256, 65536);
    ASSERT_NE(engine, nullptr);

    std::vector<uapmd::ClipMarker> markers{
        {"engine-marker", 0.5, uapmd::AudioWarpReferenceType::ClipStart, {}, {}, "Marker"}};
    engine->setMasterTrackMarkers(markers);

    ASSERT_EQ(engine->masterTrackMarkers().size(), 1u);
    EXPECT_EQ(engine->masterTrackMarkers()[0].markerId, "engine-marker");
    EXPECT_DOUBLE_EQ(engine->masterTrackMarkers()[0].clipPositionOffset, 0.5);
}

TEST_F(SequencerEngineOutputTest, TrackDirtyStateIsOwnedByTheEngine) {
    auto engine = uapmd::SequencerEngine::create(48000, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);

    EXPECT_FALSE(engine->isTrackDirty(trackIndex));
    engine->markTrackDirty(trackIndex);
    EXPECT_TRUE(engine->isTrackDirty(trackIndex));
    engine->markTrackDirty(trackIndex, false);
    EXPECT_FALSE(engine->isTrackDirty(trackIndex));

    engine->markTrackDirty(uapmd::kMasterTrackIndex);
    EXPECT_TRUE(engine->isTrackDirty(uapmd::kMasterTrackIndex));
    engine->clearTrackDirtyState();
    EXPECT_FALSE(engine->isTrackDirty(trackIndex));
    EXPECT_FALSE(engine->isTrackDirty(uapmd::kMasterTrackIndex));
}

TEST_F(SequencerEngineOutputTest, ClipFragmentRestoresUnderItsOriginalIdentity) {
    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);

    const auto added = addFragmentTestClip(*engine, trackIndex, sampleRate);
    ASSERT_TRUE(added.success) << added.error;
    auto& timeline = engine->timeline();
    ASSERT_TRUE(timeline.commands().setClipName(trackIndex, added.clipId, "Renamed"));

    const auto fragment = timeline.captureClipFragment(trackIndex, added.clipId);
    ASSERT_TRUE(fragment.has_value());
    const auto capturedReferenceId = fragment->clip.referenceId;
    EXPECT_FALSE(capturedReferenceId.empty());
    EXPECT_EQ(fragment->clip.name, "Renamed");
    EXPECT_EQ(fragment->umpEvents, kFragmentUmp);

    // Capture must not disturb the document.
    ASSERT_NE(timeline.tracks()[trackIndex]->clipManager().getClip(added.clipId), nullptr);

    ASSERT_TRUE(timeline.removeClipFromTrack(trackIndex, added.clipId));
    ASSERT_EQ(timeline.tracks()[trackIndex]->clipManager().clipCount(), 0u);

    // Undoing a delete: the clip must come back as the same object.
    const auto restored = timeline.attachClipFragment(
        trackIndex, *fragment, uapmd::ProjectObjectIdPolicy::Restore);
    ASSERT_TRUE(restored.success) << restored.error;

    const auto* restoredClip =
        timeline.tracks()[trackIndex]->clipManager().getClip(restored.clipId);
    ASSERT_NE(restoredClip, nullptr);
    EXPECT_EQ(restored.clipId, added.clipId);
    EXPECT_EQ(restoredClip->referenceId, capturedReferenceId);
    EXPECT_EQ(restoredClip->name, "Renamed");

    const auto recaptured = timeline.captureClipFragment(trackIndex, restored.clipId);
    ASSERT_TRUE(recaptured.has_value());
    EXPECT_EQ(recaptured->umpEvents, kFragmentUmp);
}

TEST_F(SequencerEngineOutputTest, MidiClipContentUndoRestoresClipIdentityAndEvents) {
    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);

    const auto added = addFragmentTestClip(*engine, trackIndex, sampleRate);
    ASSERT_TRUE(added.success) << added.error;
    auto& timeline = engine->timeline();
    const auto originalReferenceId =
        timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager()
            .getClip(added.clipId)->referenceId;

    const std::vector<uapmd_ump_t> replacementEvents{
        0x40903E00u, 0x7FFF0000u,
        0x40803E00u, 0x00000000u,
    };
    const std::vector<uint64_t> replacementTicks{0, 0, 960, 960};
    ASSERT_TRUE(timeline.replaceMidiClipContent(
        trackIndex, added.clipId, replacementEvents, replacementTicks));

    auto track = timeline.tracks()[static_cast<size_t>(trackIndex)];
    auto* changedClip = track->clipManager().getClip(added.clipId);
    ASSERT_NE(changedClip, nullptr);
    auto changedSource = track->getSourceNode(changedClip->sourceNodeInstanceId);
    ASSERT_NE(changedSource, nullptr);
    ASSERT_TRUE(std::dynamic_pointer_cast<uapmd::MidiClipSourceNode>(changedSource));
    EXPECT_EQ(
        std::dynamic_pointer_cast<uapmd::MidiClipSourceNode>(changedSource)->umpEvents(),
        replacementEvents);

    std::optional<uapmd::ProjectUndoResult> undoResult;
    timeline.commands().history().undo([&undoResult](uapmd::ProjectUndoResult result) {
        undoResult = std::move(result);
    });
    ASSERT_TRUE(undoResult.has_value());
    ASSERT_TRUE(undoResult->succeeded()) << undoResult->error;

    auto* restoredClip = track->clipManager().getClip(added.clipId);
    ASSERT_NE(restoredClip, nullptr);
    EXPECT_EQ(restoredClip->referenceId, originalReferenceId);
    auto restoredSource = track->getSourceNode(restoredClip->sourceNodeInstanceId);
    ASSERT_NE(restoredSource, nullptr);
    auto restoredMidi = std::dynamic_pointer_cast<uapmd::MidiClipSourceNode>(restoredSource);
    ASSERT_NE(restoredMidi, nullptr);
    EXPECT_EQ(restoredMidi->umpEvents(), kFragmentUmp);
    EXPECT_EQ(restoredMidi->eventTimestampsTicks(), kFragmentTicks);

    std::optional<uapmd::ProjectUndoResult> redoResult;
    timeline.commands().history().redo([&redoResult](uapmd::ProjectUndoResult result) {
        redoResult = std::move(result);
    });
    ASSERT_TRUE(redoResult.has_value());
    ASSERT_TRUE(redoResult->succeeded()) << redoResult->error;
    auto* redoneClip = track->clipManager().getClip(added.clipId);
    ASSERT_NE(redoneClip, nullptr);
    EXPECT_EQ(redoneClip->referenceId, originalReferenceId);
    auto redoneSource = track->getSourceNode(redoneClip->sourceNodeInstanceId);
    ASSERT_NE(redoneSource, nullptr);
    auto redoneMidi = std::dynamic_pointer_cast<uapmd::MidiClipSourceNode>(redoneSource);
    ASSERT_NE(redoneMidi, nullptr);
    EXPECT_EQ(redoneMidi->umpEvents(), replacementEvents);
    EXPECT_EQ(redoneMidi->eventTimestampsTicks(), replacementTicks);
}

TEST_F(SequencerEngineOutputTest, MidiEventAppendUndoAndRedo) {
    auto engine = uapmd::SequencerEngine::create(48000, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();
    const auto added = addFragmentTestClip(*engine, trackIndex, 48000);
    ASSERT_TRUE(added.success) << added.error;
    auto* track = timeline.tracks()[static_cast<size_t>(trackIndex)];
    auto readSource = [&] {
        const auto* clip = track->clipManager().getClip(added.clipId);
        return std::dynamic_pointer_cast<uapmd::MidiClipSourceNode>(
            track->getSourceNode(clip->sourceNodeInstanceId));
    };
    auto source = readSource();
    ASSERT_NE(source, nullptr);
    const auto before = source->umpEvents();
    const std::vector<uapmd_ump_t> appended{
        0x40903F00u, 0x7FFF0000u,
    };
    ASSERT_TRUE(timeline.appendMidiEventsToClip(
        trackIndex,
        added.clipId,
        appended,
        {960, 960}));
    source = readSource();
    ASSERT_NE(source, nullptr);
    EXPECT_EQ(source->umpEvents().size(), before.size() + appended.size());
    auto result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    source = readSource();
    ASSERT_NE(source, nullptr);
    EXPECT_EQ(source->umpEvents(), before);
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    source = readSource();
    ASSERT_NE(source, nullptr);
    EXPECT_EQ(source->umpEvents().size(), before.size() + appended.size());
}

TEST_F(SequencerEngineOutputTest, ClipCreationDeletionAndClearUndoAndRedo) {
    ScopedTestEventLoop eventLoop;
    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();

    const auto directlyAdded = addFragmentTestClip(*engine, trackIndex, sampleRate);
    ASSERT_TRUE(directlyAdded.success) << directlyAdded.error;
    EXPECT_EQ(timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager().clipCount(), 1u);
    auto result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager().clipCount(), 0u);
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_NE(
        timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager().getClip(directlyAdded.clipId),
        nullptr);

    const auto first = addFragmentTestClip(*engine, trackIndex, sampleRate);
    const auto second = addFragmentTestClip(*engine, trackIndex, sampleRate);
    ASSERT_TRUE(first.success) << first.error;
    ASSERT_TRUE(second.success) << second.error;
    ASSERT_EQ(timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager().clipCount(), 3u);

    ASSERT_TRUE(timeline.removeClipFromTrack(trackIndex, first.clipId));
    EXPECT_EQ(timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager().clipCount(), 2u);
    result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_NE(
        timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager().getClip(first.clipId),
        nullptr);
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(
        timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager().getClip(first.clipId),
        nullptr);

    ASSERT_TRUE(timeline.clearClipsFromTrack(trackIndex));
    EXPECT_EQ(timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager().clipCount(), 0u);
    remidy::EventLoop::processQueuedTasks();
    result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager().clipCount(), 2u);
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(timeline.tracks()[static_cast<size_t>(trackIndex)]->clipManager().clipCount(), 0u);
}

TEST_F(SequencerEngineOutputTest, TrackCreationAndDeletionUndoAndRedo) {
    ScopedTestEventLoop eventLoop;
    auto engine = uapmd::SequencerEngine::create(48000, 256, 65536);
    ASSERT_NE(engine, nullptr);
    auto& timeline = engine->timeline();

    auto waitForTrackMutation = [](std::optional<int32_t>& index) {
        for (int i = 0; i < 100 && !index.has_value(); ++i) {
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    std::optional<int32_t> addedIndex;
    std::string addError;
    timeline.addEmptyTrack(
        uapmd::ProjectMutationOrigin::User,
        [&](int32_t index, std::string error) {
            addedIndex = index;
            addError = std::move(error);
        });
    waitForTrackMutation(addedIndex);
    ASSERT_TRUE(addedIndex.has_value()) << addError;
    ASSERT_GE(*addedIndex, 0);
    const auto trackCountAfterAdd = engine->tracks().size();
    ASSERT_GT(trackCountAfterAdd, 0u);

    auto result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(engine->tracks().size(), trackCountAfterAdd - 1);
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(engine->tracks().size(), trackCountAfterAdd);

    auto engineForRemoval = uapmd::SequencerEngine::create(48000, 256, 65536);
    ASSERT_NE(engineForRemoval, nullptr);
    const auto removable = engineForRemoval->addEmptyTrack();
    ASSERT_GE(removable, 0);
    auto& removalTimeline = engineForRemoval->timeline();
    std::optional<int32_t> removedIndex;
    std::string removeError;
    removalTimeline.removeTrack(
        removable,
        uapmd::ProjectMutationOrigin::User,
        [&](int32_t index, std::string error) {
            removedIndex = index;
            removeError = std::move(error);
        });
    waitForTrackMutation(removedIndex);
    ASSERT_TRUE(removedIndex.has_value()) << removeError;
    ASSERT_GE(*removedIndex, 0);
    EXPECT_EQ(engineForRemoval->tracks().size(), 0u);
    result = moveHistory(removalTimeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(engineForRemoval->tracks().size(), 1u);
    result = moveHistory(removalTimeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(engineForRemoval->tracks().size(), 0u);
}

TEST_F(SequencerEngineOutputTest, GraphTypeAndConnectionUndoAndRedo) {
    auto engine = uapmd::SequencerEngine::create(48000, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();
    ASSERT_TRUE(timeline.commands().replaceTrackGraphType(
        trackIndex,
        "urn:uapmd-graph:common/graph/dag/v1",
        engine->umpBufferSizeInBytes()));
    auto* graph = engine->tracks()[static_cast<size_t>(trackIndex)]
        ->graph().getExtension<uapmd_graph::GraphConnectionExtension>();
    ASSERT_NE(graph, nullptr);
    // The graph-type migration establishes the default simple topology. Clear
    // that setup topology so this test isolates the authored connection step.
    graph->clearConnections();

    uapmd_graph::AudioPluginGraphConnection connection;
    connection.source.type = uapmd_graph::AudioPluginGraphEndpointType::GraphInput;
    connection.target.type = uapmd_graph::AudioPluginGraphEndpointType::GraphOutput;
    std::string error;
    ASSERT_TRUE(timeline.commands().connectTrackGraph(trackIndex, connection, error)) << error;
    ASSERT_EQ(graph->connections().size(), 1u);

    auto result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_TRUE(graph->connections().empty());
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    ASSERT_EQ(graph->connections().size(), 1u);
    const auto connectionId = graph->connections().front().id;

    ASSERT_TRUE(timeline.commands().disconnectTrackGraphConnection(trackIndex, connectionId, error)) << error;
    EXPECT_TRUE(graph->connections().empty());
    result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(graph->connections().size(), 1u);
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_TRUE(graph->connections().empty());

    // The graph-type replacement itself is also a history item beneath the
    // connection edits. Undoing the three authored steps returns to the
    // simple graph, and redoing restores the full-DAG graph.
    result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(
        engine->tracks()[static_cast<size_t>(trackIndex)]
            ->graph().getExtension<uapmd_graph::GraphConnectionExtension>(),
        nullptr);
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_NE(
        engine->tracks()[static_cast<size_t>(trackIndex)]
            ->graph().getExtension<uapmd_graph::GraphConnectionExtension>(),
        nullptr);
}

TEST_F(SequencerEngineOutputTest, DeviceInputCreationChangeAndRemovalUndoAndRedo) {
    auto engine = uapmd::SequencerEngine::create(48000, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();
    constexpr int32_t sourceNodeId = 7123;
    ASSERT_TRUE(timeline.commands().addDeviceInputToTrack(trackIndex, sourceNodeId, {0, 1}));
    ASSERT_TRUE(timeline.commands().setDeviceInputChannels(trackIndex, sourceNodeId, {2}));
    auto* track = timeline.tracks()[static_cast<size_t>(trackIndex)];
    auto input = std::dynamic_pointer_cast<uapmd::DeviceInputSourceNode>(
        track->getSourceNode(sourceNodeId));
    ASSERT_NE(input, nullptr);
    EXPECT_EQ(input->getInputChannels(), (std::vector<uint32_t>{2}));

    auto result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    input = std::dynamic_pointer_cast<uapmd::DeviceInputSourceNode>(
        track->getSourceNode(sourceNodeId));
    ASSERT_NE(input, nullptr);
    EXPECT_EQ(input->getInputChannels(), (std::vector<uint32_t>{0, 1}));
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;

    ASSERT_TRUE(timeline.commands().removeDeviceInputFromTrack(trackIndex, sourceNodeId));
    EXPECT_EQ(track->getSourceNode(sourceNodeId), nullptr);
    result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_NE(track->getSourceNode(sourceNodeId), nullptr);
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(track->getSourceNode(sourceNodeId), nullptr);
}

TEST_F(SequencerEngineOutputTest, PluginPropertiesStateAndLifecycleUndoAndRedo) {
    ScopedTestEventLoop eventLoop;
    auto pluginHost = std::make_unique<TestPluginHostingAPI>();
    auto* pluginHostObserver = pluginHost.get();
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        48000,
        256,
        65536,
        std::move(pluginHost));
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();

    std::string format = "Test";
    std::string pluginId = "test.plugin";
    std::optional<int32_t> instanceId;
    std::string addError;
    engine->addPluginToTrack(
        trackIndex,
        format,
        pluginId,
        [&](int32_t id, int32_t, std::string error) {
            instanceId = id;
            addError = std::move(error);
        });
    ASSERT_TRUE(instanceId.has_value()) << addError;
    auto* plugin = dynamic_cast<MutableTimingPlugin*>(engine->getPluginInstance(*instanceId));
    ASSERT_NE(plugin, nullptr);

    auto drain = [] {
        for (int i = 0; i < 100; ++i) {
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    auto moveAndDrain = [&](bool redo) {
        std::optional<uapmd::ProjectUndoResult> result;
        if (redo)
            timeline.commands().history().redo([&result](auto completed) { result = std::move(completed); });
        else
            timeline.commands().history().undo([&result](auto completed) { result = std::move(completed); });
        drain();
        return result;
    };

    ASSERT_TRUE(timeline.commands().history().clear());
    plugin->externallySetParameter(2, 0.2);
    plugin->externallySetParameter(2, 0.8);
    drain();
    EXPECT_DOUBLE_EQ(plugin->getParameterValue(2), 0.8);
    EXPECT_FALSE(timeline.commands().history().state().canUndo);

    ASSERT_TRUE(timeline.commands().setPluginBypassed(*instanceId, true));
    EXPECT_TRUE(plugin->bypassed());
    auto result = moveAndDrain(false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_FALSE(plugin->bypassed());
    result = moveAndDrain(true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_TRUE(plugin->bypassed());

    ASSERT_TRUE(timeline.commands().setPluginParameterValue(*instanceId, 4, 0.75));
    EXPECT_DOUBLE_EQ(plugin->getParameterValue(4), 0.75);
    result = moveAndDrain(false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_DOUBLE_EQ(plugin->getParameterValue(4), 0.0);
    result = moveAndDrain(true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_DOUBLE_EQ(plugin->getParameterValue(4), 0.75);

    const remidy::PerNoteControllerContext noteContext{60, 1, 2, 0};
    ASSERT_TRUE(timeline.commands().setPluginPerNoteControllerValue(
        *instanceId,
        remidy::PER_NOTE_CONTROLLER_PER_NOTE,
        noteContext,
        7,
        0.6));
    double noteValue = 0.0;
    ASSERT_TRUE(plugin->getPerNoteControllerValue(60, 7, &noteValue));
    EXPECT_DOUBLE_EQ(noteValue, 0.6);
    result = moveAndDrain(false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    ASSERT_TRUE(plugin->getPerNoteControllerValue(60, 7, &noteValue));
    EXPECT_DOUBLE_EQ(noteValue, 0.0);
    result = moveAndDrain(true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    ASSERT_TRUE(plugin->getPerNoteControllerValue(60, 7, &noteValue));
    EXPECT_DOUBLE_EQ(noteValue, 0.6);

    ASSERT_TRUE(timeline.commands().setPluginGroup(*instanceId, 3));
    EXPECT_EQ(engine->getInstanceGroup(*instanceId), 3u);
    result = moveAndDrain(false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(engine->getInstanceGroup(*instanceId), 0u);
    result = moveAndDrain(true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(engine->getInstanceGroup(*instanceId), 3u);

    std::optional<uapmd::ProjectUndoResult> stateResult;
    timeline.setPluginState(
        *instanceId,
        {1, 2, 3},
        uapmd::ProjectMutationOrigin::User,
        [&stateResult](uapmd::ProjectUndoResult completed) {
            stateResult = std::move(completed);
        });
    drain();
    ASSERT_TRUE(stateResult.has_value());
    ASSERT_TRUE(stateResult->succeeded()) << stateResult->error;
    EXPECT_EQ(plugin->saveStateSync(), (std::vector<uint8_t>{1, 2, 3}));
    stateResult = moveAndDrain(false);
    ASSERT_TRUE(stateResult.has_value());
    ASSERT_TRUE(stateResult->succeeded()) << stateResult->error;
    EXPECT_TRUE(plugin->saveStateSync().empty());
    stateResult = moveAndDrain(true);
    ASSERT_TRUE(stateResult.has_value());
    ASSERT_TRUE(stateResult->succeeded()) << stateResult->error;
    EXPECT_EQ(plugin->saveStateSync(), (std::vector<uint8_t>{1, 2, 3}));

    ASSERT_TRUE(timeline.commands().history().clear());
    plugin->notifyParameterAfterStateCompletion(true);
    plugin->emitParameterDuringStateLoad(false);
    stateResult.reset();
    timeline.loadPluginPreset(
        *instanceId,
        7,
        uapmd::ProjectMutationOrigin::User,
        [&stateResult](uapmd::ProjectUndoResult completed) {
            stateResult = std::move(completed);
        });
    drain();
    ASSERT_TRUE(stateResult.has_value());
    ASSERT_TRUE(stateResult->succeeded()) << stateResult->error;
    EXPECT_EQ(plugin->saveStateSync(), (std::vector<uint8_t>{7}));
    EXPECT_DOUBLE_EQ(plugin->getParameterValue(2), 0.7);
    stateResult = moveAndDrain(false);
    ASSERT_TRUE(stateResult.has_value());
    ASSERT_TRUE(stateResult->succeeded()) << stateResult->error;
    EXPECT_EQ(plugin->saveStateSync(), (std::vector<uint8_t>{1, 2, 3}));
    EXPECT_FALSE(timeline.commands().history().state().canUndo);
    EXPECT_TRUE(timeline.commands().history().state().canRedo);
    stateResult = moveAndDrain(true);
    ASSERT_TRUE(stateResult.has_value());
    ASSERT_TRUE(stateResult->succeeded()) << stateResult->error;
    EXPECT_EQ(plugin->saveStateSync(), (std::vector<uint8_t>{7}));

    plugin->setStateFromHost({9, 8, 7});
    pluginHostObserver->notifyPluginStateChanged(*instanceId);
    drain();
    EXPECT_EQ(plugin->saveStateSync(), (std::vector<uint8_t>{9, 8, 7}));
    // A state-dirty notification has no user-action provenance. It refreshes
    // the snapshot but must not overwrite the existing preset history.
    EXPECT_EQ(timeline.commands().history().state().undoDescription, "Load plug-in preset");

    pluginHostObserver->configureStateCompletionParameterNotification(true, 0.9);
    ASSERT_TRUE(timeline.commands().history().clear());
    std::optional<uapmd::ProjectUndoResult> lifecycleResult;
    timeline.recordPluginInstanceAddition(
        *instanceId,
        uapmd::ProjectMutationOrigin::User,
        [&lifecycleResult](uapmd::ProjectUndoResult completed) {
            lifecycleResult = std::move(completed);
        });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    lifecycleResult = moveAndDrain(false);
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    EXPECT_EQ(engine->findTrackIndexForInstance(*instanceId), -1);
    lifecycleResult = moveAndDrain(true);
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    ASSERT_EQ(engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().size(), 1u);

    const auto restoredInstanceId =
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().front();
    ASSERT_TRUE(timeline.commands().history().clear());
    lifecycleResult.reset();
    timeline.removePluginInstance(
        restoredInstanceId,
        uapmd::ProjectMutationOrigin::User,
        [&lifecycleResult](uapmd::ProjectUndoResult completed) {
            lifecycleResult = std::move(completed);
        });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    EXPECT_TRUE(engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().empty());
    lifecycleResult = moveAndDrain(false);
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    EXPECT_EQ(engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().size(), 1u);
    EXPECT_TRUE(timeline.commands().history().state().canRedo);
    EXPECT_EQ(timeline.commands().history().state().redoDescription, "Remove plug-in");
    lifecycleResult = moveAndDrain(true);
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    EXPECT_TRUE(engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().empty());
}

TEST_F(SequencerEngineOutputTest, PluginRemovalUndoPreservesOnlyRemovalHistoryEntry) {
    ScopedTestEventLoop eventLoop;
    auto pluginHost = std::make_unique<TestPluginHostingAPI>();
    auto* pluginHostObserver = pluginHost.get();
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        48000,
        256,
        65536,
        std::move(pluginHost));
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();

    std::optional<int32_t> instanceId;
    std::string addError;
    std::string format = "Test";
    std::string pluginId = "test.plugin";
    engine->addPluginToTrack(
        trackIndex,
        format,
        pluginId,
        [&instanceId, &addError](int32_t id, int32_t, std::string error) {
            instanceId = id;
            addError = std::move(error);
        });
    ASSERT_TRUE(instanceId.has_value()) << addError;
    auto* plugin = dynamic_cast<MutableTimingPlugin*>(
        engine->getPluginInstance(*instanceId));
    ASSERT_NE(plugin, nullptr);
    plugin->setStateFromHost({7});
    plugin->externallySetParameter(2, 0.7);

    // The restored instance emits a different parameter value well after the
    // completion callback, from another thread. Notification arrival timing
    // must not turn synchronization traffic into another history operation.
    pluginHostObserver->configureStateCompletionParameterNotification(
        true,
        0.9,
        7,
        true);
    ASSERT_TRUE(timeline.commands().history().clear());

    auto drain = [] {
        for (int i = 0; i < 100; ++i) {
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    std::optional<uapmd::ProjectUndoResult> lifecycleResult;
    timeline.removePluginInstance(
        *instanceId,
        uapmd::ProjectMutationOrigin::User,
        [&lifecycleResult](uapmd::ProjectUndoResult result) {
            lifecycleResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;

    const auto afterRemoval = timeline.commands().history().state();
    ASSERT_TRUE(afterRemoval.canUndo);
    EXPECT_FALSE(afterRemoval.canRedo);
    EXPECT_EQ(afterRemoval.undoDescription, "Remove plug-in");
    const auto removalHistorySize = afterRemoval.historySizeInBytes;

    lifecycleResult.reset();
    timeline.commands().history().undo([&lifecycleResult](uapmd::ProjectUndoResult result) {
        lifecycleResult = std::move(result);
    });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;

    const auto afterUndo = timeline.commands().history().state();
    EXPECT_FALSE(afterUndo.canUndo);
    EXPECT_TRUE(afterUndo.canRedo);
    EXPECT_TRUE(afterUndo.undoDescription.empty());
    EXPECT_EQ(afterUndo.redoDescription, "Remove plug-in");
    EXPECT_EQ(afterUndo.historySizeInBytes, removalHistorySize);
    EXPECT_EQ(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().size(),
        1u);

    lifecycleResult.reset();
    timeline.commands().history().redo([&lifecycleResult](uapmd::ProjectUndoResult result) {
        lifecycleResult = std::move(result);
    });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    const auto afterRedo = timeline.commands().history().state();
    ASSERT_TRUE(afterRedo.canUndo);
    EXPECT_FALSE(afterRedo.canRedo);
    EXPECT_EQ(afterRedo.undoDescription, "Remove plug-in");
    EXPECT_TRUE(afterRedo.redoDescription.empty());
    EXPECT_TRUE(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().empty());
}

TEST_F(SequencerEngineOutputTest, DexedVst3AddDeleteUndoRemovalThenUndoAddition) {
    ScopedTestEventLoop eventLoop;
    auto pluginHost = std::make_unique<TestPluginHostingAPI>();
    auto* pluginHostObserver = pluginHost.get();
    pluginHostObserver->configureStateCompletionParameterNotification(
        true,
        0.9,
        7,
        true);
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        48000,
        256,
        65536,
        std::move(pluginHost));
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();

    std::optional<int32_t> instanceId;
    std::string addError;
    std::string format = "VST3";
    std::string pluginId = "Dexed";
    engine->addPluginToTrack(
        trackIndex,
        format,
        pluginId,
        [&instanceId, &addError](int32_t id, int32_t, std::string error) {
            instanceId = id;
            addError = std::move(error);
        });
    ASSERT_TRUE(instanceId.has_value()) << addError;
    auto* addedPlugin = pluginHostObserver->mutableInstance(*instanceId);
    ASSERT_NE(addedPlugin, nullptr);
    addedPlugin->setStateFromHost({7});
    addedPlugin->externallySetParameter(2, 0.7);

    auto drain = [] {
        for (int i = 0; i < 100; ++i) {
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    std::optional<uapmd::ProjectUndoResult> lifecycleResult;
    timeline.recordPluginInstanceAddition(
        *instanceId,
        uapmd::ProjectMutationOrigin::User,
        [&lifecycleResult](uapmd::ProjectUndoResult result) {
            lifecycleResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;

    lifecycleResult.reset();
    timeline.removePluginInstance(
        *instanceId,
        uapmd::ProjectMutationOrigin::User,
        [&lifecycleResult](uapmd::ProjectUndoResult result) {
            lifecycleResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    ASSERT_TRUE(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().empty());

    const auto commandHistory = timeline.commands().history().state();
    EXPECT_TRUE(commandHistory.canUndo);
    EXPECT_FALSE(commandHistory.canRedo);
    EXPECT_EQ(commandHistory.undoDescription, "Remove plug-in");

    lifecycleResult.reset();
    timeline.commands().history().undo(
        [&lifecycleResult](uapmd::ProjectUndoResult result) {
            lifecycleResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    ASSERT_EQ(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().size(),
        1u);
    EXPECT_NE(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().front(),
        *instanceId);

    const auto afterUndoRemoval = timeline.commands().history().state();
    EXPECT_TRUE(afterUndoRemoval.canUndo);
    EXPECT_TRUE(afterUndoRemoval.canRedo);
    EXPECT_EQ(afterUndoRemoval.undoDescription, "Add plug-in");
    EXPECT_EQ(afterUndoRemoval.redoDescription, "Remove plug-in");

    lifecycleResult.reset();
    timeline.commands().history().undo(
        [&lifecycleResult](uapmd::ProjectUndoResult result) {
            lifecycleResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    EXPECT_TRUE(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().empty());

    const auto afterUndoAddition = timeline.commands().history().state();
    EXPECT_FALSE(afterUndoAddition.canUndo);
    EXPECT_TRUE(afterUndoAddition.canRedo);
    EXPECT_EQ(afterUndoAddition.redoDescription, "Add plug-in");

    lifecycleResult.reset();
    timeline.commands().history().redo(
        [&lifecycleResult](uapmd::ProjectUndoResult result) {
            lifecycleResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    ASSERT_EQ(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().size(),
        1u);
    const auto afterRedoAddition = timeline.commands().history().state();
    EXPECT_TRUE(afterRedoAddition.canUndo);
    EXPECT_TRUE(afterRedoAddition.canRedo);
    EXPECT_EQ(afterRedoAddition.undoDescription, "Add plug-in");
    EXPECT_EQ(afterRedoAddition.redoDescription, "Remove plug-in");

    lifecycleResult.reset();
    timeline.commands().history().redo(
        [&lifecycleResult](uapmd::ProjectUndoResult result) {
            lifecycleResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(lifecycleResult.has_value());
    ASSERT_TRUE(lifecycleResult->succeeded()) << lifecycleResult->error;
    EXPECT_TRUE(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().empty());
    const auto afterRedoRemoval = timeline.commands().history().state();
    EXPECT_TRUE(afterRedoRemoval.canUndo);
    EXPECT_FALSE(afterRedoRemoval.canRedo);
    EXPECT_EQ(afterRedoRemoval.undoDescription, "Remove plug-in");
}

TEST_F(SequencerEngineOutputTest, PluginUndoableActionsResolveRestoredInstanceByPersistentAddress) {
    ScopedTestEventLoop eventLoop;
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        48000,
        256,
        65536,
        std::make_unique<TestPluginHostingAPI>());
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();

    std::optional<int32_t> originalInstanceId;
    std::string addError;
    std::string format = "VST3";
    std::string pluginId = "Dexed";
    engine->addPluginToTrack(
        trackIndex,
        format,
        pluginId,
        [&originalInstanceId, &addError](int32_t id, int32_t, std::string error) {
            originalInstanceId = id;
            addError = std::move(error);
        });
    ASSERT_TRUE(originalInstanceId.has_value()) << addError;
    auto* original = dynamic_cast<MutableTimingPlugin*>(
        engine->getPluginInstance(*originalInstanceId));
    ASSERT_NE(original, nullptr);
    original->setStateFromHost({1});

    auto drain = [] {
        for (int i = 0; i < 100; ++i) {
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    auto undoAndDrain = [&] {
        std::optional<uapmd::ProjectUndoResult> result;
        timeline.commands().history().undo(
            [&result](uapmd::ProjectUndoResult completed) {
                result = std::move(completed);
            });
        drain();
        return result;
    };

    ASSERT_TRUE(timeline.commands().setPluginBypassed(*originalInstanceId, true));
    ASSERT_TRUE(timeline.commands().setPluginParameterValue(
        *originalInstanceId, 4, 0.75));
    const remidy::PerNoteControllerContext noteContext{60, 1, 2, 0};
    ASSERT_TRUE(timeline.commands().setPluginPerNoteControllerValue(
        *originalInstanceId,
        remidy::PER_NOTE_CONTROLLER_PER_NOTE,
        noteContext,
        7,
        0.6));
    ASSERT_TRUE(timeline.commands().setPluginGroup(*originalInstanceId, 3));

    std::optional<uapmd::ProjectUndoResult> mutationResult;
    timeline.setPluginState(
        *originalInstanceId,
        {2},
        uapmd::ProjectMutationOrigin::User,
        [&mutationResult](uapmd::ProjectUndoResult result) {
            mutationResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(mutationResult.has_value());
    ASSERT_TRUE(mutationResult->succeeded()) << mutationResult->error;

    mutationResult.reset();
    timeline.loadPluginPreset(
        *originalInstanceId,
        7,
        uapmd::ProjectMutationOrigin::User,
        [&mutationResult](uapmd::ProjectUndoResult result) {
            mutationResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(mutationResult.has_value());
    ASSERT_TRUE(mutationResult->succeeded()) << mutationResult->error;

    mutationResult.reset();
    timeline.removePluginInstance(
        *originalInstanceId,
        uapmd::ProjectMutationOrigin::User,
        [&mutationResult](uapmd::ProjectUndoResult result) {
            mutationResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(mutationResult.has_value());
    ASSERT_TRUE(mutationResult->succeeded()) << mutationResult->error;

    auto result = undoAndDrain();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    ASSERT_EQ(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().size(),
        1u);
    const auto restoredInstanceId =
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().front();
    ASSERT_NE(restoredInstanceId, *originalInstanceId);
    auto* restored = dynamic_cast<MutableTimingPlugin*>(
        engine->getPluginInstance(restoredInstanceId));
    ASSERT_NE(restored, nullptr);
    EXPECT_TRUE(restored->bypassed());
    EXPECT_EQ(timeline.commands().history().state().undoDescription, "Load plug-in preset");

    result = undoAndDrain();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(restored->saveStateSync(), (std::vector<uint8_t>{2}));
    EXPECT_EQ(timeline.commands().history().state().undoDescription, "Load plug-in state");

    result = undoAndDrain();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(restored->saveStateSync(), (std::vector<uint8_t>{1}));
    EXPECT_EQ(
        timeline.commands().history().state().undoDescription,
        "Change plug-in UMP group");

    result = undoAndDrain();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(engine->getInstanceGroup(restoredInstanceId), 0u);
    EXPECT_EQ(
        timeline.commands().history().state().undoDescription,
        "Change per-note plug-in parameter");

    result = undoAndDrain();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(timeline.commands().history().state().undoDescription, "Change plug-in parameter");

    result = undoAndDrain();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(timeline.commands().history().state().undoDescription, "Bypass plug-in");

    result = undoAndDrain();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_FALSE(restored->bypassed());
    EXPECT_FALSE(timeline.commands().history().state().canUndo);
    EXPECT_TRUE(timeline.commands().history().state().canRedo);
    EXPECT_EQ(timeline.commands().history().state().redoDescription, "Bypass plug-in");
}

TEST_F(SequencerEngineOutputTest, PluginGraphConnectionUndoResolvesRestoredInstance) {
    ScopedTestEventLoop eventLoop;
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        48000,
        256,
        65536,
        std::make_unique<TestPluginHostingAPI>());
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();
    ASSERT_TRUE(timeline.commands().replaceTrackGraphType(
        trackIndex,
        "urn:uapmd-graph:common/graph/dag/v1",
        engine->umpBufferSizeInBytes()));
    ASSERT_TRUE(timeline.commands().history().clear());

    std::optional<int32_t> originalInstanceId;
    std::string addError;
    std::string format = "VST3";
    std::string pluginId = "Dexed";
    engine->addPluginToTrack(
        trackIndex,
        format,
        pluginId,
        [&originalInstanceId, &addError](int32_t id, int32_t, std::string error) {
            originalInstanceId = id;
            addError = std::move(error);
        });
    ASSERT_TRUE(originalInstanceId.has_value()) << addError;
    auto* pluginNode = engine->tracks()[static_cast<size_t>(trackIndex)]
        ->graph().getPluginNode(*originalInstanceId);
    ASSERT_NE(pluginNode, nullptr);

    auto* graph = engine->tracks()[static_cast<size_t>(trackIndex)]
        ->graph().getExtension<uapmd_graph::GraphConnectionExtension>();
    ASSERT_NE(graph, nullptr);
    graph->clearConnections();
    uapmd_graph::AudioPluginGraphConnection connection;
    connection.source.type = uapmd_graph::AudioPluginGraphEndpointType::GraphInput;
    connection.target.type = uapmd_graph::AudioPluginGraphEndpointType::Plugin;
    connection.target.instance_id = *originalInstanceId;
    connection.target.node_id = pluginNode->nodeId();
    std::string connectionError;
    ASSERT_TRUE(timeline.commands().connectTrackGraph(
        trackIndex, connection, connectionError)) << connectionError;
    ASSERT_EQ(graph->connections().size(), 1u);

    auto drain = [] {
        for (int i = 0; i < 100; ++i) {
            remidy::EventLoop::processQueuedTasks();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    auto undoAndDrain = [&] {
        std::optional<uapmd::ProjectUndoResult> result;
        timeline.commands().history().undo(
            [&result](uapmd::ProjectUndoResult completed) {
                result = std::move(completed);
            });
        drain();
        return result;
    };

    std::optional<uapmd::ProjectUndoResult> removalResult;
    timeline.removePluginInstance(
        *originalInstanceId,
        uapmd::ProjectMutationOrigin::User,
        [&removalResult](uapmd::ProjectUndoResult result) {
            removalResult = std::move(result);
        });
    drain();
    ASSERT_TRUE(removalResult.has_value());
    ASSERT_TRUE(removalResult->succeeded()) << removalResult->error;

    auto result = undoAndDrain();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    ASSERT_EQ(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().size(),
        1u);
    EXPECT_NE(
        engine->tracks()[static_cast<size_t>(trackIndex)]->orderedInstanceIds().front(),
        *originalInstanceId);
    EXPECT_EQ(timeline.commands().history().state().undoDescription, "Connect track graph");

    result = undoAndDrain();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_TRUE(graph->connections().empty());
}

TEST_F(SequencerEngineOutputTest, AudioClipContentUndoRestoresSourceAndMetadata) {
    constexpr int32_t sampleRate = 48000;
    constexpr uint64_t frameCount = 480;
    const auto audioPath = test_dir_ / "undo-audio.wav";
    choc::audio::AudioFileProperties properties;
    properties.sampleRate = sampleRate;
    properties.numChannels = 2;
    properties.numFrames = frameCount;
    properties.bitDepth = choc::audio::BitDepth::float32;
    auto writer = choc::audio::WAVAudioFileFormat<true>().createWriter(
        audioPath.string(), properties);
    ASSERT_NE(writer, nullptr);
    choc::buffer::ChannelArrayBuffer<float> audioBuffer(2, frameCount);
    for (uint32_t channel = 0; channel < 2; ++channel)
        for (uint32_t frame = 0; frame < frameCount; ++frame)
            audioBuffer.getSample(channel, frame) =
                channel == 0 ? 0.1f : -0.1f;
    ASSERT_TRUE(writer->appendFrames(audioBuffer.getView()));
    ASSERT_TRUE(writer->flush());
    writer.reset();
    const auto replacementPath = test_dir_ / "undo-audio-replacement.wav";
    ASSERT_TRUE(fs::copy_file(
        audioPath,
        replacementPath,
        fs::copy_options::overwrite_existing));

    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();
    auto added = timeline.addAudioClipToTrack(
        trackIndex,
        uapmd::TimelinePosition::fromSamples(0, sampleRate),
        std::make_unique<SineAudioFileReader>(frameCount, 2, sampleRate, 440.0, 0.2f),
        audioPath.string());
    ASSERT_TRUE(added.success) << added.error;

    const std::vector<uapmd::ClipMarker> markers{
        {"phrase", 120, uapmd::AudioWarpReferenceType::ClipStart, {}, {}, "Phrase"}};
    const std::vector<uapmd::AudioWarpPoint> warps{
        {0.0, 1.0, uapmd::AudioWarpReferenceType::ClipStart, {}, {}},
        {0.25, 0.5, uapmd::AudioWarpReferenceType::ClipStart, {}, {}},
    };
    ASSERT_TRUE(timeline.replaceAudioClipContent(
        trackIndex,
        added.clipId,
        replacementPath.string(),
        markers,
        warps,
        {}));
    auto changed = timeline.captureClipFragment(trackIndex, added.clipId);
    ASSERT_TRUE(changed.has_value());
    ASSERT_EQ(changed->clip.markers.size(), 1u);
    ASSERT_EQ(changed->clip.audioWarps.size(), 2u);

    auto result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    auto restored = timeline.captureClipFragment(trackIndex, added.clipId);
    ASSERT_TRUE(restored.has_value());
    EXPECT_TRUE(restored->clip.markers.empty());
    EXPECT_TRUE(restored->clip.audioWarps.empty());

    // Redo must report a missing source as a replay failure without consuming
    // the redo entry. Recreating the source then allows the same redo to be
    // retried successfully.
    ASSERT_TRUE(fs::remove(replacementPath));
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    EXPECT_FALSE(result->succeeded());
    EXPECT_FALSE(result->error.empty());
    // The earlier clip-creation step is still undoable; the failed redo must
    // leave the replacement entry itself on the redo side.
    EXPECT_TRUE(timeline.commands().history().state().canUndo);
    EXPECT_TRUE(timeline.commands().history().state().canRedo);

    ASSERT_TRUE(fs::copy_file(
        audioPath,
        replacementPath,
        fs::copy_options::overwrite_existing));
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    auto redone = timeline.captureClipFragment(trackIndex, added.clipId);
    ASSERT_TRUE(redone.has_value());
    EXPECT_EQ(redone->clip.markers.size(), 1u);
    EXPECT_EQ(redone->clip.audioWarps.size(), 2u);
}

TEST_F(SequencerEngineOutputTest, TrackPropertiesAndDeviceRoutingUndoAndRedo) {
    auto engine = uapmd::SequencerEngine::create(48000, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto firstTrack = engine->addEmptyTrack();
    const auto secondTrack = engine->addEmptyTrack();
    ASSERT_GE(firstTrack, 0);
    ASSERT_GE(secondTrack, 0);

    auto& timeline = engine->timeline();
    ASSERT_TRUE(timeline.commands().setTrackGain(firstTrack, 0.5));
    ASSERT_TRUE(timeline.commands().history().state().canUndo);
    std::optional<uapmd::ProjectUndoResult> result;
    timeline.commands().history().undo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_DOUBLE_EQ(engine->tracks()[static_cast<size_t>(firstTrack)]->trackGain(), 1.0);
    timeline.commands().history().redo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_DOUBLE_EQ(engine->tracks()[static_cast<size_t>(firstTrack)]->trackGain(), 0.5);

    ASSERT_TRUE(timeline.commands().setTrackMuted(firstTrack, true));
    timeline.commands().history().undo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_FALSE(engine->tracks()[static_cast<size_t>(firstTrack)]->muted());

    ASSERT_TRUE(timeline.commands().setTrackBypassed(firstTrack, true));
    timeline.commands().history().undo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_FALSE(engine->tracks()[static_cast<size_t>(firstTrack)]->bypassed());

    ASSERT_TRUE(timeline.commands().setTrackFreezePolicyEnabled(firstTrack, true));
    EXPECT_EQ(
        engine->frozenTrackManager().freezePolicyForTrack(firstTrack),
        uapmd::FrozenTrackManager::FreezePolicy::On);
    timeline.commands().history().undo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(
        engine->frozenTrackManager().freezePolicyForTrack(firstTrack),
        uapmd::FrozenTrackManager::FreezePolicy::Off);

    auto latencySettings = engine->latencyCompensationManager()->projectSettings();
    latencySettings.playback_compensation_mode =
        uapmd::PlaybackCompensationMode::LOW_LATENCY;
    latencySettings.input_monitoring_policy = uapmd::InputMonitoringPolicy::OFF;
    latencySettings.record_armed_track_indexes = {firstTrack};
    latencySettings.monitored_track_indexes = {secondTrack};
    ASSERT_TRUE(timeline.commands().setLatencyCompensationSettings(latencySettings));
    timeline.commands().history().undo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result->succeeded()) << result->error;
    const auto restoredLatencySettings =
        engine->latencyCompensationManager()->projectSettings();
    EXPECT_NE(
        restoredLatencySettings.playback_compensation_mode,
        uapmd::PlaybackCompensationMode::LOW_LATENCY);
    EXPECT_NE(
        restoredLatencySettings.input_monitoring_policy,
        uapmd::InputMonitoringPolicy::OFF);
    EXPECT_TRUE(restoredLatencySettings.record_armed_track_indexes.empty());
    EXPECT_TRUE(restoredLatencySettings.monitored_track_indexes.empty());

    const auto clip = addFragmentTestClip(*engine, firstTrack, 48000);
    ASSERT_TRUE(clip.success) << clip.error;
    EXPECT_FALSE(timeline.commands().addDeviceInputToTrack(firstTrack, clip.sourceNodeId, {0, 1}));

    constexpr int32_t sourceNodeId = 9001;
    ASSERT_TRUE(timeline.commands().addDeviceInputToTrack(firstTrack, sourceNodeId, {2, 3}));
    auto track = timeline.tracks()[static_cast<size_t>(firstTrack)];
    auto input = std::dynamic_pointer_cast<uapmd::DeviceInputSourceNode>(
        track->getSourceNode(sourceNodeId));
    ASSERT_NE(input, nullptr);
    EXPECT_EQ(input->getInputChannels(), (std::vector<uint32_t>{2, 3}));

    ASSERT_TRUE(timeline.commands().setDeviceInputChannels(firstTrack, sourceNodeId, {4}));
    timeline.commands().history().undo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result->succeeded()) << result->error;
    input = std::dynamic_pointer_cast<uapmd::DeviceInputSourceNode>(
        track->getSourceNode(sourceNodeId));
    ASSERT_NE(input, nullptr);
    EXPECT_EQ(input->getInputChannels(), (std::vector<uint32_t>{2, 3}));

    timeline.commands().history().undo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_EQ(track->getSourceNode(sourceNodeId), nullptr);
    timeline.commands().history().redo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_NE(track->getSourceNode(sourceNodeId), nullptr);

    ASSERT_TRUE(timeline.commands().setTrackSolo(firstTrack, true));
    ASSERT_TRUE(timeline.commands().setTrackSolo(secondTrack, true));
    timeline.commands().history().undo([&result](uapmd::ProjectUndoResult completed) {
        result = std::move(completed);
    });
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_TRUE(engine->tracks()[static_cast<size_t>(firstTrack)]->solo());
    EXPECT_FALSE(engine->tracks()[static_cast<size_t>(secondTrack)]->solo());
}

TEST_F(SequencerEngineOutputTest, ClipFragmentCarriesExtensionOwnedState) {
    // Stands in for a feature that owns state the document cannot see, such as
    // a plug-in's opaque per-clip state.
    struct RecordingExtension : uapmd::ProjectSerializationExtension {
        std::string capturedFrom;
        std::string restoredOnto;
        std::vector<uint8_t> restoredState;

        std::string_view extensionId() const override { return "test.fragment-state"; }

        bool captureClipFragmentState(const uapmd::ProjectObjectId& clipId,
                                      std::vector<uint8_t>& state,
                                      std::string&) override {
            capturedFrom = clipId;
            state = {0xDE, 0xAD, 0xBE, 0xEF};
            return true;
        }

        bool restoreClipFragmentState(const uapmd::ProjectObjectId& clipId,
                                      const std::vector<uint8_t>& state,
                                      std::string&) override {
            restoredOnto = clipId;
            restoredState = state;
            return true;
        }
    } extension;

    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();
    timeline.addProjectSerializationExtension(extension);

    const auto added = addFragmentTestClip(*engine, trackIndex, sampleRate);
    ASSERT_TRUE(added.success) << added.error;

    const auto fragment = timeline.captureClipFragment(trackIndex, added.clipId);
    ASSERT_TRUE(fragment.has_value());
    const auto capturedReferenceId = fragment->clip.referenceId;
    EXPECT_EQ(extension.capturedFrom, capturedReferenceId);
    ASSERT_TRUE(fragment->extensionState.contains("test.fragment-state"));
    EXPECT_EQ(fragment->extensionState.at("test.fragment-state"),
              (std::vector<uint8_t>{0xDE, 0xAD, 0xBE, 0xEF}));

    // Pasting hands the state back addressed by the clip's *new* identity, so
    // that the extension attaches it to the object that now exists.
    const auto pasted = timeline.attachClipFragment(
        trackIndex, *fragment, uapmd::ProjectObjectIdPolicy::Mint);
    ASSERT_TRUE(pasted.success) << pasted.error;
    EXPECT_EQ(extension.restoredState, (std::vector<uint8_t>{0xDE, 0xAD, 0xBE, 0xEF}));
    EXPECT_FALSE(extension.restoredOnto.empty());
    EXPECT_NE(extension.restoredOnto, capturedReferenceId);

    // Restoring instead addresses it by the identity it was captured under.
    ASSERT_TRUE(timeline.removeClipFromTrack(trackIndex, added.clipId));
    const auto restored = timeline.attachClipFragment(
        trackIndex, *fragment, uapmd::ProjectObjectIdPolicy::Restore);
    ASSERT_TRUE(restored.success) << restored.error;
    EXPECT_EQ(extension.restoredOnto, capturedReferenceId);

    timeline.removeProjectSerializationExtension(extension);
}

TEST_F(SequencerEngineOutputTest, ClipFragmentCaptureFailsRatherThanLosingExtensionState) {
    // An extension that cannot capture its state must not yield a fragment that
    // merely looks complete: restoring one would silently discard the user's
    // work with no way to notice or recover it.
    struct FailingExtension : uapmd::ProjectSerializationExtension {
        std::string_view extensionId() const override { return "test.failing"; }
        bool captureClipFragmentState(const uapmd::ProjectObjectId&,
                                      std::vector<uint8_t>&,
                                      std::string& error) override {
            error = "cannot archive right now";
            return false;
        }
    } extension;

    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();

    const auto added = addFragmentTestClip(*engine, trackIndex, sampleRate);
    ASSERT_TRUE(added.success) << added.error;

    // Without the extension the capture succeeds.
    ASSERT_TRUE(timeline.captureClipFragment(trackIndex, added.clipId).has_value());

    timeline.addProjectSerializationExtension(extension);
    EXPECT_FALSE(timeline.captureClipFragment(trackIndex, added.clipId).has_value());
    timeline.removeProjectSerializationExtension(extension);
}

TEST_F(SequencerEngineOutputTest, ClipFragmentCaptureIsRefusedInsideATransaction) {
    // Archiving a plug-in's state is illegal while its document is being
    // edited, which is exactly what an open transaction holds. The refusal
    // belongs at this boundary so the mistake is reported at the call site.
    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();

    const auto added = addFragmentTestClip(*engine, trackIndex, sampleRate);
    ASSERT_TRUE(added.success) << added.error;
    ASSERT_TRUE(timeline.captureClipFragment(trackIndex, added.clipId).has_value());

    {
        uapmd::ScopedDocumentTransaction transaction(timeline);
        EXPECT_FALSE(timeline.captureClipFragment(trackIndex, added.clipId).has_value());
    }

    // And succeeds again once the transaction closes.
    EXPECT_TRUE(timeline.captureClipFragment(trackIndex, added.clipId).has_value());
}

TEST_F(SequencerEngineOutputTest, ClipFragmentMintsANewIdentityWhenAttachedAlongside) {
    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);

    const auto added = addFragmentTestClip(*engine, trackIndex, sampleRate);
    ASSERT_TRUE(added.success) << added.error;
    auto& timeline = engine->timeline();

    const auto fragment = timeline.captureClipFragment(trackIndex, added.clipId);
    ASSERT_TRUE(fragment.has_value());

    // Pasting alongside the original: a second, distinct clip.
    const auto pasted = timeline.attachClipFragment(
        trackIndex, *fragment, uapmd::ProjectObjectIdPolicy::Mint);
    ASSERT_TRUE(pasted.success) << pasted.error;
    EXPECT_NE(pasted.clipId, added.clipId);
    EXPECT_EQ(timeline.tracks()[trackIndex]->clipManager().clipCount(), 2u);

    const auto* pastedClip =
        timeline.tracks()[trackIndex]->clipManager().getClip(pasted.clipId);
    ASSERT_NE(pastedClip, nullptr);
    EXPECT_FALSE(pastedClip->referenceId.empty());
    EXPECT_NE(pastedClip->referenceId, fragment->clip.referenceId);
    // Content still copies across even though identity does not.
    const auto pastedFragment = timeline.captureClipFragment(trackIndex, pasted.clipId);
    ASSERT_TRUE(pastedFragment.has_value());
    EXPECT_EQ(pastedFragment->umpEvents, kFragmentUmp);
}

// ── Track fragments ───────────────────────────────────────────────────────────

TEST_F(SequencerEngineOutputTest, TrackFragmentRoundTripsContentAndIdentity) {
    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();

    ASSERT_TRUE(addFragmentTestClip(*engine, trackIndex, sampleRate).success);
    auto& tracks = engine->tracks();
    ASSERT_LT(static_cast<size_t>(trackIndex), tracks.size());
    tracks[trackIndex]->trackGain(0.25);
    tracks[trackIndex]->muted(true);

    // No plugins on this track, so the chain completes synchronously; the
    // callback shape is still the contract.
    std::optional<uapmd::ProjectTrackFragment> captured;
    std::string captureError;
    timeline.captureTrackFragment(trackIndex, [&](auto fragment, std::string error) {
        captured = std::move(fragment);
        captureError = std::move(error);
    });
    ASSERT_TRUE(captured.has_value()) << captureError;
    const auto capturedReferenceId = captured->referenceId;
    EXPECT_DOUBLE_EQ(captured->volume, 0.25);
    EXPECT_TRUE(captured->muted);
    ASSERT_EQ(captured->clips.size(), 1u);
    EXPECT_EQ(captured->clips[0].umpEvents, kFragmentUmp);

    // Mint: a second, distinct track carrying the same content.
    int32_t clonedIndex = -1;
    std::string attachError;
    timeline.attachTrackFragment(*captured, {}, [&](int32_t index, std::string error) {
        clonedIndex = index;
        attachError = std::move(error);
    });
    ASSERT_GE(clonedIndex, 0) << attachError;
    EXPECT_NE(clonedIndex, trackIndex);

    auto clonedTracks = timeline.tracks();
    ASSERT_LT(static_cast<size_t>(clonedIndex), clonedTracks.size());
    EXPECT_NE(clonedTracks[clonedIndex]->referenceId(), capturedReferenceId);
    EXPECT_EQ(clonedTracks[clonedIndex]->clipManager().clipCount(), 1u);
    EXPECT_DOUBLE_EQ(engine->tracks()[clonedIndex]->trackGain(), 0.25);
    EXPECT_TRUE(engine->tracks()[clonedIndex]->muted());
}

TEST_F(SequencerEngineOutputTest, TrackFragmentAttachHonoursTheComponentMask) {
    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();
    ASSERT_TRUE(addFragmentTestClip(*engine, trackIndex, sampleRate).success);

    std::optional<uapmd::ProjectTrackFragment> captured;
    timeline.captureTrackFragment(trackIndex, [&](auto fragment, std::string) {
        captured = std::move(fragment);
    });
    ASSERT_TRUE(captured.has_value());
    ASSERT_EQ(captured->clips.size(), 1u);

    // "Duplicate without contents": the same track, set up the same way, empty.
    uapmd::ProjectTrackAttachOptions options;
    options.includeClips = false;
    int32_t emptyIndex = -1;
    timeline.attachTrackFragment(*captured, options, [&](int32_t index, std::string) {
        emptyIndex = index;
    });
    ASSERT_GE(emptyIndex, 0);

    auto tracks = timeline.tracks();
    ASSERT_LT(static_cast<size_t>(emptyIndex), tracks.size());
    EXPECT_EQ(tracks[emptyIndex]->clipManager().clipCount(), 0u);
    // The original is untouched by either capture or attach.
    EXPECT_EQ(tracks[trackIndex]->clipManager().clipCount(), 1u);
}

TEST_F(SequencerEngineOutputTest, TrackFragmentStaysDetachedDuringAsyncPluginRestoration) {
    ScopedTestEventLoop eventLoop;
    auto pluginHost = std::make_unique<TestPluginHostingAPI>(true, true);
    auto* pluginHostObserver = pluginHost.get();
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        48000,
        256,
        65536,
        std::move(pluginHost));
    ASSERT_NE(engine, nullptr);
    auto& timeline = engine->timeline();

    uapmd::ProjectTrackFragment fragment;
    fragment.referenceId = "track_async_restore";
    fragment.volume = 0.4;
    fragment.muted = true;
    uapmd::ProjectTrackPluginFragment plugin;
    plugin.nodeId = "plugin-node-persistent";
    plugin.pluginId = "test.plugin";
    plugin.format = "Test";
    plugin.displayName = "Test Plugin";
    plugin.groupIndex = 5;
    plugin.state = {1, 3, 5, 7};
    fragment.plugins.push_back(std::move(plugin));

    uapmd::ProjectTrackAttachOptions options;
    options.idPolicy = uapmd::ProjectObjectIdPolicy::Restore;
    std::optional<int32_t> attachedIndex;
    std::string attachError;
    timeline.attachTrackFragment(
        fragment,
        options,
        [&](int32_t trackIndex, std::string error) {
            attachedIndex = trackIndex;
            attachError = std::move(error);
        });

    ASSERT_TRUE(pluginHostObserver->creationPending());
    EXPECT_TRUE(engine->tracks().empty());
    EXPECT_TRUE(timeline.tracks().empty());
    EXPECT_FALSE(attachedIndex.has_value());

    pluginHostObserver->completeNextCreation();
    auto instanceIds = pluginHostObserver->instanceIds();
    ASSERT_EQ(instanceIds.size(), 1u);
    auto* restoredPlugin = pluginHostObserver->mutableInstance(instanceIds.front());
    ASSERT_NE(restoredPlugin, nullptr);
    ASSERT_TRUE(restoredPlugin->stateLoadPending());
    EXPECT_TRUE(engine->tracks().empty());
    EXPECT_TRUE(timeline.tracks().empty());
    EXPECT_EQ(engine->getPluginInstance(instanceIds.front()), nullptr);
    EXPECT_FALSE(attachedIndex.has_value());

    restoredPlugin->completeStateLoad();
    ASSERT_TRUE(attachedIndex.has_value()) << attachError;
    ASSERT_GE(*attachedIndex, 0) << attachError;
    ASSERT_EQ(engine->tracks().size(), 1u);
    ASSERT_EQ(timeline.tracks().size(), 1u);
    EXPECT_EQ(timeline.tracks().front()->referenceId(), fragment.referenceId);
    EXPECT_DOUBLE_EQ(engine->tracks().front()->trackGain(), 0.4);
    EXPECT_TRUE(engine->tracks().front()->muted());
    EXPECT_EQ(engine->getInstanceGroup(instanceIds.front()), 5u);
    EXPECT_EQ(engine->getPluginInstance(instanceIds.front()), restoredPlugin);
    EXPECT_EQ(restoredPlugin->saveStateSync(), fragment.plugins.front().state);
}

TEST_F(SequencerEngineOutputTest, FailedAsyncPluginStateRestoreNeverPublishesTrack) {
    ScopedTestEventLoop eventLoop;
    auto pluginHost = std::make_unique<TestPluginHostingAPI>(true, true);
    auto* pluginHostObserver = pluginHost.get();
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        48000,
        256,
        65536,
        std::move(pluginHost));
    ASSERT_NE(engine, nullptr);

    uapmd::ProjectTrackFragment fragment;
    fragment.referenceId = "track_failed_restore";
    uapmd::ProjectTrackPluginFragment plugin;
    plugin.pluginId = "test.plugin";
    plugin.format = "Test";
    plugin.state = {2, 4, 6};
    fragment.plugins.push_back(std::move(plugin));

    std::optional<int32_t> attachedIndex;
    std::string attachError;
    engine->timeline().attachTrackFragment(
        fragment,
        {},
        [&](int32_t trackIndex, std::string error) {
            attachedIndex = trackIndex;
            attachError = std::move(error);
        });
    ASSERT_TRUE(pluginHostObserver->creationPending());
    pluginHostObserver->completeNextCreation();
    const auto instanceIds = pluginHostObserver->instanceIds();
    ASSERT_EQ(instanceIds.size(), 1u);
    auto* restoredPlugin = pluginHostObserver->mutableInstance(instanceIds.front());
    ASSERT_NE(restoredPlugin, nullptr);
    ASSERT_TRUE(restoredPlugin->stateLoadPending());

    restoredPlugin->completeStateLoad("state rejected");
    ASSERT_TRUE(attachedIndex.has_value());
    EXPECT_EQ(*attachedIndex, -1);
    EXPECT_NE(attachError.find("state rejected"), std::string::npos);
    EXPECT_TRUE(engine->tracks().empty());
    EXPECT_TRUE(engine->timeline().tracks().empty());
    EXPECT_TRUE(pluginHostObserver->instanceIds().empty());
}

TEST_F(SequencerEngineOutputTest, UnavailablePluginNeverPublishesTrackFragment) {
    ScopedTestEventLoop eventLoop;
    auto pluginHost = std::make_unique<TestPluginHostingAPI>(true, true);
    auto* pluginHostObserver = pluginHost.get();
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        48000,
        256,
        65536,
        std::move(pluginHost));
    ASSERT_NE(engine, nullptr);

    uapmd::ProjectTrackFragment fragment;
    fragment.referenceId = "track_missing_plugin";
    uapmd::ProjectTrackPluginFragment plugin;
    plugin.pluginId = "missing.plugin";
    plugin.format = "Test";
    fragment.plugins.push_back(std::move(plugin));

    std::optional<int32_t> attachedIndex;
    std::string attachError;
    engine->timeline().attachTrackFragment(
        fragment,
        {},
        [&](int32_t trackIndex, std::string error) {
            attachedIndex = trackIndex;
            attachError = std::move(error);
        });
    ASSERT_TRUE(pluginHostObserver->creationPending());

    pluginHostObserver->completeNextCreation("plugin unavailable");
    ASSERT_TRUE(attachedIndex.has_value());
    EXPECT_EQ(*attachedIndex, -1);
    EXPECT_NE(attachError.find("plugin unavailable"), std::string::npos);
    EXPECT_TRUE(engine->tracks().empty());
    EXPECT_TRUE(engine->timeline().tracks().empty());
    EXPECT_TRUE(pluginHostObserver->instanceIds().empty());
}

TEST_F(SequencerEngineOutputTest, PreparedPluginTrackAdditionIsOneUndoStep) {
    ScopedTestEventLoop eventLoop;
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        48000,
        256,
        65536,
        std::make_unique<TestPluginHostingAPI>());
    ASSERT_NE(engine, nullptr);

    auto prepared = engine->prepareTrack();
    ASSERT_NE(prepared, nullptr);
    std::string format = "Test";
    std::string pluginId = "test.plugin";
    std::optional<int32_t> instanceId;
    std::string pluginError;
    engine->addPluginToPreparedTrack(
        *prepared,
        format,
        pluginId,
        [&](int32_t restoredInstanceId, std::string error) {
            instanceId = restoredInstanceId;
            pluginError = std::move(error);
        });
    ASSERT_TRUE(instanceId.has_value()) << pluginError;

    const auto trackIndex = engine->publishPreparedTrack(std::move(prepared));
    ASSERT_GE(trackIndex, 0);
    ASSERT_EQ(engine->tracks().size(), 1u);
    ASSERT_EQ(engine->tracks().front()->orderedInstanceIds().size(), 1u);

    std::optional<int32_t> recordedIndex;
    std::string recordError;
    auto& timeline = engine->timeline();
    timeline.recordTrackAddition(
        trackIndex,
        uapmd::ProjectMutationOrigin::User,
        [&](int32_t completedTrackIndex, std::string error) {
            recordedIndex = completedTrackIndex;
            recordError = std::move(error);
        });
    ASSERT_TRUE(recordedIndex.has_value()) << recordError;
    ASSERT_EQ(*recordedIndex, trackIndex) << recordError;

    auto result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_TRUE(engine->tracks().empty());
    EXPECT_FALSE(timeline.commands().history().state().canUndo);

    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    ASSERT_EQ(engine->tracks().size(), 1u);
    EXPECT_EQ(engine->tracks().front()->orderedInstanceIds().size(), 1u);
}

TEST_F(SequencerEngineOutputTest, TrackFragmentCaptureIsRefusedInsideATransaction) {
    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();

    {
        uapmd::ScopedDocumentTransaction transaction(timeline);
        bool called = false;
        std::string error;
        timeline.captureTrackFragment(trackIndex, [&](auto fragment, std::string err) {
            called = true;
            EXPECT_FALSE(fragment.has_value());
            error = std::move(err);
        });
        EXPECT_TRUE(called);
        EXPECT_FALSE(error.empty());
    }

    bool succeeded = false;
    timeline.captureTrackFragment(trackIndex, [&](auto fragment, std::string) {
        succeeded = fragment.has_value();
    });
    EXPECT_TRUE(succeeded);
}

// ── Frozen render revocation ──────────────────────────────────────────────────

TEST_F(SequencerEngineOutputTest, SoloAndMuteAuditionFrozenAudioWithoutRerendering) {
    constexpr int32_t sampleRate = 48000;
    constexpr uint32_t bufferSize = 256;
    ScopedTestEventLoop eventLoop;
    auto engine = uapmd::SequencerEngine::createWithPluginHost(
        sampleRate, bufferSize, 65536, std::make_unique<TestPluginHostingAPI>());
    ASSERT_NE(engine, nullptr);
    engine->setEngineActive(true);
    ASSERT_EQ(engine->addEmptyTrack(), 0);
    ASSERT_EQ(engine->addEmptyTrack(), 1);
    auto& timeline = engine->timeline();
    ASSERT_TRUE(timeline.addAudioClipToTrack(
        0, uapmd::TimelinePosition::fromSamples(0, sampleRate),
        std::make_unique<SineAudioFileReader>(
            sampleRate / 10, 2, sampleRate, 440.0, 0.25f),
        "synthetic://frozen-audition").success);
    auto& manager = engine->frozenTrackManager();
    using RuntimeState = uapmd::FrozenTrackManager::RuntimeState;
    ASSERT_TRUE(timeline.commands().setTrackFreezePolicyEnabled(0, true));
    for (int attempt = 0;
         attempt < 200 && manager.runtimeStateForTrack(0) != RuntimeState::Frozen;
         ++attempt) {
        remidy::EventLoop::processQueuedTasks();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(manager.runtimeStateForTrack(0), RuntimeState::Frozen);
    const auto generation = manager.invalidationGenerationForTrack(0);
    remidy::AudioProcessContext process(engine->data().masterContext(), 65536);
    process.configureMainBus(2, 2, bufferSize);
    process.frameCount(bufferSize);
    auto outputPeak = [&] {
        EXPECT_EQ(engine->processAudio(process), 0);
        float peak = 0.0f;
        for (uint32_t frame = 0; frame < bufferSize; ++frame)
            peak = std::max(peak, std::abs(process.getFloatOutBuffer(0, 0)[frame]));
        EXPECT_EQ(manager.runtimeStateForTrack(0), RuntimeState::Frozen);
        EXPECT_EQ(manager.invalidationGenerationForTrack(0), generation);
        return peak;
    };
    engine->startPlayback();
    ASSERT_TRUE(timeline.commands().setTrackSolo(0, true));
    EXPECT_GT(outputPeak(), 0.2f);
    ASSERT_TRUE(timeline.commands().setTrackMuted(0, true));
    EXPECT_FLOAT_EQ(outputPeak(), 0.0f);
    auto result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_GT(outputPeak(), 0.2f);
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_FLOAT_EQ(outputPeak(), 0.0f);

    ASSERT_TRUE(timeline.commands().setTrackMuted(0, false));
    ASSERT_TRUE(timeline.commands().setTrackSolo(0, false));
    ASSERT_TRUE(timeline.commands().setTrackSolo(1, true));
    EXPECT_FLOAT_EQ(outputPeak(), 0.0f);
    result = moveHistory(timeline, false);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_GT(outputPeak(), 0.2f);
    result = moveHistory(timeline, true);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->succeeded()) << result->error;
    EXPECT_FLOAT_EQ(outputPeak(), 0.0f);
}

TEST_F(SequencerEngineOutputTest, ClipMutationsRevokeTheTracksFrozenRender) {
    // A frozen render records what a track produced at one moment, so any clip
    // change makes it wrong. Revocation is driven by document events rather
    // than by each call site remembering to ask for it.
    constexpr int32_t sampleRate = 48000;
    auto engine = uapmd::SequencerEngine::create(sampleRate, 256, 65536);
    ASSERT_NE(engine, nullptr);
    const auto trackIndex = engine->addEmptyTrack();
    ASSERT_GE(trackIndex, 0);
    auto& timeline = engine->timeline();
    auto& frozen = engine->frozenTrackManager();

    const auto generationBeforeAdd = frozen.invalidationGenerationForTrack(trackIndex);

    const auto added = addFragmentTestClip(*engine, trackIndex, sampleRate);
    ASSERT_TRUE(added.success) << added.error;
    const auto generationAfterAdd = frozen.invalidationGenerationForTrack(trackIndex);
    EXPECT_GT(generationAfterAdd, generationBeforeAdd);

    ASSERT_TRUE(timeline.commands().setClipName(trackIndex, added.clipId, "Renamed"));
    const auto generationAfterChange = frozen.invalidationGenerationForTrack(trackIndex);
    EXPECT_GT(generationAfterChange, generationAfterAdd);

    ASSERT_TRUE(timeline.removeClipFromTrack(trackIndex, added.clipId));
    EXPECT_GT(frozen.invalidationGenerationForTrack(trackIndex), generationAfterChange);

    const auto generationBeforeGraphChange =
        frozen.invalidationGenerationForTrack(trackIndex);
    ASSERT_TRUE(timeline.commands().replaceTrackGraphType(
        trackIndex,
        "urn:uapmd-graph:common/graph/dag/v1",
        engine->umpBufferSizeInBytes()));
    EXPECT_GT(
        frozen.invalidationGenerationForTrack(trackIndex),
        generationBeforeGraphChange);
}

TEST_F(SequencerEngineOutputTest, PluginRemovalNotifiesListenersWithoutHoldingInstanceMapLock) {
    auto engine = uapmd::SequencerEngine::create(48000, 256, 65536);
    ASSERT_NE(engine, nullptr);

    class InspectingLifecycleListener final : public uapmd::PluginInstanceLifecycleListener {
    public:
        explicit InspectingLifecycleListener(uapmd::SequencerEngine& engine)
            : engine_(engine) {
        }

        void pluginInstanceWillBeDestroyed(int32_t instanceId) override {
            observedInstance_ = engine_.getPluginInstance(instanceId);
        }

        uapmd_plugin_hosting::AudioPluginInstanceAPI* observedInstance_{nullptr};

    private:
        uapmd::SequencerEngine& engine_;
    } listener(*engine);

    engine->addPluginInstanceLifecycleListener(listener);
    // An unknown ID still exercises the lifecycle notification path, without
    // requiring a platform plug-in to be installed. The listener deliberately
    // calls back into getPluginInstance(); removePluginInstance() must not hold
    // instance_map_mutex_ while sending that notification.
    EXPECT_FALSE(engine->removePluginInstance(123456));
    engine->removePluginInstanceLifecycleListener(listener);
    EXPECT_EQ(listener.observedInstance_, nullptr);
}

} // namespace

namespace {
    // 480 ticks per quarter at 120 BPM and 48 kHz: one tick is 50 samples.
    std::unique_ptr<uapmd::MidiClipSourceNode> createNotesNode(const std::vector<uint64_t>& ticks) {
        std::vector<uapmd_ump_t> events;
        std::vector<uint64_t> timestamps;
        for (size_t i = 0; i < ticks.size(); i++) {
            const auto note = static_cast<uint32_t>(60 + i);
            for (const auto word : {0x40900000u | (note << 8), 0x80000000u}) {
                events.push_back(word);
                timestamps.push_back(ticks[i]);
            }
        }
        auto node = std::make_unique<uapmd::MidiClipSourceNode>(
            0, std::move(events), std::move(timestamps), 480, 120.0, 48000.0,
            std::vector<uapmd::MidiTempoChange>{}, std::vector<uapmd::MidiTimeSignatureChange>{});
        node->setPlaying(true);
        return node;
    }

    class TimestampRecorder : public remidy::TypedUmpInputDispatcher {
    public:
        std::vector<std::pair<uint8_t, uint64_t>> notes;
    protected:
        void onNoteOn(remidy::uint4_t, remidy::uint4_t, remidy::uint7_t note, uint8_t, uint16_t, uint16_t) override {
            notes.emplace_back(note, timestamp());
        }
    };

    std::vector<std::pair<uint8_t, uint64_t>> dispatchedNotes(const std::vector<uapmd::MidiClipSourceNode*>& nodes, int32_t frames) {
        remidy::MasterContext master;
        master.sampleRate(48000);
        remidy::AudioProcessContext context(master, 4096);
        for (auto* node : nodes)
            node->processEvents(context.eventIn(), frames, 48000, 120.0, 0);
        TimestampRecorder recorder;
        recorder.process(context);
        return recorder.notes;
    }

    void expectNear(const std::vector<std::pair<uint8_t, uint64_t>>& actual,
                    const std::vector<std::pair<uint8_t, uint64_t>>& expected) {
        ASSERT_EQ(actual.size(), expected.size());
        for (size_t i = 0; i < expected.size(); i++) {
            EXPECT_EQ(actual[i].first, expected[i].first) << "event " << i;
            // A JR Timestamp tick is about 1.5 samples at 48 kHz.
            EXPECT_NEAR(static_cast<double>(actual[i].second), static_cast<double>(expected[i].second), 2.0) << "event " << i;
        }
    }
}

TEST(MidiClipTimestampTest, EventsInOneBlockKeepTheirPositions) {
    auto node = createNotesNode({10, 20, 20, 150});
    expectNear(dispatchedNotes({node.get()}, 8192), {{60, 500}, {61, 1000}, {62, 1000}, {63, 7500}});
}

TEST(MidiClipTimestampTest, ClipsSharingASequenceAreMergedInTimeOrder) {
    auto first = createNotesNode({20, 100});
    auto second = createNotesNode({10, 60, 120});
    expectNear(dispatchedNotes({first.get(), second.get()}, 8192),
               {{60, 500}, {60, 1000}, {61, 3000}, {61, 5000}, {62, 6000}});
}

namespace {
    class NoteRecorder : public remidy::TypedUmpInputDispatcher {
    public:
        std::vector<std::tuple<bool, uint8_t, uint64_t>> notes;
    protected:
        void onNoteOn(remidy::uint4_t, remidy::uint4_t, remidy::uint7_t note, uint8_t, uint16_t, uint16_t) override {
            notes.emplace_back(true, note, timestamp());
        }
        void onNoteOff(remidy::uint4_t, remidy::uint4_t, remidy::uint7_t note, uint8_t, uint16_t, uint16_t) override {
            notes.emplace_back(false, note, timestamp());
        }
    };

    // One held note: on at tick 0, off at tick 960 (48000 samples, far past every window below).
    std::unique_ptr<uapmd::MidiClipSourceNode> createHeldNoteNode(int32_t instanceId) {
        auto node = std::make_unique<uapmd::MidiClipSourceNode>(
            instanceId, std::vector<uapmd_ump_t>{0x40903C00u, 0x80000000u, 0x40803C00u, 0u},
            std::vector<uint64_t>{0, 0, 960, 960}, 480, 120.0, 48000.0,
            std::vector<uapmd::MidiTempoChange>{}, std::vector<uapmd::MidiTimeSignatureChange>{});
        return node;
    }

    std::vector<std::tuple<bool, uint8_t, uint64_t>> renderHeldNote(int64_t clipDurationSamples, bool sendNoteOffsAtEnd) {
        uapmd::TimelineTrack track("track", 2, 48000.0, 256);
        auto node = createHeldNoteNode(7);
        uapmd::ClipData clip;
        clip.clipType = uapmd::ClipType::Midi;
        clip.position.samples = 0;
        clip.durationSamples = clipDurationSamples;
        clip.sourceNodeInstanceId = 7;
        clip.setTimeReference(uapmd::TimeReference::fromContainerStart({}, 0.0), 48000);
        EXPECT_GE(track.addClip(clip, std::move(node)), 0);

        remidy::MasterContext master;
        master.sampleRate(48000);
        remidy::AudioProcessContext context(master, 4096);
        context.configureMainBus(2, 2, 256);
        context.frameCount(256);
        uapmd::TimelineState state;
        state.isPlaying = true;
        track.processAudioForRenderSegment(context, state, 0, 0, 256, sendNoteOffsAtEnd);
        NoteRecorder recorder;
        recorder.process(context);
        return recorder.notes;
    }
}

TEST(MidiClipActiveNotesTest, ASegmentLeftForTheLoopStartEndsItsNotes) {
    const auto notes = renderHeldNote(48000 * 10, true);
    ASSERT_EQ(notes.size(), 2u);
    EXPECT_TRUE(std::get<0>(notes[0]));
    EXPECT_FALSE(std::get<0>(notes[1]));
    EXPECT_EQ(std::get<1>(notes[1]), 60);
    EXPECT_NEAR(static_cast<double>(std::get<2>(notes[1])), 255.0, 2.0);
}

TEST(MidiClipActiveNotesTest, AClipEndingInsideTheBlockEndsItsNotes) {
    const auto notes = renderHeldNote(200, false);
    ASSERT_EQ(notes.size(), 2u);
    EXPECT_FALSE(std::get<0>(notes[1]));
    EXPECT_NEAR(static_cast<double>(std::get<2>(notes[1])), 199.0, 2.0);
}

TEST(MidiClipActiveNotesTest, AContinuingClipKeepsItsNotes) {
    const auto notes = renderHeldNote(48000 * 10, false);
    ASSERT_EQ(notes.size(), 1u);
    EXPECT_TRUE(std::get<0>(notes[0]));
}

TEST(MidiClipActiveNotesTest, NoteOffsAreSentOnceAndAJumpClearsActiveNotes) {
    auto node = createHeldNoteNode(1);
    node->setPlaying(true);
    node->seek(0);
    remidy::MasterContext master;
    master.sampleRate(48000);
    remidy::AudioProcessContext first(master, 4096);
    node->processEvents(first.eventIn(), 256, 48000, 120.0, 0);
    node->sendNoteOffsForActiveNotes(first.eventIn(), 100, 48000);
    node->sendNoteOffsForActiveNotes(first.eventIn(), 120, 48000);
    NoteRecorder once;
    once.process(first);
    EXPECT_EQ(once.notes.size(), 2u);

    remidy::AudioProcessContext second(master, 4096);
    node->seek(0);
    node->processEvents(second.eventIn(), 256, 48000, 120.0, 0);
    node->seek(24000);
    node->sendNoteOffsForActiveNotes(second.eventIn(), 10, 48000);
    NoteRecorder jumped;
    jumped.process(second);
    ASSERT_EQ(jumped.notes.size(), 1u);
    EXPECT_TRUE(std::get<0>(jumped.notes[0]));
}

TEST_F(SequencerEngineOutputTest, PlaybackWrapsAtTheLoopEndSampleAccurately) {
    constexpr int32_t bufferSize = 256;
    auto engine = uapmd::SequencerEngine::create(48000, bufferSize, 65536);
    ASSERT_NE(engine, nullptr);
    engine->setEngineActive(true);
    ASSERT_GE(engine->addEmptyTrack(), 0);
    // Neither edge on a block boundary, so the wrap happens inside a block.
    engine->timeline().loopRegion({true, 1000, 3000});
    EXPECT_TRUE(engine->timeline().loopRegion().enabled);
    engine->startPlayback();

    remidy::AudioProcessContext process(engine->data().masterContext(), 65536);
    process.configureMainBus(2, 2, bufferSize);
    process.frameCount(bufferSize);
    int64_t transport = engine->playbackPosition();
    for (int block = 0; block < 40; ++block) {
        ASSERT_EQ(engine->processAudio(process), 0);
        transport += bufferSize;
        const int64_t expected = transport < 3000 ? transport : 1000 + (transport - 1000) % 2000;
        ASSERT_EQ(engine->playbackPosition(), expected) << "block " << block;
    }
    engine->timeline().loopRegion({false, 1000, 3000});
    const auto before = engine->playbackPosition();
    ASSERT_EQ(engine->processAudio(process), 0);
    EXPECT_EQ(engine->playbackPosition(), before + bufferSize);
    engine->stopPlayback();
}
