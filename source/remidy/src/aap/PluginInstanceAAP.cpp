#include <algorithm>
#include <cstring>
#include <type_traits>
#include <aap/ext/midi.h>

#include "PluginFormatAAP.hpp"

void remidy::PluginInstanceAAP::Extensibility::refresh() {
    plugin_package_name_.clear();
    plugin_local_name_.clear();
    auto* aap = owner_.aapInstance();
    if (!aap)
        return;
    auto* info = aap->getPluginInformation();
    if (!info)
        return;
    if (std::string package_name = info->getPluginPackageName(); !package_name.empty())
        plugin_package_name_ = package_name;
    if (std::string local_name = info->getPluginLocalName(); !local_name.empty())
        plugin_local_name_ = local_name;
}

int32_t remidy::PluginInstanceAAP::Extensibility::instanceId() const {
    auto* aap = owner_.aapInstance();
    return aap ? aap->getInstanceId() : -1;
}

void remidy::PluginInstanceAAP::installTailSupport() {
    static_assert(std::is_standard_layout_v<TailHostExtension>);
    tail_host_extension_ = {{nullptr, staticNotifyTailLengthChanged}, this};
    auto* remote = dynamic_cast<aap::RemotePluginInstance*>(instance);
    if (!remote || !remote->getPluginInformation()->hasExtension(AAP_TAIL_EXTENSION_URI))
        return;
    remote->getHostExtension = [this](aap::RemotePluginInstance*, uint8_t, const char* uri) -> void* {
        return uri && !strcmp(uri, AAP_TAIL_EXTENSION_URI) ? &tail_host_extension_.ext : nullptr;
    };
}

void remidy::PluginInstanceAAP::uninstallTailSupport() {
    tail_state_->owner.store(nullptr, std::memory_order_release);
    if (auto* remote = dynamic_cast<aap::RemotePluginInstance*>(instance))
        remote->getHostExtension = nullptr;
}

void remidy::PluginInstanceAAP::installLatencySupport() {
    static_assert(std::is_standard_layout_v<LatencyHostExtension>);
    latency_host_extension_ = {{nullptr, staticNotifyLatencyChanged}, this};
    auto* remote = dynamic_cast<aap::RemotePluginInstance*>(instance);
    if (!remote || !remote->getPluginInformation()->hasExtension(AAP_LATENCY_EXTENSION_URI))
        return;
    // The tail host extension, installed before, stays reachable through the previous hook.
    remote->getHostExtension = [this, previous = remote->getHostExtension](aap::RemotePluginInstance* r, uint8_t urid, const char* uri) -> void* {
        if (uri && !strcmp(uri, AAP_LATENCY_EXTENSION_URI))
            return &latency_host_extension_.ext;
        return previous ? previous(r, urid, uri) : nullptr;
    };
}

void remidy::PluginInstanceAAP::uninstallLatencySupport() {
    latency_state_->owner.store(nullptr, std::memory_order_release);
    if (auto* remote = dynamic_cast<aap::RemotePluginInstance*>(instance))
        remote->getHostExtension = nullptr;
}

void remidy::PluginInstanceAAP::refreshTailLength() {
    auto* remote = dynamic_cast<aap::RemotePluginInstance*>(instance);
    if (!remote || !remote->getPluginInformation()->hasExtension(AAP_TAIL_EXTENSION_URI))
        return;
    auto* aapxs = remote->getAAPXSDispatcher().getPluginAAPXSByUri(AAP_TAIL_EXTENSION_URI);
    // Not dynamic_cast: this header-only type has its own RTTI in each library, and the client
    // comes from libandroidaudioplugin. The standard registry creates this type for the URI.
    auto* tail = aapxs ? static_cast<aap::xs::TailClientAAPXS*>(static_cast<aap::xs::TypedAAPXS*>(aapxs->typed_client)) : nullptr;
    if (!tail)
        return;
    // Async on purpose: while ACTIVE the request travels on the audio cycle, so blocking here could stall.
    tail->getTailLengthAsync([weak = std::weak_ptr<TailState>(tail_state_)](aap::Result<double> result) {
        auto state = weak.lock();
        if (!state || !result.isOk())
            return;
        if (state->seconds.exchange(result.value, std::memory_order_acq_rel) == result.value)
            return;
        EventLoop::enqueueTaskOnMainThread([weak] {
            auto state = weak.lock();
            if (auto* owner = state ? state->owner.load(std::memory_order_acquire) : nullptr)
                owner->notifyTimingInfoChanged({.tail_changed = true});
        });
    });
}

void remidy::PluginInstanceAAP::staticNotifyTailLengthChanged(aap_tail_host_extension_t* ext, AndroidAudioPluginHost*) {
    // It arrives on an AAPXS worker thread; query the new length from the main thread.
    auto* owner = reinterpret_cast<TailHostExtension*>(ext)->owner;
    EventLoop::enqueueTaskOnMainThread([weak = std::weak_ptr<TailState>(owner->tail_state_)] {
        auto state = weak.lock();
        if (auto* owner = state ? state->owner.load(std::memory_order_acquire) : nullptr)
            owner->refreshTailLength();
    });
}

void remidy::PluginInstanceAAP::refreshLatency() {
    auto* remote = dynamic_cast<aap::RemotePluginInstance*>(instance);
    if (!remote || !remote->getPluginInformation()->hasExtension(AAP_LATENCY_EXTENSION_URI))
        return;
    auto* aapxs = remote->getAAPXSDispatcher().getPluginAAPXSByUri(AAP_LATENCY_EXTENSION_URI);
    // See refreshTailLength() for why it is not dynamic_cast.
    auto* latency = aapxs ? static_cast<aap::xs::LatencyClientAAPXS*>(static_cast<aap::xs::TypedAAPXS*>(aapxs->typed_client)) : nullptr;
    if (!latency)
        return;
    // The query goes through Binder and the plugin computes it, so this thread does not wait for it.
    latency->getLatencyAsync([weak = std::weak_ptr<LatencyState>(latency_state_)](aap::Result<int32_t> result) {
        auto state = weak.lock();
        if (!state || !result.isOk())
            return;
        auto samples = (uint32_t) std::max(result.value, 0);
        if (state->samples.exchange(samples, std::memory_order_acq_rel) == samples)
            return;
        EventLoop::enqueueTaskOnMainThread([weak] {
            auto state = weak.lock();
            if (auto* owner = state ? state->owner.load(std::memory_order_acquire) : nullptr)
                owner->notifyTimingInfoChanged({.latency_changed = true});
        });
    });
}

void remidy::PluginInstanceAAP::staticNotifyLatencyChanged(aap_latency_host_extension_t* ext, AndroidAudioPluginHost*) {
    // It arrives on a Binder thread; query the new latency from the main thread.
    auto* owner = reinterpret_cast<LatencyHostExtension*>(ext)->owner;
    EventLoop::enqueueTaskOnMainThread([weak = std::weak_ptr<LatencyState>(owner->latency_state_)] {
        auto state = weak.lock();
        if (auto* owner = state ? state->owner.load(std::memory_order_acquire) : nullptr)
            owner->refreshLatency();
    });
}

remidy::PluginInstanceAAP::PluginInstanceAAP(
        PluginFormatAAPImpl* format, PluginCatalogEntry* entry, aap::PluginInstance* aapInstance
) : PluginInstance(entry), format(format), instance(aapInstance) {
    extensibility_ = std::make_unique<Extensibility>(*this);
    extensibility_->refresh();
    installTailSupport();
    installLatencySupport();
}

remidy::PluginInstanceAAP::~PluginInstanceAAP() {
    uninstallLatencySupport();
    uninstallTailSupport();
    if (!format || !instance)
        return;
    format->destroyInstance(instance);
    instance = nullptr;
}

remidy::StatusCode
remidy::PluginInstanceAAP::configure(remidy::PluginInstance::ConfigurationRequest &configuration) {
    auto* instance = aapInstance();
    if (!instance)
        return StatusCode::FAILED_TO_INSTANTIATE;

    if (instance->getInstanceState() == aap::PLUGIN_INSTANTIATION_STATE_ACTIVE)
        instance->deactivate();
    if (instance->getInstanceState() != aap::PLUGIN_INSTANTIATION_STATE_UNPREPARED &&
        instance->getInstanceState() != aap::PLUGIN_INSTANTIATION_STATE_INACTIVE)
        return StatusCode::FAILED_TO_CONFIGURE;

    if (auto* remote = dynamic_cast<aap::RemotePluginInstance*>(instance);
        remote && remote->isBusMode()) {
        // Pick up plugin layout changes only here, while processing is stopped.
        auto error = remote->refreshBusLayout();
        if (!error.empty() && instance->getInstanceState() == aap::PLUGIN_INSTANTIATION_STATE_ERROR)
            return StatusCode::FAILED_TO_CONFIGURE;
    }

    auto* audioBuses = static_cast<PluginBusesAAP*>(this->audioBuses());
    audioBuses->configure(configuration);
    if (instance->getInstanceState() == aap::PLUGIN_INSTANTIATION_STATE_UNPREPARED)
        instance->prepare((int) configuration.bufferSizeInSamples, (int32_t) configuration.sampleRate);

    if (instance->getInstanceState() != aap::PLUGIN_INSTANTIATION_STATE_INACTIVE ||
        instance->getAudioPluginBuffer() == nullptr)
        return StatusCode::FAILED_TO_INSTANTIATE;

    use_double = configuration.dataType == AudioContentType::Float64;

    refreshRealtimeRequirement();
    refreshTailLength();
    refreshLatency();

    return StatusCode::OK;
}

void remidy::PluginInstanceAAP::refreshRealtimeRequirement() {
    if (!instance->getPluginInformation()->hasExtension(AAP_OFFLINE_RENDERING_EXTENSION_URI))
        return;
    auto result = instance->getStandardExtensions().isRealtimeProcessingRequired();
    if (result.isOk())
        requires_realtime_ = result.value;
    else
        Logger::global()->logWarning("%s: failed to query the realtime processing requirement: %s",
                                     info()->displayName().c_str(), result.error.c_str());
}

bool remidy::PluginInstanceAAP::applyAudioProcessingMode() {
    if (!instance->getPluginInformation()->hasExtension(AAP_OFFLINE_RENDERING_EXTENSION_URI))
        return true;
    if (offline_requested_ && !offline_applied_)
        refreshRealtimeRequirement();
    const bool offline = offline_requested_ && !requires_realtime_;
    if (offline == offline_applied_)
        return true;
    if (instance->getInstanceState() == aap::PLUGIN_INSTANTIATION_STATE_ACTIVE)
        instance->deactivate();
    auto result = instance->getStandardExtensions().setOfflineMode(
        offline ? AAP_OFFLINE_RENDERING_MODE_OFFLINE : AAP_OFFLINE_RENDERING_MODE_REALTIME);
    if (!result.isOk() || result.value != AAP_OFFLINE_RENDERING_RESULT_OK) {
        Logger::global()->logWarning("%s: failed to set %s processing mode: %s", info()->displayName().c_str(),
                                     offline ? "offline" : "realtime", result.error.c_str());
        return false;
    }
    offline_applied_ = offline;
    return true;
}

void remidy::PluginInstanceAAP::setAudioProcessingMode(AudioProcessingMode mode) {
    offline_requested_ = mode == AudioProcessingMode::Offline;
}

remidy::StatusCode remidy::PluginInstanceAAP::startProcessing() {
    auto* instance = aapInstance();
    if (!instance)
        return StatusCode::FAILED_TO_START_PROCESSING;
    if (!applyAudioProcessingMode())
        return StatusCode::FAILED_TO_START_PROCESSING;
    instance->activate();
    if (instance->getInstanceState() != aap::PLUGIN_INSTANTIATION_STATE_ACTIVE)
        return StatusCode::FAILED_TO_START_PROCESSING;
    return StatusCode::OK;
}

remidy::StatusCode remidy::PluginInstanceAAP::stopProcessing() {
    auto* instance = aapInstance();
    if (!instance)
        return StatusCode::FAILED_TO_STOP_PROCESSING;
    if (instance->getInstanceState() == aap::PLUGIN_INSTANTIATION_STATE_ACTIVE)
        instance->deactivate();
    return StatusCode::OK;
}

remidy::StatusCode remidy::PluginInstanceAAP::process(remidy::AudioProcessContext &process) {
    auto instance = aapInstance();
    if (!instance)
        return StatusCode::FAILED_TO_PROCESS;
    auto buffer = instance->getAudioPluginBuffer();
    if (!buffer || !buses || process.frameCount() < 0 || process.frameCount() > buffer->num_frames(buffer))
        return StatusCode::FAILED_TO_PROCESS;

    const auto frames = process.frameCount();
    // Bus channels are resolved through the instance, not the optional aap_buffer_t bus accessors.
    auto channelBuffer = [&](const aap::BusInformation* bus, int32_t channel) -> float* {
        return bus ? static_cast<float*>(buffer->get_buffer(buffer, bus->getPortIndex(channel))) : nullptr;
    };
    const auto& inputBuses = buses->audioInputBuses();
    for (int32_t bus = 0, n = instance->getNumBuses(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_INPUT); bus < n; bus++) {
        auto aapBus = instance->getBus(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_INPUT, bus);
        const bool enabled = static_cast<size_t>(bus) < inputBuses.size() && inputBuses[bus]->enabled();
        const auto hostChannels = enabled ? process.inputChannelCount(bus) : 0;
        if (hostChannels > 0 && process.inputBusBufferCapacityInFrames(bus) < static_cast<size_t>(frames))
            return StatusCode::FAILED_TO_PROCESS;
        for (int32_t channel = 0, count = aapBus ? aapBus->getChannelCount() : 0; channel < count; channel++) {
            auto* dst = channelBuffer(aapBus, channel);
            if (!dst)
                continue;
            if (channel >= hostChannels)
                std::fill_n(dst, frames, 0.0f);
            else if (use_double)
                std::copy_n(process.getDoubleInBuffer(bus, channel), frames, dst);
            else
                std::copy_n(process.getFloatInBuffer(bus, channel), frames, dst);
        }
    }
    if (instance->getMainEventPortIndex(AAP_PORT_DIRECTION_INPUT) >= 0) {
        auto& eIn = process.eventIn();
        instance->addEventUmpInput(eIn.getMessages(), eIn.position());
    }

    instance->process(process.frameCount(), 0);

    const auto& outputBuses = buses->audioOutputBuses();
    for (int32_t bus = 0, n = process.audioOutBusCount(); bus < n; bus++) {
        if (process.outputChannelCount(bus) > 0 &&
            process.outputBusBufferCapacityInFrames(bus) < static_cast<size_t>(frames))
            return StatusCode::FAILED_TO_PROCESS;
        const bool enabled = static_cast<size_t>(bus) < outputBuses.size() && outputBuses[bus]->enabled();
        auto aapBus = instance->getBus(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_OUTPUT, bus);
        const auto count = enabled && aapBus ? aapBus->getChannelCount() : 0;
        for (int32_t channel = 0, hostChannels = process.outputChannelCount(bus); channel < hostChannels; channel++) {
            auto* src = channel < count ? channelBuffer(aapBus, channel) : nullptr;
            if (use_double) {
                auto* dst = process.getDoubleOutBuffer(bus, channel);
                if (src)
                    std::copy_n(src, frames, dst);
                else
                    std::fill_n(dst, frames, 0.0);
            } else {
                auto* dst = process.getFloatOutBuffer(bus, channel);
                if (src)
                    std::copy_n(src, frames, dst);
                else
                    std::fill_n(dst, frames, 0.0f);
            }
        }
    }
    if (auto eventOutPort = instance->getMainEventPortIndex(AAP_PORT_DIRECTION_OUTPUT); eventOutPort >= 0) {
        auto& eOut = process.eventOut();
        auto src = buffer->get_buffer(buffer, eventOutPort);
        auto size = buffer->get_buffer_size(buffer, eventOutPort);
        if (src && size > static_cast<int32_t>(sizeof(AAPMidiBufferHeader))) {
            auto* header = reinterpret_cast<AAPMidiBufferHeader*>(src);
            auto* payload = reinterpret_cast<uint8_t*>(header + 1);
            const auto availableBytes = std::min<size_t>(header->length, size - sizeof(AAPMidiBufferHeader));
            const auto payloadBytes = std::min<size_t>(availableBytes, eOut.maxMessagesInBytes());
            if (payloadBytes > 0) {
                std::memcpy(eOut.getMessages(), payload, payloadBytes);
                eOut.position(payloadBytes);
                if (params)
                    params->ingestPluginParameterUpdates(payload, availableBytes);
            } else {
                eOut.position(0);
            }
            header->length = 0;
        } else {
            eOut.position(0);
        }
    } else {
        process.eventOut().position(0);
    }

    return StatusCode::OK;
}
