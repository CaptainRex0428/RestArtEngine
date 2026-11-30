#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace rae::assets {
inline constexpr std::size_t MaxMaterialNodes = 16;
inline constexpr std::size_t MaxMaterialTextures = 4;
inline constexpr std::size_t MaxMaterialHlslBytes = 16 * 1024;
inline constexpr std::size_t MaxMaterialInputNameBytes = 64;

// Opcode order is shared with the raster material evaluator. Asset files use
// symbolic names so the disk format does not depend on the numeric opcodes.
enum class MaterialOp : std::uint8_t { Scalar, Color, UV, TextureSample, Add, Multiply, Lerp, Saturate, Channel, CustomHlsl };
enum class MaterialInputType : std::uint8_t { Float, Float2, Float3, Float4 };

struct MaterialInputDeclaration {
    std::string name; // Empty keeps the original float4 A/B/C only.
    MaterialInputType type = MaterialInputType::Float4;
    std::array<float, 4> value{}; // Used if this named input has no connection.
    bool operator==(const MaterialInputDeclaration&) const = default;
};

// Returns an empty view for an invalid type.
[[nodiscard]] std::string_view materialInputTypeName(MaterialInputType type);

struct MaterialNode {
    MaterialOp op = MaterialOp::Scalar;
    std::string name;
    std::array<float, 4> value{1, 1, 1, 1};
    int a = -1, b = -1, c = -1;
    unsigned uvSet = 0;
    std::string texture; // UTF-8 file path relative to Project Content, with '/' separators.
    bool srgb = true; // Decode RGB as sRGB for color images; use linear for data maps.
    unsigned channel = 0; // Channel replicates R/G/B/A (0..3) across the result.
    std::string code; // CustomHlsl function body. A, B and C remain available as float4.
    std::array<MaterialInputDeclaration, 3> inputs; // CustomHlsl aliases for A, B, and C.
    bool operator==(const MaterialNode&) const = default;
};

struct MaterialGraph {
    // Input indices refer only to earlier nodes. TextureSample uses its own
    // UV set if A is disconnected. A disconnected output uses the fixed parameter.
    std::vector<MaterialNode> nodes;
    int baseColor = -1, roughness = -1, metallic = -1;
    bool operator==(const MaterialGraph&) const = default;
};

[[nodiscard]] bool validateMaterialGraph(const MaterialGraph& graph, std::string& error);
// Call only after validating the graph. Prefixes typed aliases and resets
// the diagnostic line to 1 before the user-written body when aliases exist.
[[nodiscard]] std::string materialHlslBody(const MaterialNode& node);
} // namespace rae::assets
