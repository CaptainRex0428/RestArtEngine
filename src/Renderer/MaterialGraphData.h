#pragma once

#include <RestArtEngine/Assets/AssetLibrary.h>
#include <DirectXMath.h>
#include <array>

namespace rae::renderer {

// b11 for a raster draw, one structured record per material for DXR.
// Keep these fields in lockstep with Private/MaterialGraph.hlsli.
struct alignas(16) MaterialGraphConstants {
    DirectX::XMUINT4 program;
    std::array<DirectX::XMUINT4, assets::MaxMaterialNodes> instructions;
    std::array<DirectX::XMFLOAT4, assets::MaxMaterialNodes> values;
    std::array<DirectX::XMFLOAT4, assets::MaxMaterialNodes * 3> inputDefaults;
};
static_assert(assets::MaxMaterialNodes == 16 && assets::MaxMaterialTextures == 4);
static_assert(sizeof(MaterialGraphConstants) == 1296);

inline unsigned graphUvProjection(const assets::MeshAsset& mesh) {
    if (!(mesh.uvChannelMask() & 1u)) {
        if (mesh.primitive == assets::MeshPrimitive::Sphere) return 2;
        if (mesh.primitive == assets::MeshPrimitive::Plane) return 3;
        if (mesh.primitive == assets::MeshPrimitive::Cube) return 4;
    }
    return 1;
}

} // namespace rae::renderer
