#include "PluginFormatLV2.hpp"
#include <umppi/umppi.hpp>
#include <algorithm>
#include <chrono>
#include <vector>
#include <cstring>
#include <lv2/atom/util.h>

remidy::PluginInstanceLV2::PluginInstanceLV2(PluginCatalogEntry* entry, PluginFormatLV2Impl* formatImpl, const LilvPlugin* plugin) :
        PluginInstance(entry), formatImpl(formatImpl), plugin(plugin),
        implContext(formatImpl->worldContext, formatImpl->world, plugin),
        audio_buses(new AudioBuses(this)) {
    if (plugin) {
        auto* isLive = lilv_new_uri(implContext.world, LV2_CORE__isLive);
        requires_realtime_ = lilv_plugin_has_feature(plugin, isLive);
        lilv_node_free(isLive);
    }
    if (plugin && lilv_plugin_has_latency(plugin))
        latency_port_index_ = static_cast<int32_t>(lilv_plugin_get_latency_port_index(plugin));

    if (latency_port_index_ >= 0) {
        timing_monitor_thread_ = std::thread([this] {
            while (timing_monitor_running_.load(std::memory_order_acquire)) {
                if (timing_change_pending_.exchange(false, std::memory_order_acq_rel))
                    notifyTimingInfoChanged({.latency_changed = true, .tail_changed = false});
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
}

remidy::PluginInstanceLV2::~PluginInstanceLV2() {
    timing_monitor_running_.store(false, std::memory_order_release);
    if (timing_monitor_thread_.joinable())
        timing_monitor_thread_.join();

    processing_requested_.store(false, std::memory_order_seq_cst);
    if (instance) {
        bool expected = true;
        if (processing_active_.compare_exchange_strong(expected, false, std::memory_order_acq_rel))
            lilv_instance_deactivate(instance);
        lilv_instance_free(instance);
    }
    instance = nullptr;

    if (plugin) {
        for (auto p : lv2_ports)
            if (p.port_buffer)
                free(p.port_buffer);
    }

    delete audio_buses;

    delete _parameters;
    delete _states;
    delete _presets;
}

bool getNextAudioPortIndex(remidy_lv2::LV2ImplPluginContext& ctx, const LilvPlugin* plugin, const bool isInput, int32_t& result, int32_t& lv2PortIndex, uint32_t numPorts) {
    while(lv2PortIndex < numPorts) {
        auto port = lilv_plugin_get_port_by_index(plugin, lv2PortIndex);
        if (isInput ? ctx.IS_AUDIO_IN(plugin, port) : ctx.IS_AUDIO_OUT(plugin, port)) {
            result = lv2PortIndex++;
            return true;
        }
        lv2PortIndex++;
    }
    result = -1;
    return false;
}

remidy::StatusCode remidy::PluginInstanceLV2::configure(ConfigurationRequest& configuration) {
    if (instance)
        // we need to save state delete instance, recreate instance with the
        // new configuration, and restore the state.
        // FIXME: implement
        throw std::runtime_error("PluginInstanceLV2::configure() re-configuration is not implemented");

    audio_buses->configure(configuration);
    sample_rate = configuration.sampleRate;
    instance = instantiate_plugin(formatImpl->worldContext, &implContext, plugin,
                                  configuration.sampleRate);
    if (!instance)
        return StatusCode::FAILED_TO_INSTANTIATE;

    for (const auto p : lv2_ports)
        if (p.port_buffer)
            free(p.port_buffer);
    lv2_ports.clear();
    control_atom_port_index = -1;
    cached_latency_samples_.store(0, std::memory_order_release);

    // create port mappings between Remidy and LV2
    uint32_t numPorts = lilv_plugin_get_num_ports(plugin);
    int32_t portToScan = 0;
    auto audioIns = audio_buses->audioInputBuses();
    audio_in_port_mapping.clear();
    audio_in_fallback_buffers.clear();
    int32_t lv2AudioInIdx = 0;
    for (size_t i = 0, n = audioIns.size(); i < n; i++) {
        auto bus = audioIns[i];
        for (uint32_t ch = 0, nCh = bus->channelLayout().channels(); ch < nCh; ch++) {
            if (!getNextAudioPortIndex(implContext, plugin, true, lv2AudioInIdx, portToScan, numPorts)) {
                formatImpl->getLogger()->logWarning("LV2 plugin %s has fewer input ports than expected", info()->displayName().c_str());
                continue;
            }
            audio_in_port_mapping.emplace_back(RemidyToLV2PortMapping{.bus = i, .channel = ch, .lv2Port = lv2AudioInIdx});
        }
    }
    portToScan = 0;
    const auto audioOuts = audio_buses->audioOutputBuses();
    audio_out_port_mapping.clear();
    audio_out_fallback_buffers.clear();
    int32_t lv2AudioOutIdx = 0;
    for (size_t i = 0, n = audioOuts.size(); i < n; i++) {
        const auto bus = audioOuts[i];
        for (uint32_t ch = 0, nCh = bus->channelLayout().channels(); ch < nCh; ch++) {
            if (!getNextAudioPortIndex(implContext, plugin, false, lv2AudioOutIdx, portToScan, numPorts)) {
                formatImpl->getLogger()->logWarning("LV2 plugin %s has fewer output ports than expected", info()->displayName().c_str());
                continue;
            }
            audio_out_port_mapping.emplace_back(RemidyToLV2PortMapping{.bus = i, .channel = ch, .lv2Port = lv2AudioOutIdx});
        }
    }

    int32_t nextAtomIn = 0, nextAtomOut = 0;
    for (int i = 0; i < numPorts; i++) {
        const auto port = lilv_plugin_get_port_by_index(plugin, i);

        auto lv2Port = LV2PortInfo{};
        lv2Port.atom_in_index = implContext.IS_ATOM_IN(plugin, port) ? nextAtomIn++ : -1;
        lv2Port.atom_out_index = implContext.IS_ATOM_OUT(plugin, port) ? nextAtomOut++ : -1;
        if (lv2Port.atom_in_index >= 0) {
            auto designationNode = lilv_port_get(plugin, port, implContext.statics->designation_uri_node);
            if (designationNode && implContext.statics->control_designation_uri_node &&
                lilv_node_equals(designationNode, implContext.statics->control_designation_uri_node))
                control_atom_port_index = i;
        }

        if (!implContext.IS_AUDIO_PORT(plugin, port)) {
            const LilvNode* minSizeNode = lilv_port_get(plugin, port, implContext.statics->resize_port_minimum_size_node);
            const int minSize = minSizeNode ? lilv_node_as_int(minSizeNode) : 0;
            // Atom ports need a large buffer to hold event sequences; fall back to 65536 when the
            // plugin does not advertise resize:minimumSize.  Control ports hold a single float.
            const size_t defaultSize = implContext.IS_ATOM_PORT(plugin, port) ? 65536 : sizeof(float);
            lv2Port.buffer_size = minSize ? static_cast<size_t>(minSize) : defaultSize;
            auto buffer = calloc(lv2Port.buffer_size, 1);
            lv2Port.port_buffer = buffer;
            lilv_instance_connect_port(instance, i, buffer);

            if (implContext.IS_ATOM_PORT(plugin, port)) {
                lv2_atom_forge_init(&lv2Port.forge, getLV2UridMapData());
                lv2_atom_forge_set_buffer(&lv2Port.forge, (uint8_t*) buffer, lv2Port.buffer_size);
            } else {
                // set default value for (most-likely) ControlPorts.
                auto defaultValue = lilv_port_get(plugin, port, implContext.statics->default_uri_node);
                if (defaultValue)
                    *((float*) lv2Port.port_buffer) = lilv_node_as_float(defaultValue);
            }
        }
        else
            lv2Port.buffer_size = configuration.bufferSizeInSamples * sizeof(float);

        lv2_ports.emplace_back(lv2Port);
    }

    auto* freeWheeling = lilv_new_uri(implContext.world, LV2_CORE__freeWheeling);
    const auto* freeWheelingPort = lilv_plugin_get_port_by_designation(
        plugin, implContext.statics->input_port_uri_node, freeWheeling);
    free_wheeling_port_index_ = freeWheelingPort && implContext.IS_CONTROL_PORT(plugin, freeWheelingPort)
        ? static_cast<int32_t>(lilv_port_get_index(plugin, freeWheelingPort))
        : -1;
    lilv_node_free(freeWheeling);
    updateFreeWheelingPort();
    updateLatencyFromPort(false);

    auto ensureFallbackSize = [&](std::vector<std::vector<float>>& buffers, size_t count) {
        buffers.resize(count);
        for (auto& buf : buffers)
            buf.assign(configuration.bufferSizeInSamples, 0.0f);
    };
    ensureFallbackSize(audio_in_fallback_buffers, audio_in_port_mapping.size());
    ensureFallbackSize(audio_out_fallback_buffers, audio_out_port_mapping.size());

    return StatusCode::OK;
}

void remidy::PluginInstanceLV2::updateLatencyFromPort(bool notifyChange) {
    if (latency_port_index_ < 0 || static_cast<size_t>(latency_port_index_) >= lv2_ports.size())
        return;

    auto* buffer = static_cast<float*>(lv2_ports[static_cast<size_t>(latency_port_index_)].port_buffer);
    if (!buffer)
        return;

    const auto latency = static_cast<uint32_t>(std::max(0.0f, *buffer));
    const auto previousLatency = cached_latency_samples_.exchange(latency, std::memory_order_acq_rel);
    if (notifyChange && latency != previousLatency)
        timing_change_pending_.store(true, std::memory_order_release);
}

void remidy::PluginInstanceLV2::setAudioProcessingMode(AudioProcessingMode mode) {
    processing_mode_ = requiresRealTimeProcessing() ? AudioProcessingMode::Realtime : mode;
}

void remidy::PluginInstanceLV2::updateFreeWheelingPort() {
    if (free_wheeling_port_index_ < 0)
        return;
    auto* buffer = static_cast<float*>(lv2_ports[static_cast<size_t>(free_wheeling_port_index_)].port_buffer);
    if (buffer)
        *buffer = processing_mode_ == AudioProcessingMode::Offline ? 1.0f : 0.0f;
}

remidy::StatusCode remidy::PluginInstanceLV2::startProcessing() {
    if (!instance)
        return StatusCode::ALREADY_INVALID_STATE;
    updateFreeWheelingPort();
    processing_requested_.store(true, std::memory_order_release);
    return StatusCode::OK;
}

remidy::StatusCode remidy::PluginInstanceLV2::stopProcessing() {
    if (!instance)
        return StatusCode::ALREADY_INVALID_STATE;
    processing_requested_.store(false, std::memory_order_seq_cst);
    // If no run() is in flight after the flag flip (e.g. the audio callback has been
    // stopped), deactivate synchronously so the plugin actually resets its DSP state
    // (LV2 activate()/deactivate() cycles reset history-dependent state per spec);
    // otherwise the next process() call performs the deactivation on the audio thread.
    // The CAS on processing_active_ guarantees only one path runs it.
    if (!in_audio_process.load(std::memory_order_seq_cst)) {
        bool expected = true;
        if (processing_active_.compare_exchange_strong(expected, false, std::memory_order_acq_rel))
            lilv_instance_deactivate(instance);
    }
    return StatusCode::OK;
}

remidy::StatusCode remidy::PluginInstanceLV2::process(AudioProcessContext &process) {
    if (!instance)
        return StatusCode::ALREADY_INVALID_STATE;

    // Mark this call in flight before reading processing_requested_ so that
    // stopProcessing() from a non-audio thread defers the deactivation to us
    // instead of racing with lilv_instance_run().
    in_audio_process.store(true, std::memory_order_seq_cst);

    auto shouldProcess = processing_requested_.load(std::memory_order_seq_cst);
    if (shouldProcess && !processing_active_.load(std::memory_order_acquire)) {
        lilv_instance_activate(instance);
        processing_active_.store(true, std::memory_order_release);
    } else if (!shouldProcess) {
        bool expected = true;
        if (processing_active_.compare_exchange_strong(expected, false, std::memory_order_acq_rel))
            lilv_instance_deactivate(instance);
    }

    if (!shouldProcess) {
        in_audio_process.store(false, std::memory_order_seq_cst);
        return StatusCode::OK;
    }

    // FIXME: is there 64-bit float audio support?

    for (size_t i = 0; i < audio_in_port_mapping.size(); ++i) {
        auto& m = audio_in_port_mapping[i];
        auto audioIn = process.getFloatInBuffer(m.bus, m.channel);
        if (!audioIn) {
            auto& fallback = audio_in_fallback_buffers[i];
            std::fill(fallback.begin(), fallback.begin() + process.frameCount(), 0.0f);
            audioIn = fallback.data();
        }
        lilv_instance_connect_port(instance, m.lv2Port, audioIn);
    }
    for (size_t i = 0; i < audio_out_port_mapping.size(); ++i) {
        auto& m = audio_out_port_mapping[i];
        auto audioOut = process.getFloatOutBuffer(m.bus, m.channel);
        if (!audioOut) {
            auto& fallback = audio_out_fallback_buffers[i];
            std::fill(fallback.begin(), fallback.begin() + process.frameCount(), 0.0f);
            audioOut = fallback.data();
        }
        lilv_instance_connect_port(instance, m.lv2Port, audioOut);
    }

    for (auto & port : lv2_ports) {
        if (port.atom_in_index >= 0 || port.atom_out_index >= 0) {
            lv2_atom_forge_init(&port.forge, getLV2UridMapData());
            lv2_atom_forge_set_buffer(&port.forge, (uint8_t*) port.port_buffer, port.buffer_size);

            if (port.atom_in_index >= 0) {
                // For input ports, clear to empty sequence
                auto* seq = (LV2_Atom_Sequence*) port.port_buffer;
                lv2_atom_sequence_clear(seq);
            } else if (port.atom_out_index >= 0) {
                // For output ports, initialize with buffer capacity in atom.size (in case it is overwritten by the plugin)
                auto* seq = (LV2_Atom_Sequence*) port.port_buffer;
                seq->atom.size = port.buffer_size;
                seq->atom.type = implContext.statics->urids.urid_atom_sequence_type;
                seq->body.unit = implContext.statics->urids.urid_time_frame;
            }
        }
    }

    ump_input_dispatcher.process(process);

    // The host owns this designated control even if a state load or parameter
    // event supplied another value.
    updateFreeWheelingPort();
    lilv_instance_run(instance, process.frameCount());

    updateLatencyFromPort(true);

    // Deliver any LV2 worker responses generated during this cycle
    remidy_lv2::jalv_worker_emit_responses(&implContext.worker, instance);
    if (implContext.safe_restore) {
        remidy_lv2::jalv_worker_emit_responses(&implContext.state_worker, instance);
    }

    // Process Atom outputs and convert to UMP
    auto& eventOut = process.eventOut();
    auto* umpBuffer = static_cast<uint32_t*>(eventOut.getMessages());
    size_t umpPosition = eventOut.position() / sizeof(uint32_t);
    size_t umpCapacity = eventOut.maxMessagesInBytes() / sizeof(uint32_t);

    for (auto& port : lv2_ports) {
        if (port.atom_out_index < 0)
            continue;

        auto* seq = (LV2_Atom_Sequence*)port.port_buffer;
        if (!seq)
            continue;

        // Iterate through events in the atom sequence
        LV2_ATOM_SEQUENCE_FOREACH(seq, ev) {
            if (umpPosition >= umpCapacity)
                break;

            const LV2_Atom* atom = &ev->body;

            if (atom->type == implContext.statics->urids.urid_atom_object) {
                const auto* object = reinterpret_cast<const LV2_Atom_Object*>(atom);
                if (object->body.otype == implContext.statics->urids.urid_patch_set) {
                    const LV2_Atom* propertyAtom = nullptr;
                    const LV2_Atom* valueAtom = nullptr;
                    lv2_atom_object_get(object,
                        implContext.statics->urids.urid_patch_property, &propertyAtom,
                        implContext.statics->urids.urid_patch_value, &valueAtom,
                        0);
                    if (!propertyAtom || !valueAtom || propertyAtom->type != implContext.statics->urids.urid_atom_urid_type)
                        continue;
                    auto propertyUrid = reinterpret_cast<const LV2_Atom_URID*>(propertyAtom)->body;
                    double plainValue = 0.0;
                    if (valueAtom->type == implContext.statics->urids.urid_atom_float_type)
                        plainValue = reinterpret_cast<const LV2_Atom_Float*>(valueAtom)->body;
                    else if (valueAtom->type == implContext.statics->urids.urid_atom_int_type)
                        plainValue = static_cast<double>(reinterpret_cast<const LV2_Atom_Int*>(valueAtom)->body);
                    else if (valueAtom->type == implContext.statics->urids.urid_atom_bool_type)
                        plainValue = reinterpret_cast<const LV2_Atom_Bool*>(valueAtom)->body ? 1.0 : 0.0;
                    else
                        continue;
                    auto* lv2Parameters = dynamic_cast<PluginInstanceLV2::ParameterSupport*>(parameters());
                    if (lv2Parameters) {
                        if (auto index = lv2Parameters->indexForProperty(propertyUrid); index.has_value()) {
                            lv2Parameters->notifyParameterValue(index.value(), plainValue);

                            // Notify UI of parameter change
                            auto* lv2UI = dynamic_cast<PluginInstanceLV2::UISupport*>(ui());
                            if (lv2UI)
                                lv2UI->notifyParameterChange(propertyUrid, plainValue);

                            const auto& params = lv2Parameters->parameters();
                            if (index.value() < params.size()) {
                                auto* param = params[index.value()];
                                double range = param->maxPlainValue() - param->minPlainValue();
                                double normalized = range != 0.0
                                    ? (plainValue - param->minPlainValue()) / range
                                    : 0.0;
                                normalized = std::clamp(normalized, 0.0, 1.0);
                                uint8_t bank = static_cast<uint8_t>((index.value() >> 7) & 0x7F);
                                uint8_t idx = static_cast<uint8_t>(index.value() & 0x7F);
                                uint32_t data = static_cast<uint32_t>(normalized * 4294967295.0);
                                uint64_t ump = umppi::UmpFactory::midi2NRPN(0, 0, bank, idx, data);
                                if (umpPosition + 1 < umpCapacity) {
                                    umpBuffer[umpPosition++] = static_cast<uint32_t>(ump >> 32);
                                    umpBuffer[umpPosition++] = static_cast<uint32_t>(ump & 0xFFFFFFFF);
                                }
                            }
                        }
                    }
                }
                continue;
            }

            // Check if this is a MIDI event
            if (atom->type == implContext.statics->urids.urid_midi_event_type) {
                // MIDI1 event - convert to MIDI2 UMP
                const uint8_t* midi = (const uint8_t*)(atom + 1);
                uint8_t status = midi[0] & 0xF0;
                uint8_t channel = midi[0] & 0x0F;
                uint8_t data1 = atom->size > 1 ? midi[1] : 0;
                uint8_t data2 = atom->size > 2 ? midi[2] : 0;

                switch (status) {
                    case 0x80: { // Note Off
                        uint64_t ump = umppi::UmpFactory::midi2NoteOff(
                            0, channel, data1, 0, static_cast<uint16_t>(data2) << 9, 0);
                        umpBuffer[umpPosition++] = (uint32_t)(ump >> 32);
                        umpBuffer[umpPosition++] = (uint32_t)(ump & 0xFFFFFFFF);
                        break;
                    }
                    case 0x90: { // Note On
                        uint64_t ump = umppi::UmpFactory::midi2NoteOn(
                            0, channel, data1, 0, static_cast<uint16_t>(data2) << 9, 0);
                        umpBuffer[umpPosition++] = (uint32_t)(ump >> 32);
                        umpBuffer[umpPosition++] = (uint32_t)(ump & 0xFFFFFFFF);
                        break;
                    }
                    case 0xA0: { // Poly Pressure
                        uint64_t ump = umppi::UmpFactory::midi2PAf(
                            0, channel, data1, static_cast<uint32_t>(data2) << 25);
                        umpBuffer[umpPosition++] = (uint32_t)(ump >> 32);
                        umpBuffer[umpPosition++] = (uint32_t)(ump & 0xFFFFFFFF);
                        break;
                    }
                    case 0xB0: { // Control Change
                        uint64_t ump = umppi::UmpFactory::midi2CC(
                            0, channel, data1, static_cast<uint32_t>(data2) << 25);
                        umpBuffer[umpPosition++] = (uint32_t)(ump >> 32);
                        umpBuffer[umpPosition++] = (uint32_t)(ump & 0xFFFFFFFF);
                        break;
                    }
                    case 0xC0: { // Program Change
                        uint64_t ump = umppi::UmpFactory::midi2Program(
                            0, channel, 0, data1, 0, 0);
                        umpBuffer[umpPosition++] = (uint32_t)(ump >> 32);
                        umpBuffer[umpPosition++] = (uint32_t)(ump & 0xFFFFFFFF);
                        break;
                    }
                    case 0xD0: { // Channel Pressure
                        uint64_t ump = umppi::UmpFactory::midi2CAf(
                            0, channel, static_cast<uint32_t>(data1) << 25);
                        umpBuffer[umpPosition++] = (uint32_t)(ump >> 32);
                        umpBuffer[umpPosition++] = (uint32_t)(ump & 0xFFFFFFFF);
                        break;
                    }
                    case 0xE0: { // Pitch Bend
                        uint32_t value = (static_cast<uint32_t>(data2) << 7) | data1;
                        uint64_t ump = umppi::UmpFactory::midi2PitchBendDirect(
                            0, channel, value << 18);
                        umpBuffer[umpPosition++] = (uint32_t)(ump >> 32);
                        umpBuffer[umpPosition++] = (uint32_t)(ump & 0xFFFFFFFF);
                        break;
                    }
                }
            }
        }
    }

    // Update eventOut position
    eventOut.position(umpPosition * sizeof(uint32_t));

    in_audio_process.store(false, std::memory_order_release);
    return StatusCode::OK;
}


remidy::PluginParameterSupport *remidy::PluginInstanceLV2::parameters() {
    if (!_parameters)
        _parameters = new ParameterSupport(this);
    return _parameters;
}

remidy::PluginStateSupport *remidy::PluginInstanceLV2::states() {
    if (!_states)
        _states = new PluginStatesLV2(this);
    return _states;
}

remidy::PluginPresetsSupport *remidy::PluginInstanceLV2::presets() {
    if (!_presets)
        _presets = new PresetsSupport(this);
    return _presets;
}

remidy::PluginUISupport *remidy::PluginInstanceLV2::ui() {
    if (!_ui)
        _ui = new UISupport(this);
    return _ui;
}

void remidy::PluginInstanceLV2::enqueueParameterChange(uint32_t index, double value, remidy_timestamp_t timestamp) {
    if (in_audio_process.load(std::memory_order_acquire)) {
        ump_input_dispatcher.enqueuePatchSetEvent(static_cast<int32_t>(index), value, timestamp);
    } else {
        pending_parameter_changes.enqueue(PendingParameterChange{index, value, timestamp});
    }
}

void remidy::PluginInstanceLV2::flushPendingParameterChanges() {
    PendingParameterChange change{};
    while (pending_parameter_changes.try_dequeue(change))
        ump_input_dispatcher.enqueuePatchSetEvent(static_cast<int32_t>(change.index), change.value, change.timestamp);
}

void remidy::PluginInstanceLV2::enqueueAtomEvent(uint32_t port_index, uint32_t buffer_size, uint32_t port_protocol, const void* buffer) {
    PendingAtomEvent event;
    event.port_index = port_index;
    event.buffer_size = buffer_size;
    event.port_protocol = port_protocol;
    event.buffer.resize(buffer_size);
    std::memcpy(event.buffer.data(), buffer, buffer_size);
    pending_atom_events.enqueue(std::move(event));
}

void remidy::PluginInstanceLV2::flushPendingAtomEvents() {
    PendingAtomEvent event;
    while (pending_atom_events.try_dequeue(event)) {
        // Prefer the exact port the UI wrote to if it's a valid atom input
        int32_t targetPortIndex = static_cast<int32_t>(event.port_index);
        if (targetPortIndex < 0 || targetPortIndex >= static_cast<int32_t>(lv2_ports.size()) ||
            lv2_ports[targetPortIndex].atom_in_index < 0) {
            // Fallback: control atom port, else first atom input
            targetPortIndex = control_atom_port_index;
            if (targetPortIndex < 0) {
                for (size_t i = 0; i < lv2_ports.size(); i++) {
                    if (lv2_ports[i].atom_in_index >= 0) {
                        targetPortIndex = static_cast<int32_t>(i);
                        break;
                    }
                }
            }
        }

        if (targetPortIndex < 0 || targetPortIndex >= static_cast<int32_t>(lv2_ports.size())) {
            Logger::global()->logWarning("LV2: Cannot flush atom event - no suitable atom input port found");
            continue;
        }

        auto& port = lv2_ports[targetPortIndex];
        auto& forge = port.forge;

        // Write the atom event into the forge as a sequence event
        const LV2_Atom* atom = reinterpret_cast<const LV2_Atom*>(event.buffer.data());

        // Add frame time (0 for immediate)
        lv2_atom_forge_frame_time(&forge, 0);

        // Recreate the atom header and write the body
        lv2_atom_forge_atom(&forge, atom->size, atom->type);
        lv2_atom_forge_write(&forge, LV2_ATOM_BODY_CONST(atom), atom->size);
    }
}
