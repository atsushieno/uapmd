#include <cstring>
#include <aap/ext/buses.h>
#include "PluginFormatAAP.hpp"

namespace {
    const aap::BusInformation* findMainBus(aap::PluginInstance* instance, aap_port_direction direction) {
        auto* bus = instance->getBus(AAP_BUS_KIND_AUDIO, direction, 0);
        return bus && bus->getRole() == AAP_BUS_ROLE_MAIN ? bus : nullptr;
    }
}

remidy::PluginInstanceAAP::PluginBusesAAP::PluginBusesAAP(PluginInstanceAAP* owner) : owner(owner) {
    inspectBuses();
}

void remidy::PluginInstanceAAP::PluginBusesAAP::inspectBuses() {
    audio_in_buses.clear();
    audio_out_buses.clear();
    bus_storage.clear();
    auto* instance = owner->aapInstance();
    if (!instance)
        return;

    for (auto direction : {AAP_PORT_DIRECTION_INPUT, AAP_PORT_DIRECTION_OUTPUT}) {
        auto& buses = direction == AAP_PORT_DIRECTION_INPUT ? audio_in_buses : audio_out_buses;
        for (int32_t i = 0, n = instance->getNumBuses(AAP_BUS_KIND_AUDIO, direction); i < n; i++) {
            auto* info = instance->getBus(AAP_BUS_KIND_AUDIO, direction, i);
            std::string layoutName = info->getLayout();
            if (layoutName == AAP_BUS_LAYOUT_MONO)
                layoutName = "Mono";
            else if (layoutName == AAP_BUS_LAYOUT_STEREO)
                layoutName = "Stereo";
            AudioChannelLayout layout{layoutName, static_cast<uint32_t>(info->getLayoutChannelCount())};
            AudioBusDefinition definition{info->getName(),
                info->getRole() == AAP_BUS_ROLE_MAIN ? AudioBusRole::Main : AudioBusRole::Aux, {layout}};
            auto bus = std::make_unique<AudioBusConfiguration>(definition);
            bus->channelLayout(layout);
            bus->enabled(info->isEnabled());
            buses.push_back(bus.get());
            bus_storage.push_back(std::move(bus));
        }
    }
}

void remidy::PluginInstanceAAP::PluginBusesAAP::configure(ConfigurationRequest& configuration) {
    auto* instance = dynamic_cast<aap::RemotePluginInstance*>(owner->aapInstance());
    if (instance && instance->isBusMode()) {
        aap_bus_layout_request_t request{};
        for (auto direction : {AAP_PORT_DIRECTION_INPUT, AAP_PORT_DIRECTION_OUTPUT}) {
            const auto requested = static_cast<int32_t>((direction == AAP_PORT_DIRECTION_INPUT
                ? configuration.mainInputChannels : configuration.mainOutputChannels).value_or(0));
            auto* info = findMainBus(instance, direction);
            if (!info || requested == 0 || requested == info->getLayoutChannelCount())
                continue;
            auto& bus = request.buses[request.count++];
            bus.id = info->getId();
            bus.channel_count = requested;
            const auto layout = aap::BusInformation::getDefaultLayoutForChannelCount(requested);
            std::strncpy(bus.layout, layout.c_str(), sizeof(bus.layout) - 1);
        }
        // Fixed-layout plugins may reject the request. Keep their actual layout in that case.
        if (request.count > 0) {
            auto error = instance->applyBusLayout(request);
            if (!error.empty())
                Logger::global()->logWarning("AAP bus layout request rejected: %s", error.c_str());
        }
        for (auto direction : {AAP_PORT_DIRECTION_INPUT, AAP_PORT_DIRECTION_OUTPUT}) {
            const auto& requested = direction == AAP_PORT_DIRECTION_INPUT
                ? configuration.mainInputChannels : configuration.mainOutputChannels;
            for (int32_t i = 0, n = instance->getNumBuses(AAP_BUS_KIND_AUDIO, direction); i < n; i++) {
                auto* info = instance->getBus(AAP_BUS_KIND_AUDIO, direction, i);
                if (!info)
                    break;
                const bool enabled = info->getRole() != AAP_BUS_ROLE_MAIN || requested.value_or(1) > 0;
                if (enabled == info->isEnabled() || (!enabled && !(info->getFlags() & AAP_BUS_FLAG_OPTIONAL)))
                    continue;
                const std::string name = info->getName();
                auto error = instance->setBusEnabled(info->getId(), enabled);
                if (!error.empty())
                    Logger::global()->logWarning("AAP %s bus \"%s\" was not %s: %s",
                                                 direction == AAP_PORT_DIRECTION_INPUT ? "input" : "output", name.c_str(),
                                                 enabled ? "enabled" : "disabled", error.c_str());
            }
        }
    }
    inspectBuses();
    // A host can mute a main bus even when the plugin cannot disable its buffers.
    if (configuration.mainInputChannels == 0 && mainInputBusIndex() >= 0)
        audio_in_buses[mainInputBusIndex()]->enabled(false);
    if (configuration.mainOutputChannels == 0 && mainOutputBusIndex() >= 0)
        audio_out_buses[mainOutputBusIndex()]->enabled(false);
}

bool remidy::PluginInstanceAAP::PluginBusesAAP::hasEventInputs() {
    auto* instance = owner->aapInstance();
    return instance && instance->getNumBuses(AAP_BUS_KIND_EVENT, AAP_PORT_DIRECTION_INPUT) > 0;
}

bool remidy::PluginInstanceAAP::PluginBusesAAP::hasEventOutputs() {
    auto* instance = owner->aapInstance();
    return instance && instance->getNumBuses(AAP_BUS_KIND_EVENT, AAP_PORT_DIRECTION_OUTPUT) > 0;
}

int32_t remidy::PluginInstanceAAP::PluginBusesAAP::mainInputBusIndex() {
    for (size_t i = 0; i < audio_in_buses.size(); i++)
        if (audio_in_buses[i]->role() == AudioBusRole::Main)
            return static_cast<int32_t>(i);
    return -1;
}

int32_t remidy::PluginInstanceAAP::PluginBusesAAP::mainOutputBusIndex() {
    for (size_t i = 0; i < audio_out_buses.size(); i++)
        if (audio_out_buses[i]->role() == AudioBusRole::Main)
            return static_cast<int32_t>(i);
    return -1;
}
