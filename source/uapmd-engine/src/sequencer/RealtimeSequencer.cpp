
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <iostream>
#include <optional>
#include <thread>
#include <utility>
#include "uapmd-engine/uapmd-engine.hpp"

// Note: audio file decoding is abstracted behind uapmd::AudioFileReader interface now.


uapmd::RealtimeSequencer::RealtimeSequencer(
    size_t audioBufferSizeInFrames,
    size_t umpBufferSizeInBytes,
    int32_t sampleRate,
    DeviceIODispatcher* dispatcher
) : buffer_size_in_frames(audioBufferSizeInFrames),
    ump_buffer_size_in_bytes(umpBufferSizeInBytes), sample_rate(sampleRate),
    dispatcher(dispatcher),
    sequencer(SequencerEngine::create(sampleRate, std::max(buffer_size_in_frames, kAudioBlockCapacityInFrames), umpBufferSizeInBytes)) {
    // Configure default channels based on audio device
    auto* initialAudioDevice = dispatcher->audio();
    const auto inputChannels = initialAudioDevice ? std::max(initialAudioDevice->inputChannels(), 2u) : 2;
    const auto outputChannels = initialAudioDevice ? initialAudioDevice->outputChannels() : 2;
    sequencer->setDefaultChannels(inputChannels, outputChannels);

    auto manager = AudioIODeviceManager::instance();
    auto logger = remidy::Logger::global();
    AudioIODeviceManager::Configuration audioConfig{ .logger = logger };
    manager->initialize(audioConfig);
    auto_buffer_size_enabled_ = manager->platformProvidesAutoBufferSize();

    // FIXME: enable MIDI devices
    auto* audioDevice = manager->open(-1, -1, static_cast<uint32_t>(sample_rate), static_cast<uint32_t>(buffer_size_in_frames));
    if (audioDevice)
        audioDevice->useAutoBufferSize(auto_buffer_size_enabled_);
    dispatcher->configure(umpBufferSizeInBytes, audioDevice, nullptr, nullptr, static_cast<uint32_t>(buffer_size_in_frames));

    dispatcher_callback_id_ = dispatcher->addCallback([this](uapmd::AudioProcessContext& process) {
        // An offline render drives the engine from its own thread, and every block taken here would be missing from it.
        if (sequencer->offlineRendering()) {
            process.clearAudioOutputs();
            process.eventIn().position(0);
            process.eventOut().position(0);
            return static_cast<uapmd_status_t>(0);
        }
        // Delegate all master audio processing to SequencerEngine
        return sequencer->processAudio(process);
    });
}

uapmd::RealtimeSequencer::~RealtimeSequencer() {
    // Stop audio and wait for callbacks to complete before destroying sequencer
    stopAudio();

    // Give the audio system time to fully stop and drain any pending callbacks
    // This prevents race conditions where the audio callback might still be
    // accessing the SequencerEngine's AudioProcessContext during destruction
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (dispatcher_callback_id_ != 0) {
        dispatcher->removeCallback(dispatcher_callback_id_);
        dispatcher_callback_id_ = 0;
    }
}

std::string uapmd::RealtimeSequencer::getPluginFormat(int32_t instanceId) {
    auto* instance = sequencer->getPluginInstance(instanceId);
    return instance->formatName();
}

uapmd_status_t uapmd::RealtimeSequencer::startAudio() {
    if (dispatcher->isPlaying())
        return 0;
    if (auto* device = dispatcher->audio())
        if (!sequencer->audioWorkers().setThreadSetup(device->audioWorkerThreadSetup()))
            remidy::Logger::global()->logError("Audio worker platform setup failed; using Serial audio processing");
    return dispatcher->start();
}

uapmd_status_t uapmd::RealtimeSequencer::stopAudio() {
    const auto status = dispatcher->stop();
    if (status == 0)
        sequencer->audioWorkers().wait();
    return status;
}

uapmd_status_t uapmd::RealtimeSequencer::isAudioPlaying() {
    return dispatcher->isPlaying();
}

void uapmd::RealtimeSequencer::clearOutputBuffers() {
    for (auto* ctx : sequencer->data().tracks)
        if (ctx) ctx->clearAudioOutputs();
    dispatcher->clearOutputBuffers();
}

int32_t uapmd::RealtimeSequencer::sampleRate() { return sample_rate; }
bool uapmd::RealtimeSequencer::sampleRate(int32_t newSampleRate) {
    if (dispatcher->isPlaying())
        return false;
    sample_rate = newSampleRate;
    return true;
}

bool uapmd::RealtimeSequencer::reconfigureAudioDevice(int inputDeviceIndex, int outputDeviceIndex, uint32_t sampleRate, uint32_t bufferSize) {
    // Stop audio if it's currently playing
    bool wasPlaying = dispatcher->isPlaying();
    if (wasPlaying) {
        if (stopAudio() != 0) {
            remidy::Logger::global()->logError("Failed to stop audio during device reconfiguration");
            return false;
        }
    }

    // Get a new audio device from the manager with specific device indices
    auto manager = AudioIODeviceManager::instance();
    const bool supportsAuto = manager->platformProvidesAutoBufferSize();
    if (!supportsAuto)
        auto_buffer_size_enabled_ = false;
    const uint32_t requestedBuffer = bufferSize > 0
        ? bufferSize
        : static_cast<uint32_t>(buffer_size_in_frames);
    auto* newDevice = manager->open(inputDeviceIndex, outputDeviceIndex, sampleRate, requestedBuffer);
    if (!newDevice) {
        remidy::Logger::global()->logError("Failed to open audio device with indices: input={}, output={}, sampleRate={}", inputDeviceIndex, outputDeviceIndex, sampleRate);
        return false;
    }
    newDevice->useAutoBufferSize(auto_buffer_size_enabled_ && supportsAuto);

    // Always use the device's actual opened sample rate. On Android/Oboe the
    // hardware can reject the requested rate and open at a different one.
    sample_rate = static_cast<int32_t>(newDevice->sampleRate());
    sequencer->setSampleRate(sample_rate);

    // Update the buffer size if specified
    if (bufferSize > 0) {
        buffer_size_in_frames = bufferSize;
        // Reconfigure all track contexts with the new buffer size
        auto& tracks = sequencer->tracks();
        auto& data = sequencer->data();
        for (size_t i = 0; i < tracks.size() && i < data.tracks.size(); i++) {
            auto* trackCtx = data.tracks[i];
            if (trackCtx) {
                // Get channel counts from the track's current configuration
                uint32_t inputChannels = trackCtx->audioInBusCount() > 0 ? trackCtx->inputChannelCount(0) : 2;
                uint32_t outputChannels = trackCtx->audioOutBusCount() > 0 ? trackCtx->outputChannelCount(0) : 2;

                // Reconfigure the track context with new buffer size
                // Note: This will recreate the audio buffers with the new size
                trackCtx->configureMainBus(inputChannels, outputChannels, buffer_size_in_frames);
            }
        }
    }

    // Reconfigure the dispatcher with the new device
    if (dispatcher->configure(ump_buffer_size_in_bytes, newDevice, nullptr, nullptr, static_cast<uint32_t>(buffer_size_in_frames)) != 0) {
        remidy::Logger::global()->logError("Failed to reconfigure dispatcher with new audio device");
        return false;
    }

    // Update SequencerEngine with new channel counts
    auto audioDevice = dispatcher->audio();
    const auto inputChannels = audioDevice ? std::max(audioDevice->inputChannels(), 2u) : 2;
    const auto outputChannels = audioDevice ? audioDevice->outputChannels() : 2;
    sequencer->setDefaultChannels(inputChannels, outputChannels);

    // Restart audio if it was playing before
    if (wasPlaying) {
        if (startAudio() != 0) {
            remidy::Logger::global()->logError("Failed to restart audio after device reconfiguration");
            return false;
        }
    }

    return true;
}

void uapmd::RealtimeSequencer::setUseAutoBufferSize(bool enabled) {
    auto manager = AudioIODeviceManager::instance();
    const bool supportsAuto = manager->platformProvidesAutoBufferSize();
    auto_buffer_size_enabled_ = supportsAuto && enabled;
    if (auto* device = dispatcher->audio())
        device->useAutoBufferSize(auto_buffer_size_enabled_);
}
