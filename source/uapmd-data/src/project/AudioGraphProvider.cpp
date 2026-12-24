#include "uapmd-data/uapmd-data.hpp"
#include "UapmdAudioPluginFullDAGraphData.hpp"
#include "UapmdProjectPluginListGraphData.hpp"

#include <choc/text/choc_JSON.h>
#include <fstream>
#include <optional>
#include <sstream>
#include <string_view>

using namespace uapmd;
using namespace uapmd_plugin_hosting;
using namespace uapmd_graph;

constexpr std::string_view kGraphInputNodeId = "graph:input";
constexpr std::string_view kGraphOutputNodeId = "graph:output";
constexpr std::string_view kImplicitTrackGainNodeId = "builtin:track_gain";

const char* graphEndpointTypeToString(AudioPluginGraphEndpointType type) {
    switch (type) {
        case AudioPluginGraphEndpointType::GraphInput:
            return "graph_input";
        case AudioPluginGraphEndpointType::GraphOutput:
            return "graph_output";
        case AudioPluginGraphEndpointType::Plugin:
        default:
            return "plugin";
    }
}

AudioPluginGraphEndpointType parseGraphEndpointType(std::string_view value) {
    if (value == "graph_input")
        return AudioPluginGraphEndpointType::GraphInput;
    if (value == "graph_output")
        return AudioPluginGraphEndpointType::GraphOutput;
    return AudioPluginGraphEndpointType::Plugin;
}

const char* graphBusTypeToString(AudioPluginGraphBusType type) {
    return type == AudioPluginGraphBusType::Event ? "event" : "audio";
}

AudioPluginGraphBusType parseGraphBusType(std::string_view value) {
    return value == "event" ? AudioPluginGraphBusType::Event : AudioPluginGraphBusType::Audio;
}

AudioPluginGraphEndpointType parseGraphEndpointTypeFromNodeId(std::string_view nodeId) {
    if (nodeId == kGraphInputNodeId)
        return AudioPluginGraphEndpointType::GraphInput;
    if (nodeId == kGraphOutputNodeId)
        return AudioPluginGraphEndpointType::GraphOutput;
    return AudioPluginGraphEndpointType::Plugin;
}

std::string defaultNodeIdForEndpointType(AudioPluginGraphEndpointType type) {
    switch (type) {
        case AudioPluginGraphEndpointType::GraphInput:
            return std::string(kGraphInputNodeId);
        case AudioPluginGraphEndpointType::GraphOutput:
            return std::string(kGraphOutputNodeId);
        case AudioPluginGraphEndpointType::Plugin:
        default:
            return {};
    }
}

std::optional<choc::value::Value> parseGraphJsonObject(const std::vector<uint8_t>& bytes) {
    if (bytes.empty())
        return std::nullopt;

    // A string, not a view: choc reads up to a terminating null.
    const std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    sequencer_detail::checkJsonText(text);
    auto root = choc::json::parse(text);
    if (!root.isObject())
        return std::nullopt;
    return root;
}

void writeGraphJsonObject(const choc::value::Value& object, std::vector<uint8_t>& bytes) {
    auto json = choc::json::toString(object, true);
    bytes.assign(json.begin(), json.end());
}

std::optional<AudioGraphScalarValue> parseScalarValue(const choc::value::ValueView& value) {
    if (value.isBool())
        return value.getBool();
    if (value.isInt32() || value.isInt64())
        return static_cast<int64_t>(value.get<int64_t>());
    if (value.isFloat32() || value.isFloat64())
        return value.get<double>();
    if (value.isString())
        return std::string(value.getString());
    return std::nullopt;
}

choc::value::Value toJsonScalarValue(const AudioGraphScalarValue& value) {
    return std::visit([](const auto& v) -> choc::value::Value {
        return choc::value::Value(v);
    }, value);
}

std::unordered_map<std::string, AudioGraphScalarValue> parseScalarMap(const choc::value::ValueView& object) {
    std::unordered_map<std::string, AudioGraphScalarValue> result;
    if (!object.isObject())
        return result;
    for (uint32_t i = 0; i < object.size(); ++i) {
        auto member = object[i];
        auto parsed = parseScalarValue(member);
        if (!parsed)
            continue;
        result.emplace(std::string(object.getObjectMemberAt(i).name), std::move(*parsed));
    }
    return result;
}

choc::value::Value toJsonScalarMap(
    const char* className,
    const std::unordered_map<std::string, AudioGraphScalarValue>& values) {
    auto object = choc::value::createObject(className);
    for (const auto& [key, value] : values)
        object.addMember(key, toJsonScalarValue(value));
    return object;
}

std::optional<AudioGraphNodeDescriptor> parseGenericNodeDescriptor(const choc::value::ValueView& nodeObj) {
    if (!nodeObj.isObject() || !nodeObj.hasObjectMember("node_id") || !nodeObj.hasObjectMember("type"))
        return std::nullopt;

    AudioGraphNodeDescriptor descriptor;
    descriptor.node_id = std::string(nodeObj["node_id"].getString());
    descriptor.node_type = std::string(nodeObj["type"].getString());
    if (nodeObj.hasObjectMember("display_name"))
        descriptor.display_name = std::string(nodeObj["display_name"].getString());
    if (nodeObj.hasObjectMember("options"))
        descriptor.options = parseScalarMap(nodeObj["options"]);
    if (nodeObj.hasObjectMember("parameters"))
        descriptor.parameters = parseScalarMap(nodeObj["parameters"]);
    if (nodeObj.hasObjectMember("metadata"))
        descriptor.metadata = parseScalarMap(nodeObj["metadata"]);
    if (nodeObj.hasObjectMember("plugin") && nodeObj["plugin"].isObject()) {
        AudioGraphPluginPayload payload;
        auto pluginObj = nodeObj["plugin"];
        if (pluginObj.hasObjectMember("format"))
            payload.format = std::string(pluginObj["format"].getString());
        if (pluginObj.hasObjectMember("plugin_id"))
            payload.plugin_id = std::string(pluginObj["plugin_id"].getString());
        if (pluginObj.hasObjectMember("state_file"))
            payload.state_file = std::string(pluginObj["state_file"].getString());
        descriptor.plugin = std::move(payload);
    }
    return descriptor;
}

choc::value::Value toJsonGenericNodeDescriptor(const AudioGraphNodeDescriptor& descriptor) {
    auto nodeObj = choc::value::createObject("AudioGraphNode");
    nodeObj.addMember("node_id", descriptor.node_id);
    nodeObj.addMember("type", descriptor.node_type);
    if (!descriptor.display_name.empty())
        nodeObj.addMember("display_name", descriptor.display_name);
    if (!descriptor.options.empty())
        nodeObj.addMember("options", toJsonScalarMap("Options", descriptor.options));
    if (!descriptor.parameters.empty())
        nodeObj.addMember("parameters", toJsonScalarMap("Parameters", descriptor.parameters));
    if (!descriptor.metadata.empty())
        nodeObj.addMember("metadata", toJsonScalarMap("Metadata", descriptor.metadata));
    if (descriptor.plugin) {
        auto pluginObj = choc::value::createObject("PluginPayload");
        if (!descriptor.plugin->format.empty())
            pluginObj.addMember("format", descriptor.plugin->format);
        if (!descriptor.plugin->plugin_id.empty())
            pluginObj.addMember("plugin_id", descriptor.plugin->plugin_id);
        if (!descriptor.plugin->state_file.empty())
            pluginObj.addMember("state_file", descriptor.plugin->state_file);
        nodeObj.addMember("plugin", pluginObj);
    }
    return nodeObj;
}

template <typename GraphT>
void parseGenericNodesPayload(const choc::value::ValueView& root, GraphT& graph) {
    graph.clearGenericNodes();
    if (!root.hasObjectMember("nodes") || !root["nodes"].isArray())
        return;
    for (const auto& nodeObj : root["nodes"]) {
        auto descriptor = parseGenericNodeDescriptor(nodeObj);
        if (descriptor)
            graph.addGenericNode(std::move(*descriptor));
    }
}

template <typename GraphT>
void serializeGenericNodesPayload(choc::value::Value& obj, GraphT& graph) {
    auto nodes = graph.genericNodes();
    if (nodes.empty())
        return;
    auto nodeArray = choc::value::createEmptyArray();
    for (const auto& node : nodes)
        nodeArray.addArrayElement(toJsonGenericNodeDescriptor(node));
    obj.addMember("nodes", nodeArray);
}

template <typename GraphDataType>
void populateProjectGraphGenericNodes(
    GraphDataType& graphData,
    AudioPluginGraph& runtimeGraph);

template <typename GraphT>
void parsePluginListPayload(const choc::value::ValueView& root, GraphT& graph) {
    graph.clearPlugins();
    graph.clearGenericNodes();

    if (root.hasObjectMember("graph_type"))
        graph.graphType(std::string(root["graph_type"].getString()));

    if (root.hasObjectMember("plugins") && root["plugins"].isArray()) {
        size_t pluginIndex = 0;
        for (const auto& pluginObj : root["plugins"]) {
            UapmdProjectPluginNodeData node;
            // Graphs written before node identity was persisted carry no
            // node_id, so mint the positional identifier the runtime would
            // have derived for a node in this slot.
            node.node_id = pluginObj.hasObjectMember("node_id")
                ? std::string(pluginObj["node_id"].getString())
                : "plugin:" + std::to_string(pluginIndex);
            ++pluginIndex;
            if (pluginObj.hasObjectMember("plugin_id"))
                node.plugin_id = std::string(pluginObj["plugin_id"].getString());
            if (pluginObj.hasObjectMember("format"))
                node.format = std::string(pluginObj["format"].getString());
            if (pluginObj.hasObjectMember("display_name"))
                node.display_name = std::string(pluginObj["display_name"].getString());
            if (pluginObj.hasObjectMember("state_file"))
                node.state_file = std::string(pluginObj["state_file"].getString());
            if (pluginObj.hasObjectMember("group_index"))
                node.group_index = pluginObj["group_index"].getWithDefault<int32_t>(-1);
            graph.addPlugin(std::move(node));
        }
    }

    parseGenericNodesPayload(root, graph);
}

template <typename GraphT>
choc::value::Value serializePluginListPayload(GraphT& graph) {
    auto obj = choc::value::createObject("UapmdPluginGraph");
    obj.addMember("graph_type", graph.graphType());

    auto plugins = graph.plugins();
    if (!plugins.empty()) {
        auto pluginsArray = choc::value::createEmptyArray();
        for (const auto& plugin : plugins) {
            auto pluginObj = choc::value::createObject("Plugin");
            if (!plugin.node_id.empty())
                pluginObj.addMember("node_id", plugin.node_id);
            pluginObj.addMember("plugin_id", plugin.plugin_id);
            pluginObj.addMember("format", plugin.format);
            pluginObj.addMember("display_name", plugin.display_name);
            pluginObj.addMember("state_file", plugin.state_file);
            pluginObj.addMember("group_index", static_cast<int64_t>(plugin.group_index));
            pluginsArray.addArrayElement(pluginObj);
        }
        obj.addMember("plugins", pluginsArray);
    }

    serializeGenericNodesPayload(obj, graph);

    return obj;
}

bool loadPluginListGraphJsonFile(UapmdProjectPluginListGraphData* graph, const std::vector<uint8_t>& bytes) {
    if (!graph)
        return false;
    auto root = parseGraphJsonObject(bytes);
    if (!root)
        return false;
    // A plugin list is a chain and has nowhere to put explicit edges. Loading
    // this anyway would report success and drop them, so refuse instead: it is
    // the loader's failure that tells the caller to try a provider that can
    // represent this graph.
    if (root->hasObjectMember("connections")
        && (*root)["connections"].isArray()
        && (*root)["connections"].size() > 0)
        return false;
    if (root->hasObjectMember("properties") && (*root)["properties"].isObject()) {
        std::map<std::string, std::string> properties;
        auto propertiesObj = (*root)["properties"];
        for (uint32_t i = 0; i < propertiesObj.size(); ++i) {
            auto member = propertiesObj[i];
            if (!member.isString())
                continue;
            properties.emplace(std::string(propertiesObj.getObjectMemberAt(i).name), std::string(member.getString()));
        }
        graph->properties(std::move(properties));
    } else
        graph->properties({});
    parsePluginListPayload(*root, *graph);
    return true;
}

bool savePluginListGraphJsonFile(UapmdProjectPluginListGraphData* graph, std::vector<uint8_t>& bytes) {
    if (!graph)
        return false;
    auto obj = serializePluginListPayload(*graph);
    auto properties = graph->properties();
    if (!properties.empty()) {
        auto propertiesObj = choc::value::createObject("GraphProperties");
        for (const auto& [key, value] : properties)
            propertiesObj.addMember(key, value);
        obj.addMember("properties", propertiesObj);
    }
    writeGraphJsonObject(obj, bytes);
    return true;
}

bool loadFullDAGGraphJsonFile(UapmdAudioPluginFullDAGraphData* graph, const std::vector<uint8_t>& bytes) {
    if (!graph)
        return false;
    auto root = parseGraphJsonObject(bytes);
    if (!root)
        return false;

    parsePluginListPayload(*root, *graph);
    graph->clearConnections();
    if (root->hasObjectMember("properties") && (*root)["properties"].isObject()) {
        std::map<std::string, std::string> properties;
        auto propertiesObj = (*root)["properties"];
        for (uint32_t i = 0; i < propertiesObj.size(); ++i) {
            auto member = propertiesObj[i];
            if (!member.isString())
                continue;
            properties.emplace(std::string(propertiesObj.getObjectMemberAt(i).name), std::string(member.getString()));
        }
        graph->properties(std::move(properties));
    } else
        graph->properties({});

    if (root->hasObjectMember("connections") && (*root)["connections"].isArray()) {
        for (const auto& connectionObj : (*root)["connections"]) {
            UapmdProjectPluginGraphConnectionData connection;
            if (connectionObj.hasObjectMember("id"))
                connection.id = connectionObj["id"].getWithDefault<int64_t>(0);
            if (connectionObj.hasObjectMember("bus_type"))
                connection.bus_type = parseGraphBusType(connectionObj["bus_type"].getString());
            if (connectionObj.hasObjectMember("source") && connectionObj["source"].isObject()) {
                auto endpointObj = connectionObj["source"];
                if (endpointObj.hasObjectMember("type"))
                    connection.source.type = parseGraphEndpointType(endpointObj["type"].getString());
                if (endpointObj.hasObjectMember("node_id"))
                    connection.source.node_id = std::string(endpointObj["node_id"].getString());
                if (!endpointObj.hasObjectMember("type") && !connection.source.node_id.empty())
                    connection.source.type = parseGraphEndpointTypeFromNodeId(connection.source.node_id);
                if (endpointObj.hasObjectMember("plugin_index"))
                    connection.source.plugin_index = endpointObj["plugin_index"].getWithDefault<int32_t>(-1);
                if (endpointObj.hasObjectMember("bus_index"))
                    connection.source.bus_index = endpointObj["bus_index"].getWithDefault<uint32_t>(0);
            }
            if (connectionObj.hasObjectMember("target") && connectionObj["target"].isObject()) {
                auto endpointObj = connectionObj["target"];
                if (endpointObj.hasObjectMember("type"))
                    connection.target.type = parseGraphEndpointType(endpointObj["type"].getString());
                if (endpointObj.hasObjectMember("node_id"))
                    connection.target.node_id = std::string(endpointObj["node_id"].getString());
                if (!endpointObj.hasObjectMember("type") && !connection.target.node_id.empty())
                    connection.target.type = parseGraphEndpointTypeFromNodeId(connection.target.node_id);
                if (endpointObj.hasObjectMember("plugin_index"))
                    connection.target.plugin_index = endpointObj["plugin_index"].getWithDefault<int32_t>(-1);
                if (endpointObj.hasObjectMember("bus_index"))
                    connection.target.bus_index = endpointObj["bus_index"].getWithDefault<uint32_t>(0);
            }
            graph->addConnection(std::move(connection));
        }
    }

    return true;
}

bool saveFullDAGGraphJsonFile(UapmdAudioPluginFullDAGraphData* graph, std::vector<uint8_t>& bytes) {
    if (!graph)
        return false;

    auto obj = serializePluginListPayload(*graph);
    auto properties = graph->properties();
    if (!properties.empty()) {
        auto propertiesObj = choc::value::createObject("GraphProperties");
        for (const auto& [key, value] : properties)
            propertiesObj.addMember(key, value);
        obj.addMember("properties", propertiesObj);
    }
    auto connections = graph->connections();
    if (!connections.empty()) {
        auto connectionArray = choc::value::createEmptyArray();
        for (const auto& connection : connections) {
            auto connectionObj = choc::value::createObject("Connection");
            connectionObj.addMember("id", connection.id);
            connectionObj.addMember("bus_type", graphBusTypeToString(connection.bus_type));

            auto sourceObj = choc::value::createObject("Endpoint");
            sourceObj.addMember("type", graphEndpointTypeToString(connection.source.type));
            sourceObj.addMember("bus_index", static_cast<int64_t>(connection.source.bus_index));
            if (!connection.source.node_id.empty())
                sourceObj.addMember("node_id", connection.source.node_id);
            connectionObj.addMember("source", sourceObj);

            auto targetObj = choc::value::createObject("Endpoint");
            targetObj.addMember("type", graphEndpointTypeToString(connection.target.type));
            targetObj.addMember("bus_index", static_cast<int64_t>(connection.target.bus_index));
            if (!connection.target.node_id.empty())
                targetObj.addMember("node_id", connection.target.node_id);
            connectionObj.addMember("target", targetObj);

            connectionArray.addArrayElement(connectionObj);
        }
        obj.addMember("connections", connectionArray);
    }

    writeGraphJsonObject(obj, bytes);
    return true;
}

class SimpleLinearAudioGraphProvider final : public AudioGraphProvider {
public:
    const std::string& id() const override { return id_; }
    const std::string& label() const override { return label_; }
    bool supportsConnectionEditing() const override { return false; }

    std::unique_ptr<AudioPluginGraph> createGraph(size_t eventBufferSizeInBytes) const override {
        return AudioPluginGraph::create(eventBufferSizeInBytes, id_);
    }

    bool deserializeRuntimeGraph(
        UapmdProjectPluginGraphData* data,
        AudioPluginGraph& graph,
        const std::vector<int32_t>& orderedInstanceIds) const override {
        auto built = UapmdPluginGraphBuilder::build(data, graph, orderedInstanceIds);
        if (built && data)
            graph.loadFrom(data->properties());
        return built;
    }

    bool loadProjectGraph(
        UapmdProjectPluginGraphData* data,
        const std::vector<uint8_t>& bytes) const override {
        return loadPluginListGraphJsonFile(dynamic_cast<UapmdProjectPluginListGraphData*>(data), bytes);
    }

    std::vector<UapmdProjectPluginNodeData> getPluginNodeDataListFrom(
        UapmdProjectPluginGraphData* data) const override {
        auto* pluginListGraph = dynamic_cast<UapmdProjectPluginListGraphData*>(data);
        return pluginListGraph ? pluginListGraph->plugins() : std::vector<UapmdProjectPluginNodeData>{};
    }

    void serializeRuntimeGraph(
        UapmdProjectPluginGraphData* graphData,
        AudioPluginGraph& runtimeGraph,
        const std::unordered_map<int32_t, int32_t>& instanceToIndex) const override {
        auto* pluginListGraph = dynamic_cast<UapmdProjectPluginListGraphData*>(graphData);
        if (!pluginListGraph)
            return;
        (void) instanceToIndex;
        populateProjectGraphGenericNodes(*pluginListGraph, runtimeGraph);
        auto properties = pluginListGraph->properties();
        runtimeGraph.saveTo(properties);
        pluginListGraph->properties(std::move(properties));
    }

    bool saveProjectGraph(
        UapmdProjectPluginGraphData* graphData,
        std::vector<uint8_t>& bytes) const override {
        return savePluginListGraphJsonFile(dynamic_cast<UapmdProjectPluginListGraphData*>(graphData), bytes);
    }

private:
    std::string id_{};
    std::string label_{"Simple Linear"};
};

class FullDAGAudioGraphProvider final : public AudioGraphProvider {
public:
    const std::string& id() const override { return id_; }
    const std::string& label() const override { return label_; }
    bool supportsConnectionEditing() const override { return true; }

    std::unique_ptr<AudioPluginGraph> createGraph(size_t eventBufferSizeInBytes) const override {
        return std::unique_ptr<AudioPluginGraph>(
            AudioPluginFullDAGraph::create(eventBufferSizeInBytes, id_).release());
    }

    bool deserializeRuntimeGraph(
        UapmdProjectPluginGraphData* data,
        AudioPluginGraph& graph,
        const std::vector<int32_t>& orderedInstanceIds) const override {
        auto built = UapmdAudioPluginFullDAGraphBuilder::build(data, graph, orderedInstanceIds);
        if (built && data)
            graph.loadFrom(data->properties());
        return built;
    }

    bool loadProjectGraph(
        UapmdProjectPluginGraphData* data,
        const std::vector<uint8_t>& bytes) const override {
        return loadFullDAGGraphJsonFile(dynamic_cast<UapmdAudioPluginFullDAGraphData*>(data), bytes);
    }

    std::vector<UapmdProjectPluginNodeData> getPluginNodeDataListFrom(
        UapmdProjectPluginGraphData* data) const override {
        auto* dagData = dynamic_cast<UapmdAudioPluginFullDAGraphData*>(data);
        return dagData ? dagData->plugins() : std::vector<UapmdProjectPluginNodeData>{};
    }

    void serializeRuntimeGraph(
        UapmdProjectPluginGraphData* graphData,
        AudioPluginGraph& runtimeGraph,
        const std::unordered_map<int32_t, int32_t>& instanceToIndex) const override {
        auto* dagData = dynamic_cast<UapmdAudioPluginFullDAGraphData*>(graphData);
        if (!dagData)
            return;

        auto* edges = runtimeGraph.getExtension<GraphConnectionExtension>();
        if (!edges)
            return;

        dagData->clearConnections();
        populateProjectGraphGenericNodes(*dagData, runtimeGraph);
        auto properties = dagData->properties();
        runtimeGraph.saveTo(properties);
        dagData->properties(std::move(properties));

        for (const auto& connection : edges->connections()) {
            auto toProjectEndpoint = [&](const AudioPluginGraphEndpoint& endpoint)
                -> std::optional<UapmdProjectPluginGraphEndpointData> {
                UapmdProjectPluginGraphEndpointData result;
                result.type = endpoint.type;
                result.bus_index = endpoint.bus_index;
                result.node_id = endpoint.node_id;
                if (endpoint.type == AudioPluginGraphEndpointType::Plugin) {
                    if (result.node_id.empty()) {
                        auto* node = runtimeGraph.getPluginNode(endpoint.instance_id);
                        if (!node)
                            return std::nullopt;
                        result.node_id = node->nodeId();
                    }
                    if (auto* pluginNode = dynamic_cast<AudioPluginNode*>(runtimeGraph.getNode(result.node_id))) {
                        auto it = instanceToIndex.find(pluginNode->instanceId());
                        if (it != instanceToIndex.end())
                            result.plugin_index = it->second;
                    }
                } else {
                    result.node_id = defaultNodeIdForEndpointType(endpoint.type);
                }
                return result;
            };

            auto source = toProjectEndpoint(connection.source);
            auto target = toProjectEndpoint(connection.target);
            if (!source || !target)
                continue;

            dagData->addConnection(UapmdProjectPluginGraphConnectionData{
                .id = connection.id,
                .bus_type = connection.bus_type,
                .source = *source,
                .target = *target,
            });
        }
    }

    bool saveProjectGraph(
        UapmdProjectPluginGraphData* graphData,
        std::vector<uint8_t>& bytes) const override {
        return saveFullDAGGraphJsonFile(dynamic_cast<UapmdAudioPluginFullDAGraphData*>(graphData), bytes);
    }

private:
    std::string id_{"urn:uapmd-graph:common/graph/dag/v1"};
    std::string label_{"Full DAG"};
};

template <typename GraphDataType>
void populateProjectGraphPlugins(
    GraphDataType& graphData,
    const std::vector<int32_t>& orderedInstanceIds,
    AudioPluginGraph& runtimeGraph,
    const std::function<AudioPluginInstanceAPI*(int32_t instanceId)>& resolveInstance,
    const AudioGraphProvider::PluginStateFileCallback& pluginStateFileCallback,
    const std::function<uint8_t(int32_t instanceId)>& resolveGroup,
    std::unordered_map<int32_t, int32_t>& instanceToIndex)
{
    graphData.clearPlugins();

    size_t pluginIndex = 0;
    for (int32_t instanceId : orderedInstanceIds) {
        if (instanceId < 0)
            continue;

        AudioPluginInstanceAPI* instance = nullptr;
        if (auto* node = runtimeGraph.getPluginNode(instanceId))
            instance = node->instance();
        if (!instance && resolveInstance)
            instance = resolveInstance(instanceId);
        if (!instance)
            continue;

        UapmdProjectPluginNodeData nodeData;
        // Record the node's runtime identity so that reloading restores the
        // same one rather than deriving a fresh one from the new instance id.
        if (auto* pluginNode = runtimeGraph.getPluginNode(instanceId))
            nodeData.node_id = pluginNode->nodeId();
        nodeData.plugin_id = instance->pluginId();
        nodeData.format = instance->formatName();
        nodeData.display_name = instance->displayName();
        if (const auto group = resolveGroup ? resolveGroup(instanceId) : uint8_t{0xFF}; group <= 15)
            nodeData.group_index = group;
        graphData.addPlugin(std::move(nodeData));

        auto nodeIndex = graphData.plugins().size() - 1;
        instanceToIndex[instanceId] = static_cast<int32_t>(nodeIndex);
        if (pluginStateFileCallback) {
            pluginStateFileCallback(instanceId, pluginIndex, instance,
                [&graphData, nodeIndex](const std::string& relativePath) {
                    auto nodes = graphData.plugins();
                    if (nodeIndex >= nodes.size())
                        return;
                    nodes[nodeIndex].state_file = relativePath;
                    graphData.setPlugins(std::move(nodes));
                });
        }
        ++pluginIndex;
    }
}

template <typename GraphDataType>
void populateProjectGraphGenericNodes(
    GraphDataType& graphData,
    AudioPluginGraph& runtimeGraph)
{
    graphData.clearGenericNodes();
    for (const auto& [nodeId, node] : runtimeGraph.nodes()) {
        if (!node || dynamic_cast<AudioPluginNode*>(node) != nullptr)
            continue;
        if (nodeId == kImplicitTrackGainNodeId)
            continue;

        AudioGraphNodeDescriptor descriptor;
        descriptor.node_id = node->nodeId();
        descriptor.node_type = node->nodeType();
        descriptor.display_name = node->displayName();

        if (auto* gainNode = dynamic_cast<webaudio_compat::GainNode*>(node))
            descriptor.parameters.emplace("gain", gainNode->gain());

        graphData.addGenericNode(std::move(descriptor));
    }
}

std::unique_ptr<UapmdProjectPluginGraphData> createProjectGraphDataForProvider(
    const AudioGraphProvider& provider)
{
    if (dynamic_cast<const FullDAGAudioGraphProvider*>(&provider)) {
        auto graphData = UapmdAudioPluginFullDAGraphData::create();
        graphData->graphType(provider.id());
        return graphData;
    }

    auto graphData = UapmdProjectPluginListGraphData::create();
    graphData->graphType(provider.id());
    return graphData;
}

namespace uapmd {

std::unique_ptr<UapmdProjectPluginGraphData> createSerializedProjectGraph(
    const AudioGraphProvider& provider,
    const std::vector<int32_t>& orderedInstanceIds,
    AudioPluginGraph& runtimeGraph,
    const std::function<AudioPluginInstanceAPI*(int32_t instanceId)>& resolveInstance,
    const AudioGraphProvider::PluginStateFileCallback& pluginStateFileCallback,
    const std::function<uint8_t(int32_t instanceId)>& resolveGroup)
{
    auto graphData = createProjectGraphDataForProvider(provider);
    if (!graphData)
        return {};

    std::unordered_map<int32_t, int32_t> instanceToIndex;
    if (auto* pluginListGraph = dynamic_cast<UapmdProjectPluginListGraphData*>(graphData.get())) {
        populateProjectGraphPlugins(
            *pluginListGraph,
            orderedInstanceIds,
            runtimeGraph,
            resolveInstance,
            pluginStateFileCallback,
            resolveGroup,
            instanceToIndex);
    } else if (auto* dagGraph = dynamic_cast<UapmdAudioPluginFullDAGraphData*>(graphData.get())) {
        dagGraph->clearConnections();
        populateProjectGraphPlugins(
            *dagGraph,
            orderedInstanceIds,
            runtimeGraph,
            resolveInstance,
            pluginStateFileCallback,
            resolveGroup,
            instanceToIndex);
    }

    provider.serializeRuntimeGraph(graphData.get(), runtimeGraph, instanceToIndex);
    return graphData;
}

std::unique_ptr<UapmdProjectPluginGraphData> loadSerializedProjectGraph(
    const AudioGraphProvider& provider,
    UapmdProjectPluginGraphData& metadata,
    const std::vector<uint8_t>& bytes)
{
    auto graphData = createProjectGraphDataForProvider(provider);
    if (!graphData)
        return {};

    graphData->graphType(metadata.graphType());
    graphData->externalFile(metadata.externalFile());
    if (!provider.loadProjectGraph(graphData.get(), bytes))
        return {};
    return graphData;
}

AudioGraphProviderRegistry AudioGraphProviderRegistry::create() {
    AudioGraphProviderRegistry registry;
    registry.add(std::make_unique<FullDAGAudioGraphProvider>());
    registry.add(std::make_unique<SimpleLinearAudioGraphProvider>());
    return registry;
}

AudioGraphProvider* AudioGraphProviderRegistry::add(std::unique_ptr<AudioGraphProvider> provider) {
    if (!provider)
        return nullptr;
    auto* raw = provider.get();
    providers_.push_back(std::move(provider));
    return raw;
}

bool AudioGraphProviderRegistry::remove(AudioGraphProvider* provider) {
    if (!provider)
        return false;
    auto before = providers_.size();
    std::erase_if(providers_, [&](const auto& item) {
        return item.get() == provider;
    });
    return providers_.size() != before;
}

void AudioGraphProviderRegistry::clear() {
    providers_.clear();
}

const AudioGraphProvider* AudioGraphProviderRegistry::get(const std::string& graphTypeId) const {
    // Exact match only. An unrecognised graph type must not quietly resolve to
    // the simple linear provider: that would load a richer graph as a lesser
    // one and drop what it could not represent on the next save. The empty id
    // is the simple linear provider's own id, so `get("")` still matches here.
    auto it = std::ranges::find_if(providers_, [&](const auto& provider) {
        return provider && provider->id() == graphTypeId;
    });
    return it != providers_.end() ? it->get() : nullptr;
}

const AudioGraphProvider* AudioGraphProviderRegistry::get(const AudioPluginGraph& graph) const {
    if (!graph.providerId().empty())
        return get(graph.providerId());

    // A graph with no stamped provider id was built directly rather than
    // through a provider. Infer from its capabilities so that such a graph is
    // not saved as something less than it is.
    if (graph.getExtension<GraphConnectionExtension>() != nullptr)
        return findConnectionEditingProvider();

    return get(graph.providerId());
}

const AudioGraphProvider* AudioGraphProviderRegistry::findConnectionEditingProvider() const {
    auto it = std::ranges::find_if(providers_, [](const auto& provider) {
        return provider && provider->supportsConnectionEditing();
    });
    return it != providers_.end() ? it->get() : nullptr;
}

LoadedProjectGraph AudioGraphProviderRegistry::loadWithAnyProvider(
    UapmdProjectPluginGraphData& metadata,
    const std::vector<uint8_t>& bytes) const {
    auto attempt = [&](const AudioGraphProvider* provider) -> LoadedProjectGraph {
        if (!provider)
            return {};
        try {
            auto data = loadSerializedProjectGraph(*provider, metadata, bytes);
            if (!data)
                return {};
            return {provider, std::move(data)};
        } catch (const std::exception& e) {
            return {.error = e.what()};
        }
    };

    // The recorded graph type is the first thing to try, so that a graph
    // reopened by the provider that wrote it takes the same path it always has.
    const auto* preferred = get(metadata.graphType());
    if (auto loaded = attempt(preferred); loaded.provider || !loaded.error.empty())
        return loaded;

    for (const auto& provider : providers_) {
        if (provider.get() == preferred)
            continue;
        if (auto loaded = attempt(provider.get()); loaded.provider)
            return loaded;
    }
    return {};
}

std::unique_ptr<AudioPluginGraph> AudioGraphProviderRegistry::createGraph(
    const std::string& graphTypeId,
    size_t eventBufferSizeInBytes) const {
    auto* provider = get(graphTypeId);
    return provider ? provider->createGraph(eventBufferSizeInBytes) : nullptr;
}

} // namespace uapmd
