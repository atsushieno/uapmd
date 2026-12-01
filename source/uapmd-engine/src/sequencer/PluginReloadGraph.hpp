#pragma once

#include <unordered_map>

#include "uapmd-engine/uapmd-engine.hpp"

namespace uapmd {

    // Retained until reload succeeds so failed tracks can be saved or retried.
    struct PluginReloadGraph {
        struct Plugin {
            int32_t id{-1};
            ProjectTrackPluginFragment fragment;
            std::unordered_map<std::string, double> parameters;
            uapmd_plugin_hosting::AudioProcessingMode mode{};
            bool bypassed{};
            std::function<void(const std::string&)> set_state_file;
        };

        std::unique_ptr<UapmdProjectPluginGraphData> data;
        std::vector<uapmd_graph::AudioPluginGraphConnection> connections;
        std::vector<Plugin> plugins;
    };

    const PluginReloadGraph* pendingPluginReloadGraph(SequencerEngine& engine, SequencerTrack& track);
    void discardPluginReloadGraphs(SequencerEngine& engine);

}
