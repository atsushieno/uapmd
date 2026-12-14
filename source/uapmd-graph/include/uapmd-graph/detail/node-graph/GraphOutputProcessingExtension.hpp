#pragma once

#include <string>
#include <vector>

#include "AudioGraphExtension.hpp"

namespace uapmd_graph {

    struct GraphOutputProcessing {
        std::vector<std::string> audio_node_ids; // In signal order
        bool implicit_audio_passthrough{false};
    };

    // Reports the fixed audio chain after the editable graph routes. Control thread only.
    class GraphOutputProcessingExtension : public AudioGraphExtension {
    public:
        virtual GraphOutputProcessing outputProcessing() = 0;
    };

} // namespace uapmd_graph
