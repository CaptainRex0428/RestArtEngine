#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rae::assets {
inline constexpr std::size_t MaxMaterialNodes = 16;
inline constexpr std::size_t MaxMaterialTextures = 4;
inline constexpr std::size_t MaxMaterialHlslBytes = 16 * 1024;

// Opcode order is shared with the raster material evaluator. Asset files use
// symbolic names so the disk format does not depend on the numeric opcodes.
enum class MaterialOp : std::uint8_t { Scalar, Color, UV, TextureSample, Add, Multiply, Lerp, Saturate, Channel, CustomHlsl };

struct MaterialNode {
    MaterialOp op = MaterialOp::Scalar;
    std::string name;
    std::array<float, 4> value{1, 1, 1, 1};
    int a = -1, b = -1, c = -1;
    unsigned uvSet = 0;
    std::string texture; // UTF-8 file path relative to Project Content, with '/' separators.
    bool srgb = true; // Decode RGB as sRGB for color images; use linear for data maps.
    unsigned channel = 0; // Channel replicates R/G/B/A (0..3) across the result.
    std::string code; // CustomHlsl function body. A, B and C are float4; disconnected inputs are zero.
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
} // namespace rae::assets
