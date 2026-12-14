#include "PluginGraphEditor.hpp"

#include <algorithm>
#include <cfloat>
#include <format>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <imgui.h>
#include "SharedTheme.hpp"

#include <uapmd-app-model/uapmd-app-model.hpp>

using namespace uapmd;

namespace uapmd_app_gui {

namespace {

constexpr int32_t kMasterEditorTrack = uapmd::kMasterTrackIndex;
constexpr float kFirstOutputProcessorX = 260.0f;
constexpr float kOutputNodeSpacing = 125.0f;

struct TrackAccess {
    SequencerTrack* track{nullptr};
    std::string label;
};

TrackAccess getTrackAccess(int32_t trackIndex) {
    auto& sequencer = uapmd_app::AppModel::instance().sequencer();
    if (trackIndex == kMasterEditorTrack)
        return {sequencer.engine()->masterTrack(), "Master Track Graph"};
    auto tracks = sequencer.engine()->tracks();
    if (trackIndex < 0 || trackIndex >= static_cast<int32_t>(tracks.size()))
        return {};
    return {tracks[static_cast<size_t>(trackIndex)], std::format("Track {} Graph", trackIndex)};
}

const char* endpointLabel(AudioPluginGraphBusType busType, bool isInput, uint32_t busIndex) {
    if (busType == AudioPluginGraphBusType::Event)
        return isInput ? "Event In" : "Event Out";
    return isInput ? "Audio In" : "Audio Out";
}

} // namespace

PluginGraphEditor::PluginGraphEditor() {
}

PluginGraphEditor::~PluginGraphEditor() {
    hide();
}

namespace {

int allocateStableId(std::unordered_map<int64_t, int>& ids, int64_t key, int& nextId) {
    if (auto it = ids.find(key); it != ids.end())
        return it->second;
    auto [it, _] = ids.emplace(key, nextId++);
    return it->second;
}

uint64_t hashCombine(uint64_t seed, uint64_t value) {
    return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
}

uint64_t hashCombine(uint64_t seed, std::string_view text) {
    return hashCombine(seed, static_cast<uint64_t>(std::hash<std::string_view>{}(text)));
}

} // namespace

PluginGraphEditor::WindowState& PluginGraphEditor::ensureWindow(int32_t trackIndex) {
    if (auto it = windows_.find(trackIndex); it != windows_.end())
        return it->second;

    WindowState window;
    window.track_index = trackIndex;
    window.context = ImNodes::CreateContext();
    ImNodes::SetCurrentContext(window.context);
    ImNodes::StyleColorsDark();
    auto& style = ImNodes::GetStyle();
    style.Flags |= ImNodesStyleFlags_GridLines;
    style.Flags |= ImNodesStyleFlags_NodeOutline;
    window.editor = ImNodes::EditorContextCreate();
    ImNodes::SetCurrentContext(nullptr);

    auto [it, _] = windows_.emplace(trackIndex, std::move(window));
    window_order_.push_back(trackIndex);
    return it->second;
}

void PluginGraphEditor::destroyWindow(int32_t trackIndex) {
    auto it = windows_.find(trackIndex);
    if (it == windows_.end())
        return;

    if (it->second.editor)
        ImNodes::EditorContextFree(it->second.editor);
    if (it->second.context)
        ImNodes::DestroyContext(it->second.context);
    windows_.erase(it);
    std::erase(window_order_, trackIndex);
}

std::string PluginGraphEditor::endpointNodeId(const AudioPluginGraphEndpoint& endpoint) const {
    if (!endpoint.node_id.empty())
        return endpoint.node_id;
    if (endpoint.type == AudioPluginGraphEndpointType::GraphInput)
        return "graph:input";
    if (endpoint.type == AudioPluginGraphEndpointType::GraphOutput)
        return "graph:output";
    if (endpoint.instance_id >= 0)
        return "plugin:" + std::to_string(endpoint.instance_id);
    return {};
}

int PluginGraphEditor::nodeIdForTrackEndpoint(WindowState& window, AudioPluginGraphEndpointType type, const std::string& nodeId) {
    return allocateStableId(window.node_ids,
                            nodeKeyForTrackEndpoint(window.track_index, type, nodeId),
                            window.next_node_id);
}

int PluginGraphEditor::pinIdForDescriptor(WindowState& window, const PinDescriptor& descriptor) {
    return allocateStableId(window.pin_ids, pinKeyForDescriptor(descriptor), window.next_pin_id);
}

int PluginGraphEditor::linkIdForConnection(WindowState& window, int64_t connectionId) {
    return allocateStableId(window.link_ids, linkKey(window.track_index, connectionId), window.next_link_id);
}

void PluginGraphEditor::showTrack(int32_t trackIndex) {
    if (!uapmd_app::AppModel::instance().ensureTrackUsesEditorGraph(trackIndex))
        return;
    auto& window = ensureWindow(trackIndex);
    window.request_focus = true;
}

void PluginGraphEditor::showMasterTrack() {
    showTrack(kMasterEditorTrack);
}

void PluginGraphEditor::hideTrack(int32_t trackIndex) {
    destroyWindow(trackIndex);
}

void PluginGraphEditor::hideMasterTrack() {
    hideTrack(kMasterEditorTrack);
}

void PluginGraphEditor::hide() {
    auto windowOrder = window_order_;
    for (int32_t trackIndex : windowOrder)
        destroyWindow(trackIndex);
}

bool PluginGraphEditor::isVisible(int32_t trackIndex) const {
    return windows_.contains(trackIndex);
}

int64_t PluginGraphEditor::nodeKeyForTrackEndpoint(
    int32_t trackIndex,
    AudioPluginGraphEndpointType type,
    const std::string& nodeId
) const {
    const uint64_t trackKey = static_cast<uint64_t>(trackIndex == kMasterEditorTrack ? 1000000 : trackIndex + 1);
    const uint64_t typeKey = type == AudioPluginGraphEndpointType::GraphInput ? 1 :
        type == AudioPluginGraphEndpointType::GraphOutput ? 2 : 3;
    uint64_t seed = (trackKey << 40) | (typeKey << 32);
    return static_cast<int64_t>(hashCombine(seed, nodeId));
}

int64_t PluginGraphEditor::pinKeyForDescriptor(const PinDescriptor& descriptor) const {
    uint64_t seed = static_cast<uint64_t>(nodeKeyForTrackEndpoint(descriptor.track_index,
                                                                  descriptor.endpoint.type,
                                                                  endpointNodeId(descriptor.endpoint)));
    seed = hashCombine(seed, descriptor.bus_type == AudioPluginGraphBusType::Audio ? 1u : 2u);
    seed = hashCombine(seed, descriptor.is_input ? 1u : 2u);
    seed = hashCombine(seed, static_cast<uint64_t>(descriptor.endpoint.bus_index + 1));
    return static_cast<int64_t>(seed);
}

int64_t PluginGraphEditor::linkKey(int32_t trackIndex, int64_t connectionId) const {
    const uint64_t trackKey = static_cast<uint64_t>(trackIndex == kMasterEditorTrack ? 1000000 : trackIndex + 1);
    return static_cast<int64_t>((trackKey << 40) | (static_cast<uint64_t>(connectionId) & 0xFFFFFFFFFFULL));
}

std::string PluginGraphEditor::windowId(int32_t trackIndex) const {
    if (trackIndex == kMasterEditorTrack)
        return "PluginGraphMaster";
    return std::format("PluginGraphTrack{}", trackIndex);
}

std::string PluginGraphEditor::windowTitle(int32_t trackIndex) const {
    auto access = getTrackAccess(trackIndex);
    if (access.label.empty())
        return std::format("Track Graph##{}", windowId(trackIndex));
    return std::format("{}##{}", access.label, windowId(trackIndex));
}

void PluginGraphEditor::render(
    float uiScale,
    const std::function<void(const std::string&, ImVec2)>& setNextChildWindowSize,
    const std::function<void(const std::string&)>& updateChildWindowSizeState
) {
    auto windowOrder = window_order_;
    for (int32_t trackIndex : windowOrder) {
        auto it = windows_.find(trackIndex);
        if (it == windows_.end())
            continue;

        auto& window = it->second;
        const std::string id = windowId(trackIndex);
        if (setNextChildWindowSize)
            setNextChildWindowSize(id, ImVec2(480.0f, 360.0f));
        ImGui::SetNextWindowSizeConstraints(ImVec2(320.0f, 240.0f), ImVec2(FLT_MAX, FLT_MAX));
        if (window.request_focus) {
            ImGui::SetNextWindowFocus();
            window.request_focus = false;
        }

        bool open = true;
        if (ImGui::Begin(windowTitle(trackIndex).c_str(), &open)) {
            if (updateChildWindowSizeState)
                updateChildWindowSizeState(id);
            renderGraph(window, uiScale);
        }
        ImGui::End();

        if (!open)
            destroyWindow(trackIndex);
    }
}

void PluginGraphEditor::renderGraph(WindowState& window, float uiScale) {
    auto access = getTrackAccess(window.track_index);
    if (!access.track || !window.context || !window.editor) {
        ImGui::TextDisabled("Track unavailable.");
        return;
    }

    if (remidy_imgui::metalButton("Revert to Simple Graph")) {
        if (uapmd_app::AppModel::instance().revertTrackToSimpleGraph(window.track_index)) {
            destroyWindow(window.track_index);
            return;
        }
    }
    if (!window.status_message.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", window.status_message.c_str());
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Return this track to the simple linear graph.");
    ImGui::Separator();

    auto& graph = access.track->graph();
    auto* edges = graph.getExtension<GraphConnectionExtension>();
    if (!edges) {
        ImGui::TextDisabled("Advanced DAG editor is unavailable for this graph type.");
        return;
    }
    auto nodes = graph.nodes();
    auto connections = edges->connections();
    auto* layoutExtension = graph.getExtension<AudioBusesLayoutExtension>();
    auto layout = layoutExtension ? layoutExtension->busesLayout() : AudioGraphBusesLayout{};
    auto* outputExtension = graph.getExtension<GraphOutputProcessingExtension>();
    const auto outputProcessing = outputExtension ? outputExtension->outputProcessing() : GraphOutputProcessing{};
    const auto& outputNodes = outputProcessing.audio_node_ids;
    const AudioPluginGraphEndpoint graphInput{AudioPluginGraphEndpointType::GraphInput, "graph:input"};
    const AudioPluginGraphEndpoint graphOutput{AudioPluginGraphEndpointType::GraphOutput, "graph:output"};

    ImNodes::SetCurrentContext(window.context);
    ImNodes::EditorContextSet(window.editor);

    std::unordered_map<int, PinDescriptor> pins;
    std::unordered_map<int, int64_t> links;
    auto registerPin = [&](const PinDescriptor& descriptor, bool editable = true) {
        const auto pinId = pinIdForDescriptor(window, descriptor);
        if (editable)
            pins.emplace(pinId, descriptor);
        return pinId;
    };

    ImNodes::BeginNodeEditor();

    auto renderEndpointNode = [&](const AudioPluginGraphEndpoint& endpoint, const char* titleText) {
        const auto type = endpoint.type;
        const auto& endpointId = endpoint.node_id;
        const auto nodeId = nodeIdForTrackEndpoint(window, type, endpointId);
        ImNodes::BeginNode(nodeId);
        ImNodes::BeginNodeTitleBar();
        ImGui::TextUnformatted(titleText);
        ImNodes::EndNodeTitleBar();
        const uint32_t audioBusCount = type == AudioPluginGraphEndpointType::GraphInput
            ? layout.audio_input_bus_count
            : layout.audio_output_bus_count;
        const uint32_t eventBusCount = type == AudioPluginGraphEndpointType::GraphInput
            ? layout.event_input_bus_count
            : layout.event_output_bus_count;

        for (uint32_t bus = 0; bus < audioBusCount; ++bus) {
            PinDescriptor descriptor{
                window.track_index,
                AudioPluginGraphEndpoint{type, endpointId, -1, bus},
                AudioPluginGraphBusType::Audio,
                type == AudioPluginGraphEndpointType::GraphOutput
            };
            if (descriptor.is_input)
                ImNodes::BeginInputAttribute(registerPin(descriptor, outputNodes.empty()));
            else
                ImNodes::BeginOutputAttribute(registerPin(descriptor));
            ImGui::Text("%s %u", endpointLabel(descriptor.bus_type, descriptor.is_input, bus), bus);
            if (descriptor.is_input)
                ImNodes::EndInputAttribute();
            else
                ImNodes::EndOutputAttribute();
        }
        for (uint32_t bus = 0; bus < eventBusCount; ++bus) {
            PinDescriptor descriptor{
                window.track_index,
                AudioPluginGraphEndpoint{type, endpointId, -1, bus},
                AudioPluginGraphBusType::Event,
                type == AudioPluginGraphEndpointType::GraphOutput
            };
            if (descriptor.is_input)
                ImNodes::BeginInputAttribute(registerPin(descriptor));
            else
                ImNodes::BeginOutputAttribute(registerPin(descriptor));
            ImGui::Text("%s %u", endpointLabel(descriptor.bus_type, descriptor.is_input, bus), bus);
            if (descriptor.is_input)
                ImNodes::EndInputAttribute();
            else
                ImNodes::EndOutputAttribute();
        }
        ImNodes::EndNode();

        const int64_t initKey = nodeKeyForTrackEndpoint(window.track_index, type, endpointId);
        if (!window.initialized_node_keys.contains(initKey)) {
            const float x = type == AudioPluginGraphEndpointType::GraphInput ? 24.0f
                : (outputNodes.empty() ? 420.0f : kFirstOutputProcessorX + kOutputNodeSpacing * outputNodes.size());
            ImNodes::SetNodeGridSpacePos(nodeId, ImVec2(x * uiScale, 96.0f * uiScale));
            window.initialized_node_keys.insert(initKey);
        }
    };

    renderEndpointNode(graphInput, "Graph Input");
    renderEndpointNode(graphOutput, "Graph Output");

    int nodeOrder = 0;
    for (const auto& [nodeKey, node] : nodes) {
        if (!node)
            continue;
        auto* pluginNode = dynamic_cast<AudioPluginNode*>(node);
        const bool isBuiltInNode = !pluginNode;
        const auto outputNode = std::ranges::find(outputNodes, nodeKey);
        const bool isOutputProcessor = outputNode != outputNodes.end();
        auto* instance = pluginNode ? pluginNode->instance() : nullptr;
        const auto nodeId = nodeIdForTrackEndpoint(window, AudioPluginGraphEndpointType::Plugin, node->nodeId());
        ImNodes::BeginNode(nodeId);
        ImNodes::BeginNodeTitleBar();
        ImGui::TextUnformatted(node->displayName().c_str());
        ImNodes::EndNodeTitleBar();

        const uint32_t eventInputCount = instance && instance->audioBuses() && instance->audioBuses()->hasEventInputs()
            ? 1u
            : (isBuiltInNode && !isOutputProcessor ? layout.event_input_bus_count : 0u);
        for (uint32_t bus = 0; bus < eventInputCount; ++bus) {
            PinDescriptor descriptor{
                window.track_index,
                AudioPluginGraphEndpoint{AudioPluginGraphEndpointType::Plugin, node->nodeId(),
                    pluginNode ? pluginNode->instanceId() : -1, bus},
                AudioPluginGraphBusType::Event,
                true
            };
            ImNodes::BeginInputAttribute(registerPin(descriptor));
            ImGui::Text("Event In %u", bus);
            ImNodes::EndInputAttribute();
        }

        if (instance && instance->audioBuses()) {
            uint32_t bus = 0;
            for (auto* inputBus : instance->audioBuses()->audioInputBuses()) {
                if (!inputBus || !inputBus->enabled())
                    continue;
                PinDescriptor descriptor{
                    window.track_index,
                    AudioPluginGraphEndpoint{AudioPluginGraphEndpointType::Plugin, node->nodeId(), pluginNode->instanceId(), bus},
                    AudioPluginGraphBusType::Audio,
                    true
                };
                ImNodes::BeginInputAttribute(registerPin(descriptor));
                ImGui::Text("Audio In %u", bus);
                ImNodes::EndInputAttribute();
                ++bus;
            }

            bus = 0;
            for (auto* outputBus : instance->audioBuses()->audioOutputBuses()) {
                if (!outputBus || !outputBus->enabled())
                    continue;
                PinDescriptor descriptor{
                    window.track_index,
                    AudioPluginGraphEndpoint{AudioPluginGraphEndpointType::Plugin, node->nodeId(), pluginNode->instanceId(), bus},
                    AudioPluginGraphBusType::Audio,
                    false
                };
                ImNodes::BeginOutputAttribute(registerPin(descriptor));
                ImGui::Text("Audio Out %u", bus);
                ImNodes::EndOutputAttribute();
                ++bus;
            }

            const uint32_t eventOutputCount = instance->audioBuses()->hasEventOutputs() ? 1u : 0u;
            for (uint32_t eventBus = 0; eventBus < eventOutputCount; ++eventBus) {
                PinDescriptor descriptor{
                    window.track_index,
                    AudioPluginGraphEndpoint{AudioPluginGraphEndpointType::Plugin, node->nodeId(), pluginNode->instanceId(), eventBus},
                    AudioPluginGraphBusType::Event,
                    false
                };
                ImNodes::BeginOutputAttribute(registerPin(descriptor));
                ImGui::Text("Event Out %u", eventBus);
                ImNodes::EndOutputAttribute();
            }
        } else if (isBuiltInNode) {
            const auto inputBusCount = isOutputProcessor ? layout.audio_output_bus_count : layout.audio_input_bus_count;
            for (uint32_t bus = 0; bus < inputBusCount; ++bus) {
                PinDescriptor descriptor{
                    window.track_index,
                    AudioPluginGraphEndpoint{AudioPluginGraphEndpointType::Plugin, node->nodeId(), -1, bus},
                    AudioPluginGraphBusType::Audio,
                    true
                };
                ImNodes::BeginInputAttribute(registerPin(descriptor, !isOutputProcessor || outputNode == outputNodes.begin()));
                ImGui::Text("Audio In %u", bus);
                ImNodes::EndInputAttribute();
            }
            for (uint32_t bus = 0; bus < layout.audio_output_bus_count; ++bus) {
                PinDescriptor descriptor{
                    window.track_index,
                    AudioPluginGraphEndpoint{AudioPluginGraphEndpointType::Plugin, node->nodeId(), -1, bus},
                    AudioPluginGraphBusType::Audio,
                    false
                };
                ImNodes::BeginOutputAttribute(registerPin(descriptor, !isOutputProcessor));
                ImGui::Text("Audio Out %u", bus);
                ImNodes::EndOutputAttribute();
            }
            const auto eventOutputCount = isOutputProcessor ? 0u : layout.event_output_bus_count;
            for (uint32_t eventBus = 0; eventBus < eventOutputCount; ++eventBus) {
                PinDescriptor descriptor{
                    window.track_index,
                    AudioPluginGraphEndpoint{AudioPluginGraphEndpointType::Plugin, node->nodeId(), -1, eventBus},
                    AudioPluginGraphBusType::Event,
                    false
                };
                ImNodes::BeginOutputAttribute(registerPin(descriptor));
                ImGui::Text("Event Out %u", eventBus);
                ImNodes::EndOutputAttribute();
            }
        }

        ImNodes::EndNode();

        const int64_t initKey = nodeKeyForTrackEndpoint(window.track_index,
                                                        AudioPluginGraphEndpointType::Plugin,
                                                        node->nodeId());
        if (!window.initialized_node_keys.contains(initKey)) {
            const auto position = isOutputProcessor
                ? ImVec2(kFirstOutputProcessorX + kOutputNodeSpacing * (outputNode - outputNodes.begin()), 60.0f)
                : ImVec2(outputNodes.empty() ? 180.0f : 140.0f, 80.0f + nodeOrder * 170.0f);
            ImNodes::SetNodeGridSpacePos(nodeId, ImVec2(position.x * uiScale, position.y * uiScale));
            window.initialized_node_keys.insert(initKey);
        }
        if (!isOutputProcessor)
            ++nodeOrder;
    }

    auto renderConnection = [&](const AudioPluginGraphConnection& connection, bool editable) {
        PinDescriptor sourceDescriptor{
            window.track_index,
            connection.source,
            connection.bus_type,
            false
        };
        PinDescriptor targetDescriptor{
            window.track_index,
            connection.target,
            connection.bus_type,
            true
        };
        const auto linkId = editable ? linkIdForConnection(window, connection.id) : static_cast<int>(connection.id);
        if (editable)
            links.emplace(linkId, connection.id);
        ImNodes::Link(linkId,
                      pinIdForDescriptor(window, sourceDescriptor),
                      pinIdForDescriptor(window, targetDescriptor));
    };

    const auto outputChainInput = outputNodes.empty() ? graphOutput
        : AudioPluginGraphEndpoint{AudioPluginGraphEndpointType::Plugin, outputNodes.front()};
    for (auto& connection : connections) {
        if (std::ranges::find(outputNodes, connection.source.node_id) != outputNodes.end() ||
            std::ranges::find(outputNodes, connection.target.node_id) != outputNodes.end())
            continue;
        if (connection.bus_type == AudioPluginGraphBusType::Audio &&
            connection.target.type == AudioPluginGraphEndpointType::GraphOutput) {
            connection.target.type = outputChainInput.type;
            connection.target.node_id = outputChainInput.node_id;
        }
        renderConnection(connection, true);
    }

    // Editable links use positive ImNodes IDs.
    int fixedLinkId = -1;
    auto renderAudioSpan = [&](AudioPluginGraphEndpoint source, AudioPluginGraphEndpoint target, uint32_t busCount) {
        for (uint32_t bus = 0; bus < busCount; ++bus) {
            source.bus_index = target.bus_index = bus;
            renderConnection({fixedLinkId--, AudioPluginGraphBusType::Audio, source, target}, false);
        }
    };
    if (outputProcessing.implicit_audio_passthrough)
        renderAudioSpan(graphInput, outputChainInput, std::min(layout.audio_input_bus_count, layout.audio_output_bus_count));
    auto downstream = graphOutput;
    for (auto node = outputNodes.rbegin(); node != outputNodes.rend(); ++node) {
        AudioPluginGraphEndpoint upstream{AudioPluginGraphEndpointType::Plugin, *node};
        renderAudioSpan(upstream, downstream, layout.audio_output_bus_count);
        downstream = std::move(upstream);
    }

    ImNodes::MiniMap(0.18f, ImNodesMiniMapLocation_BottomRight);
    ImNodes::EndNodeEditor();

    int startPinId = 0;
    int endPinId = 0;
    if (ImNodes::IsLinkCreated(&startPinId, &endPinId)) {
        auto startIt = pins.find(startPinId);
        auto endIt = pins.find(endPinId);
        if (startIt != pins.end() && endIt != pins.end()) {
            auto source = startIt->second;
            auto target = endIt->second;
            if (source.is_input && !target.is_input)
                std::swap(source, target);
            if (!source.is_input && target.is_input && source.bus_type == target.bus_type) {
                // The first output processor's audio input is the editable graph output.
                if (!outputNodes.empty() && target.endpoint.node_id == outputNodes.front()) {
                    target.endpoint.type = graphOutput.type;
                    target.endpoint.node_id = graphOutput.node_id;
                }
                std::string error;
                const bool connected = uapmd_app::AppModel::instance().connectTrackGraph(
                    window.track_index,
                    AudioPluginGraphConnection{
                        .id = 0,
                        .bus_type = source.bus_type,
                        .source = source.endpoint,
                        .target = target.endpoint,
                    },
                    error);
                window.status_message = connected ? std::string{} : error;
            }
        }
    }

    int hoveredLinkId = 0;
    if (ImNodes::IsLinkHovered(&hoveredLinkId) && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        auto it = links.find(hoveredLinkId);
        if (it != links.end()) {
            std::string error;
            if (!uapmd_app::AppModel::instance().disconnectTrackGraphConnection(window.track_index, it->second, error))
                window.status_message = error;
            else
                window.status_message.clear();
            ImNodes::ClearLinkSelection(hoveredLinkId);
        }
    }

    int destroyedLinkId = 0;
    if (ImNodes::IsLinkDestroyed(&destroyedLinkId)) {
        auto it = links.find(destroyedLinkId);
        if (it != links.end()) {
            std::string error;
            if (!uapmd_app::AppModel::instance().disconnectTrackGraphConnection(window.track_index, it->second, error))
                window.status_message = error;
            else
                window.status_message.clear();
        }
    }

    ImNodes::EditorContextSet(nullptr);
    ImNodes::SetCurrentContext(nullptr);
}

}
