#include "RestArtEngine/Assets/AssetLibrary.h"
#include "AssetSerialization.h"

#include <string_view>

namespace rae::assets {
namespace {
constexpr std::array<std::string_view, 10> OpNames{
    "scalar", "color", "uv", "textureSample", "add", "multiply", "lerp", "saturate", "channel", "customHlsl"
};

bool validTexturePath(std::string_view path) {
    // Empty is the unbound white sample. Validate the same portable spelling
    // on every host, even if the image is currently missing on disk.
    if (path.empty()) return true;
    if (path.find_first_of("\\:") != path.npos ||
        std::any_of(path.begin(), path.end(), [](unsigned char c) { return c < 32; })) return false;
    for (;;) {
        const auto separator = path.find('/');
        const auto component = path.substr(0, separator);
        if (component.empty() || component.back() == '.' || component.back() == ' ') return false;
        if (separator == path.npos) return true;
        path.remove_prefix(separator + 1);
    }
}

int graphInteger(const detail::Json& value, int minimum, int maximum) {
    if (!value.is_number_integer() ||
        (value.is_number_unsigned() && value.get<std::uint64_t>() > static_cast<unsigned>(maximum)))
        throw std::runtime_error("Expected an integer in the material graph's supported range.");
    const auto number = value.get<std::int64_t>();
    if (number < minimum || number > maximum)
        throw std::runtime_error("Material graph integer is outside its supported range.");
    return static_cast<int>(number);
}
} // namespace

bool validateMaterialGraph(const MaterialGraph& graph, std::string& error) {
    error.clear();
    if (graph.nodes.size() > MaxMaterialNodes) {
        error = "Material graph exceeds the node limit of " + std::to_string(MaxMaterialNodes) + ".";
        return false;
    }
    const int count = static_cast<int>(graph.nodes.size());
    for (int output : {graph.baseColor, graph.roughness, graph.metallic}) {
        if (output < -1 || output >= count) {
            error = "Material graph output must be disconnected or refer to an existing node.";
            return false;
        }
    }
    std::size_t textureCount = 0;
    for (int index = 0; index < count; ++index) {
        const auto& n = graph.nodes[index];
        const auto fail = [&](const std::string& reason) {
            error = "Material node " + std::to_string(index + 1) + ": " + reason;
            return false;
        };
        if (static_cast<std::size_t>(n.op) >= OpNames.size()) return fail("Unknown operation.");
        if (n.uvSet >= MaxMeshUvChannels) return fail("UV set must be between 0 and 3.");
        if (n.channel > 3) return fail("Select an RGBA channel between 0 and 3.");
        if (n.code.size() > MaxMaterialHlslBytes || n.code.find('\0') != std::string::npos)
            return fail("HLSL source must fit in 16 KiB and contain no NUL bytes.");
        if (n.op == MaterialOp::CustomHlsl && n.code.find_first_not_of(" \t\r\n") == std::string::npos)
            return fail("Enter an HLSL function body.");
        for (float component : n.value)
            if (!std::isfinite(component)) return fail("Input values must be finite.");
        for (int source : {n.a, n.b, n.c})
            if (source < -1 || source >= index) return fail("Inputs must reference earlier nodes.");
        if (n.op == MaterialOp::TextureSample) {
            if (++textureCount > MaxMaterialTextures) return fail("Too many texture samples.");
            if (!validTexturePath(n.texture)) return fail("Use an image path relative to Content with '/' separators.");
        }
        if ((n.op == MaterialOp::Add || n.op == MaterialOp::Multiply || n.op == MaterialOp::Lerp) &&
            (n.a < 0 || n.b < 0)) return fail("Connect inputs A and B.");
        if (n.op == MaterialOp::Lerp && n.c < 0) return fail("Connect the blend factor.");
        if ((n.op == MaterialOp::Saturate || n.op == MaterialOp::Channel) && n.a < 0) return fail("Connect input A.");
    }
    return true;
}

namespace detail {
Json materialGraphJson(const MaterialGraph& graph) {
    std::string error;
    if (!validateMaterialGraph(graph, error)) throw std::runtime_error(error);
    Json nodes = Json::array();
    for (const auto& node : graph.nodes) {
        nodes.push_back({{"op", OpNames[static_cast<std::size_t>(node.op)]}, {"name", node.name},
            {"value", node.value}, {"a", node.a}, {"b", node.b}, {"c", node.c},
            {"uvSet", node.uvSet}, {"texture", node.texture}, {"srgb", node.srgb}, {"channel", node.channel}});
        if (!node.code.empty()) nodes.back()["code"] = node.code;
    }
    return {{"version", 1}, {"nodes", std::move(nodes)}, {"outputs", {
        {"baseColor", graph.baseColor}, {"roughness", graph.roughness}, {"metallic", graph.metallic}}}};
}

MaterialGraph readMaterialGraph(const Json& json) {
    if (!json.at("version").is_number_integer() || json.at("version") != 1)
        throw std::runtime_error("Unsupported material graph version.");
    const auto& nodes = json.at("nodes");
    if (!nodes.is_array() || nodes.size() > MaxMaterialNodes)
        throw std::runtime_error("Material graph nodes must be an array within the supported node limit.");
    MaterialGraph graph;
    graph.nodes.reserve(nodes.size());
    for (const auto& source : nodes) {
        MaterialNode n;
        const auto& op = source.at("op").get_ref<const std::string&>();
        const auto found = std::find(OpNames.begin(), OpNames.end(), op);
        if (found == OpNames.end()) throw std::runtime_error("Unknown material graph operation: " + op);
        n.op = static_cast<MaterialOp>(found - OpNames.begin());
        n.name = source.value("name", std::string{});
        if (source.contains("value")) {
            const auto& value = source.at("value");
            if (!value.is_array() || value.size() != n.value.size())
                throw std::runtime_error("A material node value must contain four numbers.");
            for (std::size_t i = 0; i < n.value.size(); ++i) {
                if (!value[i].is_number()) throw std::runtime_error("Material node component must be a number.");
                n.value[i] = value[i].get<float>();
            }
        }
        constexpr int maxIndex = static_cast<int>(MaxMaterialNodes) - 1;
        if (source.contains("a")) n.a = graphInteger(source.at("a"), -1, maxIndex);
        if (source.contains("b")) n.b = graphInteger(source.at("b"), -1, maxIndex);
        if (source.contains("c")) n.c = graphInteger(source.at("c"), -1, maxIndex);
        if (source.contains("uvSet"))
            n.uvSet = static_cast<unsigned>(graphInteger(source.at("uvSet"), 0, static_cast<int>(MaxMeshUvChannels) - 1));
        n.texture = source.value("texture", std::string{});
        n.srgb = source.value("srgb", true);
        if (source.contains("channel")) n.channel = static_cast<unsigned>(graphInteger(source.at("channel"), 0, 3));
        n.code = source.value("code", std::string{});
        graph.nodes.push_back(std::move(n));
    }
    const auto& outputs = json.at("outputs");
    const int highest = static_cast<int>(MaxMaterialNodes) - 1;
    graph.baseColor = graphInteger(outputs.at("baseColor"), -1, highest);
    graph.roughness = graphInteger(outputs.at("roughness"), -1, highest);
    graph.metallic = graphInteger(outputs.at("metallic"), -1, highest);
    return graph;
}
} // namespace detail
} // namespace rae::assets
