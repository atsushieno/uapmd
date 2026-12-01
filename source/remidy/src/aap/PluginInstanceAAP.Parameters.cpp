#include <algorithm>
#include <cstdint>
#include <cmath>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <umppi/umppi.hpp>
#include <aap/ext/midi.h>

#include "remidy/remidy.hpp"
#include <aap/plugin-meta-info.h>
#include "PluginFormatAAP.hpp"

remidy::PluginInstanceAAP::ParameterSupport::ParameterSupport(PluginInstanceAAP *owner) : owner(owner) {
    rebuildParameterListFromPlugin();
    installParametersChangedHandler();
}

void remidy::PluginInstanceAAP::ParameterSupport::rebuildParameterListFromPlugin() {
    auto aap = owner->aapInstance();

    // Preserve already-known values by stable id so a layout refresh (e.g. preset load) does
    // not discard parameter values for parameters that still exist.
    std::unordered_map<std::string, double> previousValues{};
    for (size_t i = 0; i < parameter_list.size() && i < parameter_values.size(); i++)
        previousValues[parameter_list[i]->stableId()] = parameter_values[i];

    for (auto p : parameter_list)
        delete p;
    parameter_list.clear();
    parameter_values.clear();

    for (auto i = 0, n = aap->getNumParameters(); i < n; i++) {
        auto src = aap->getParameter(i);
        std::vector<remidy::ParameterEnumeration> enums{};
        for (auto e = 0, ne = src->getEnumCount(); e < ne; e++) {
            auto en = src->getEnumeration(e);
            std::string name{en.getName()};
            remidy::ParameterEnumeration ed{name, en.getValue()};
            enums.push_back(ed);
        }
        std::string id = std::to_string(src->getId());
        std::string name = src->getName();
        std::string path = "";
        parameter_list.push_back(new PluginParameter(i, id, name, path,
                                                     src->getDefaultValue(),
                                                     src->getMinimumValue(),
                                                     src->getMaximumValue(),
                                                     true,
                                                     true,
                                                     false,
                                                     src->getEnumCount() > 0,
                                                     enums));
        auto it = previousValues.find(id);
        parameter_values.push_back(it != previousValues.end() ? it->second : src->getDefaultValue());

        // AAP does not have per-note controller yet.
    }
}

void remidy::PluginInstanceAAP::ParameterSupport::installParametersChangedHandler() {
    // The handler is only available on the remote (client-side) instance; local instances do not
    // receive the notification over AAPXS.
    auto remote = dynamic_cast<aap::RemotePluginInstance*>(owner->aapInstance());
    if (!remote)
        return;
    remote->parametersChangedHandler = [this, lifetime = std::weak_ptr(parameter_callback_lifetime_)](
            aap::RemotePluginInstance& inst) {
        // Trigger a NON-BLOCKING rescan. rebuildParameterListAsync issues async AAPXS calls and
        // returns immediately; its replies are delivered through the normal transport, so the
        // refresh completes once the audio cycle resumes after the preset/script load settles --
        // it never blocks this thread (a synchronous rescan here deadlocks: replies are pumped on
        // the audio cycle, which is stalled during the load).
        // Do NOT suspend processing or issue a synchronous AAPXS rescan here: that blocks the
        // realtime process() output path (updateParameterValueCacheFromOutputBuffer) through which
        // the plugin reports its new preset VALUES, producing "no parameter updates". Parameter
        // VALUES propagate on their own via that RT path; here we only refresh remidy's view from
        // aap-core's already-cached metadata and notify listeners so the UI re-reads the new values.
        (void) inst;
        remidy::EventLoop::enqueueTaskOnMainThread([this, lifetime]() {
            if (lifetime.expired())
                return;
            rebuildParameterListFromPlugin();  // reads aap-core cached_parameters only; no AAPXS IPC
            parameterMetadataChangeEvent().notify();
        });
    };
}

remidy::PluginInstanceAAP::ParameterSupport::~ParameterSupport() {
    parameter_callback_lifetime_.reset();
    // Detach the handler so a late AAPXS notification cannot dereference this destroyed support.
    if (auto remote = dynamic_cast<aap::RemotePluginInstance*>(owner->aapInstance()))
        remote->parametersChangedHandler = nullptr;
    for (auto p : parameter_list)
        delete p;
    for (auto p : per_note_controller_list)
        delete p;
}

remidy::StatusCode
remidy::PluginInstanceAAP::ParameterSupport::setParameter(uint32_t index, double plainValue) {
    return enqueueParameterRT(index, plainValue, 0);
}

remidy::StatusCode
remidy::PluginInstanceAAP::ParameterSupport::enqueueParameterRT(uint32_t index, double plainValue,
                                                uint64_t timestamp) {
    if (index >= parameter_list.size())
        return StatusCode::INVALID_PARAMETER_OPERATION;
    auto* param = parameter_list[index];
    double clamped = std::clamp(plainValue, param->minPlainValue(), param->maxPlainValue());
    const double normalized = std::clamp(param->normalizedValue(clamped), 0.0, 1.0);
    parameter_values[index] = clamped;

    // AAP plugins expect parameter changes on the dedicated AAP parameter SysEx8 path.
    // Injecting raw NRPN here bypasses the host-side translator path that would otherwise
    // convert controller messages for the plugin/UI/state layers.
    const auto data = static_cast<uint32_t>(normalized * static_cast<double>(std::numeric_limits<uint32_t>::max()));
    uint32_t words[4]{};
    aapMidi2ParameterSysex8(words, words + 1, words + 2, words + 3,
                            0, 0, 0, 0, static_cast<uint16_t>(index), data);

    owner->aapInstance()->addEventUmpInput((void*) words, sizeof(words));

    parameterChangeEvent().notify(index, clamped);
    return StatusCode::OK;
}

remidy::StatusCode
remidy::PluginInstanceAAP::ParameterSupport::getParameter(uint32_t index, double *plainValue) {
    if (!plainValue || index >= parameter_values.size())
        return StatusCode::INVALID_PARAMETER_OPERATION;
    *plainValue = parameter_values[index];
    return StatusCode::OK;
}

remidy::StatusCode
remidy::PluginInstanceAAP::ParameterSupport::setPerNoteController(remidy::PerNoteControllerContext context,
                                                                  uint32_t index, double value) {
    return enqueuePerNoteControllerRT(context, index, value, 0);
}

remidy::StatusCode
remidy::PluginInstanceAAP::ParameterSupport::enqueuePerNoteControllerRT(remidy::PerNoteControllerContext context,
                                                        uint32_t index, double plainValue,
                                                        uint64_t timestamp) {
    if (index >= per_note_controller_list.size())
        return StatusCode::INVALID_PARAMETER_OPERATION;
    auto* param = per_note_controller_list[index];
    double clamped = std::clamp(plainValue, param->minPlainValue(), param->maxPlainValue());
    const double normalized = std::clamp(param->normalizedValue(clamped), 0.0, 1.0);
    parameter_values[index] = clamped;

    // AAP plugins expect parameter changes on the dedicated AAP parameter SysEx8 path.
    // Injecting raw NRPN here bypasses the host-side translator path that would otherwise
    // convert controller messages for the plugin/UI/state layers.
    const auto data = static_cast<uint32_t>(normalized * static_cast<double>(std::numeric_limits<uint32_t>::max()));
    uint32_t words[4]{};
    aapMidi2ParameterSysex8(words, words + 1, words + 2, words + 3,
                            context.group, context.channel, context.note, context.extra, static_cast<uint16_t>(index), data);

    owner->aapInstance()->addEventUmpInput((void*) words, sizeof(words));

    parameterChangeEvent().notify(index, clamped);
    return StatusCode::OK;
}

remidy::StatusCode
remidy::PluginInstanceAAP::ParameterSupport::getPerNoteController(remidy::PerNoteControllerContext context,
                                                        uint32_t index, double *value) {
    if (!value)
        return StatusCode::INVALID_PARAMETER_OPERATION;
    *value = 0.0;
    return StatusCode::INVALID_PARAMETER_OPERATION;
}

std::string remidy::PluginInstanceAAP::ParameterSupport::valueToString(uint32_t index, double value) {
    if (index >= parameter_list.size())
        return {};
    const auto& enums = parameter_list[index]->enums();
    if (enums.empty()) {
        std::ostringstream oss;
        oss.setf(std::ios::fixed);
        oss.precision(3);
        oss << value;
        return oss.str();
    }
    const double tolerance = 1e-6;
    const ParameterEnumeration* bestMatch = nullptr;
    double bestDiff = std::numeric_limits<double>::max();
    for (const auto& e : enums) {
        const double diff = std::abs(e.value - value);
        if (diff < bestDiff) {
            bestDiff = diff;
            bestMatch = &e;
        }
    }
    if (!bestMatch)
        return {};
    if (bestDiff <= tolerance)
        return bestMatch->label;
    if (value <= enums.front().value)
        return enums.front().label;
    if (value >= enums.back().value)
        return enums.back().label;
    return bestMatch->label;
}

std::string
remidy::PluginInstanceAAP::ParameterSupport::valueToStringPerNote(remidy::PerNoteControllerContext context,
                                                        uint32_t index, double value) {
    return valueToString(index, value);
}

void remidy::PluginInstanceAAP::ParameterSupport::ingestPluginParameterUpdates(const uint8_t *data, size_t lengthInBytes) {
    size_t offset = 0;
    while (offset + sizeof(uint32_t) <= lengthInBytes) {
        auto* words = reinterpret_cast<const uint32_t*>(data + offset);
        auto messageType = static_cast<uint8_t>(words[0] >> 28);
        auto wordCount = umppi::umpSizeInInts(messageType);
        size_t messageSize = static_cast<size_t>(wordCount) * sizeof(uint32_t);
        if (offset + messageSize > lengthInBytes)
            break;
        umppi::Ump ump(words[0],
                       wordCount > 1 ? words[1] : 0,
                       wordCount > 2 ? words[2] : 0,
                       wordCount > 3 ? words[3] : 0);
        if (ump.getMessageType() == umppi::MessageType::MIDI2) {
            switch (static_cast<uint8_t>(ump.getStatusCode())) {
                case umppi::MidiChannelStatus::NRPN:
                case umppi::MidiChannelStatus::RELATIVE_NRPN: {
                    const auto bank = ump.getMidi2NrpnMsb();
                    const auto controller = ump.getMidi2NrpnLsb();
                    const uint32_t parameterIndex = bank * 0x80 + controller;
                    if (parameterIndex < parameter_list.size()) {
                        const double normalized = static_cast<double>(ump.getMidi2NrpnData()) /
                                                  static_cast<double>(std::numeric_limits<uint32_t>::max());
                        auto* param = parameter_list[parameterIndex];
                        const double plain = param->minPlainValue() +
                                             normalized * (param->maxPlainValue() - param->minPlainValue());
                        parameter_values[parameterIndex] = plain;
                        parameterChangeEvent().notify(parameterIndex, plain);
                    }
                    break;
                }
                default:
                    break;
            }
        } else if (messageType == 5 && wordCount >= 4) {
            uint8_t group = 0;
            uint8_t channel = 0;
            uint8_t key = 0;
            uint8_t extra = 0;
            uint16_t parameterIndex = 0;
            uint32_t transportValue = 0;
            if (aapReadMidi2ParameterSysex8(&group, &channel, &key, &extra, &parameterIndex, &transportValue,
                                            words[0], words[1], words[2], words[3]) &&
                channel == 0 &&
                key == 0 &&
                parameterIndex < parameter_list.size()) {
                auto* param = parameter_list[parameterIndex];
                const double plain = aapParameterTransportUint32ToPlain(
                    param->minPlainValue(),
                    param->maxPlainValue(),
                    transportValue);
                parameter_values[parameterIndex] = plain;
                parameterChangeEvent().notify(parameterIndex, plain);
            }
        }
        offset += messageSize;
    }
}
