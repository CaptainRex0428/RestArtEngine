#include "RestArtEngine/Assets/AssetLibrary.h"
#include "AssetSerialization.h"

#include <string_view>

namespace rae::assets {
namespace {
constexpr std::array<std::string_view, 10> OpNames{
    "scalar", "color", "uv", "textureSample", "add", "multiply", "lerp", "saturate", "channel", "customHlsl"
};
constexpr std::array<std::string_view, 4> InputTypes{"float", "float2", "float3", "float4"};

bool asciiIdentifierStart(char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
}

bool reservedInputName(std::string_view name) {
    // In addition to shader language keywords, the three original names
    // are in scope even when an alias is present.
    constexpr std::string_view keywords =
        " A B C asm asm_fragment auto break Buffer ByteAddressBuffer case cbuffer centroid class column_major "
        "compile compile_fragment CompileShader const const_cast continue default discard do double dynamic_cast "
        "else enum explicit export extern false for friend fxgroup geometryshader groupshared half if in inline inout "
        "inputpatch int interface line lineadj linear LineStream long matrix namespace nointerpolation noperspective "
        "NULL operator out OutputPatch packoffset pass pixelfragment pixelshader point PointStream precise private "
        "protected public register reinterpret_cast return row_major RWBuffer RWByteAddressBuffer RWStructuredBuffer "
        "RWTexture1D RWTexture1DArray RWTexture2D RWTexture2DArray RWTexture3D sample sampler sampler_state "
        "SamplerState SamplerComparisonState shared short signed snorm stateblock stateblock_state static static_cast "
        "string struct StructuredBuffer switch tbuffer technique technique10 technique11 template texture Texture1D "
        "Texture1DArray Texture2D Texture2DArray Texture2DMS Texture2DMSArray Texture3D TextureCube TextureCubeArray "
        "this triangle triangleadj TriangleStream true typedef typename union unorm unsigned using vector "
        "vertexfragment vertexshader virtual void volatile while AppendStructuredBuffer ConsumeStructuredBuffer "
        "InputPatch RayDesc RayQuery RaytracingAccelerationStructure Surface ";
    for (auto pos = keywords.find(name); pos != keywords.npos; pos = keywords.find(name, pos + 1)) {
        const auto end = pos + name.size();
        if (pos > 0 && end < keywords.size() && keywords[pos - 1] == ' ' && keywords[end] == ' ') return true;
    }
    constexpr std::string_view scalarTypes[]{
        "bool", "int", "uint", "dword", "half", "float", "double", "min10float",
        "min16float", "min12int", "min16int", "min16uint", "float16_t", "int16_t", "uint16_t", "int64_t", "uint64_t"
    };
    const auto digit = [](char ch) { return ch >= '1' && ch <= '4'; };
    for (const auto base : scalarTypes) {
        if (!name.starts_with(base)) continue;
        const auto suffix = name.substr(base.size());
        if (suffix.empty() || (suffix.size() == 1 && digit(suffix[0])) ||
            (suffix.size() == 3 && digit(suffix[0]) && suffix[1] == 'x' && digit(suffix[2]))) return true;
    }
    return false;
}

bool validInputName(std::string_view name) {
    if (name.empty() || name.size() > MaxMaterialInputNameBytes || !asciiIdentifierStart(name.front())) return false;
    return std::all_of(name.begin() + 1, name.end(), [](char ch) {
        return asciiIdentifierStart(ch) || (ch >= '0' && ch <= '9');
    });
}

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

std::string_view materialInputTypeName(MaterialInputType type) {
    const auto index = static_cast<std::size_t>(type);
    return index < InputTypes.size() ? InputTypes[index] : std::string_view{};
}

std::string materialHlslBody(const MaterialNode& node) {
    std::string source;
    constexpr std::array<std::string_view, 4> swizzles{".x", ".xy", ".xyz", ""};
    for (std::size_t i = 0; i < node.inputs.size(); ++i) {
        const auto& input = node.inputs[i];
        if (input.name.empty()) continue;
        source += materialInputTypeName(input.type);
        source += ' ';
        source += input.name;
        source += " = ";
        source += "ABC"[i];
        source += swizzles.at(static_cast<std::size_t>(input.type));
        source += ";\n";
    }
    if (!source.empty()) source += "#line 1\n";
    source += node.code;
    return source;
}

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
        const decltype(n.inputs) noInputs{};
        if (n.op != MaterialOp::CustomHlsl && n.inputs != noInputs)
            return fail("HLSL input declarations require a Custom HLSL node.");
        for (std::size_t slot = 0; n.op == MaterialOp::CustomHlsl && slot < n.inputs.size(); ++slot) {
            const auto& input = n.inputs[slot];
            const std::string label = "Input " + std::string(1, "ABC"[slot]) + ": ";
            if (materialInputTypeName(input.type).empty()) return fail(label + "Select float, float2, float3 or float4.");
            for (float component : input.value)
                if (!std::isfinite(component)) return fail(label + "Default values must be finite.");
            if (input.name.empty()) continue;
            if (!validInputName(input.name))
                return fail(label + "Use a code name of up to 64 ASCII letters, digits or underscores, starting with a letter or underscore.");
            if (reservedInputName(input.name))
                return fail(label + "'" + input.name + "' is reserved by HLSL or the material graph.");
            for (std::size_t previous = 0; previous < slot; ++previous)
                if (n.inputs[previous].name == input.name)
                    return fail(label + "'" + input.name + "' already names another input.");
        }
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
    int version = 1;
    for (const auto& node : graph.nodes) {
        nodes.push_back({{"op", OpNames[static_cast<std::size_t>(node.op)]}, {"name", node.name},
            {"value", node.value}, {"a", node.a}, {"b", node.b}, {"c", node.c},
            {"uvSet", node.uvSet}, {"texture", node.texture}, {"srgb", node.srgb}, {"channel", node.channel}});
        auto& saved = nodes.back();
        if (!node.code.empty()) saved["code"] = node.code;
        const decltype(node.inputs) noInputs{};
        if (node.inputs != noInputs) {
            version = 2;
            auto& inputs = saved["inputs"] = Json::array();
            for (const auto& input : node.inputs)
                inputs.push_back({{"name", input.name}, {"type", materialInputTypeName(input.type)}, {"value", input.value}});
        }
    }
    return {{"version", version}, {"nodes", std::move(nodes)}, {"outputs", {
        {"baseColor", graph.baseColor}, {"roughness", graph.roughness}, {"metallic", graph.metallic}}}};
}

MaterialGraph readMaterialGraph(const Json& json) {
    const auto& version = json.at("version");
    if (!version.is_number_integer() || (version != 1 && version != 2))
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
        if (source.contains("inputs")) {
            if (version != 2) throw std::runtime_error("Custom HLSL input declarations require graph version 2.");
            const auto& inputs = source.at("inputs");
            if (!inputs.is_array() || inputs.size() != n.inputs.size())
                throw std::runtime_error("Custom HLSL inputs must be an array for A, B and C.");
            for (std::size_t slot = 0; slot < n.inputs.size(); ++slot) {
                const auto& saved = inputs.at(slot);
                auto& input = n.inputs[slot];
                input.name = saved.at("name").get<std::string>();
                const auto& type = saved.at("type").get_ref<const std::string&>();
                const auto foundType = std::find(InputTypes.begin(), InputTypes.end(), type);
                if (foundType == InputTypes.end()) throw std::runtime_error("Unknown Custom HLSL input type: " + type);
                input.type = static_cast<MaterialInputType>(foundType - InputTypes.begin());
                const auto& value = saved.at("value");
                if (!value.is_array() || value.size() != input.value.size())
                    throw std::runtime_error("A Custom HLSL input default must contain four numbers.");
                for (std::size_t i = 0; i < input.value.size(); ++i) {
                    if (!value[i].is_number()) throw std::runtime_error("Custom HLSL input default component must be a number.");
                    input.value[i] = value[i].get<float>();
                }
            }
        }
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
