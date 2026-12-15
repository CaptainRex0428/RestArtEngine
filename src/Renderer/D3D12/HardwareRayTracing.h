#pragma once

#include "../MaterialGraphData.h"
#include <RestArtEngine/Renderer/GlobalIllumination.h>
#include <RestArtEngine/Renderer/Lighting.h>
#include <RestArtEngine/Renderer/RenderDiagnostics.h>
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;
struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Resource;
namespace rae::scene { class World; }

namespace rae::renderer::d3d12 {

// The DXR queue runs before the raster list is submitted, and the hybrid
// renderer even uses a different device. Keep a private copy of sampled images.
struct GraphTexture;
inline constexpr unsigned maxRayGraphTextures = 1024;
struct MaterialTable {
    std::unordered_map<assets::AssetId, unsigned> indices;
    std::vector<MaterialGraphConstants> programs;
    std::vector<std::shared_ptr<GraphTexture>> textures;
    std::string customSource;
    std::uint64_t revision = 0;
};

// Internal DX11/DX12 bridge. Native resource ownership stays in this module;
// neither project data nor scene/assets depend on the bridge or on DirectX.
struct Frame {
    std::array<float, 44> sceneConstants{};
    std::array<float, 16> inverseViewProjection{};
    // Focus metres, aperture radius metres, enabled, reserved. Only progressive
    // path sampling consumes this lens; realtime DOF is a display operation.
    std::array<float, 4> thinLens{};
    LightingConstants lighting;
    // Centre/enabled, half-axis U/environment scale, half-axis V/reserved,
    // emitted radiance/reserved. Kept outside the locked raster b0 contract.
    std::array<float, 16> areaLight{0,0,0,0, 0,0,0,1, 0,0,0,0, 0,0,0,0};
    std::array<float, 4> probeGrid{}; // X, Y, Z, hysteresis
    std::array<float, 4> probeOrigin{0, 0, 0, 1}; // xyz volume corner, w maximum cell extent
    std::array<float, 4> probeCellSize{1, 1, 1, 0}; // per-axis cell extents in metres, reserved
    std::uint32_t probeRayCount = 16;
    std::uint32_t width = 0, height = 0;
    bool reflections = true;
    // The raster shader may disable an unsupported shadow method locally.
    // Only the scene-wide switch disables visibility for every DXR pass.
    bool sceneShadows = true;
    bool hardwareShadows = true;
    bool probeUpdate = false;
    // Raster GI reflections, optionally dispatched alongside a probe update.
    // The resolved texture is exposed through nativeIndirect()/indirectLighting().
    bool reflectionOnly = false;
    GlobalIlluminationSettings globalIllumination;
    // Changed by the owning scene renderer for explicit restart or re-enable.
    std::uint64_t historyEpoch = 0;
    std::uint64_t viewId = 1;
    // Nonzero application-frame identity requests GPU timing on the DXR queue.
    std::uint64_t timingFrameId = 0;
};

class HardwareRayTracing {
public:
    HardwareRayTracing();
    ~HardwareRayTracing();
    HardwareRayTracing(const HardwareRayTracing&) = delete;
    HardwareRayTracing& operator=(const HardwareRayTracing&) = delete;

    bool initialize(ID3D11Device*, ID3D11DeviceContext*, std::string& error);
    // Native D3D12 mode: use an existing raster device/queue and expose D3D12
    // resources instead of DX11 shared textures. No D3D11 device is created.
    bool initializeNative(ID3D12Device*, ID3D12CommandQueue*, std::string& error);
    [[nodiscard]] bool nativeMode() const;
    // Valid after the first successful native render. Resources are owned by
    // this module and remain alive until resize/shutdown.
    [[nodiscard]] ID3D12Resource* nativeOutput() const;
    [[nodiscard]] ID3D12Resource* nativeIndirect() const;
    // Ray-traced DDGI SH and directional depth atlases. Native mode exposes
    // D3D12 resources; hybrid mode exposes the shared DX11 textures.
    [[nodiscard]] ID3D12Resource* nativeProbeAtlas() const;
    [[nodiscard]] ID3D11Texture2D* probeAtlas() const;
    [[nodiscard]] ID3D12Resource* nativeProbeDepth() const;
    [[nodiscard]] ID3D11Texture2D* probeDepth() const;
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> probeAtlasSize() const;
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> nativeOutputSize() const;
    [[nodiscard]] bool supported() const;
    // Builds, reflects and creates a complete candidate before publishing it.
    // The exact in-memory scene/material sources participate in this compile.
    bool preparePipeline(const std::filesystem::path& shaderRoot,
                         const std::filesystem::path& materialPath,
                         const std::string& sceneSource,
                         const std::string& materialSource, std::string& error);
    // Checked before scheduling a dispatch. Pixel-only HLSL must not silently
    // run the last successful but unrelated compute variant.
    bool prepareGraphPipeline(const std::filesystem::path& shaderRoot,
                              const std::filesystem::path& materialPath,
                              const std::string& sceneSource, const std::string& materialSource,
                              const std::string& customSource, std::string& error);
    std::shared_ptr<GraphTexture> createGraphTexture(std::uint32_t width, std::uint32_t height,
        std::span<const std::byte> pixels, bool srgb, std::string& error);
    // A GC pass may skip this attempt rather than wait for a pending submission.
    bool releaseIdleGraphResources();
    bool render(const Frame&, const scene::World&, const assets::AssetLibrary&,
                const assets::MaterialAsset* materialOverride, const MaterialTable&, std::string& error);
    // Borrowed until the next render/resize or shutdown. A successful render
    // queues a DX11 wait, so subsequent copies on the borrowed context are safe.
    [[nodiscard]] ID3D11Texture2D* output() const;
    // Linear indirect lighting for the raster scene. Null unless the latest
    // successful render produced a lit realtime GI frame. The caller must
    // unbind its SRV before the next render; the bridge orders GPU ownership.
    [[nodiscard]] ID3D11ShaderResourceView* indirectLighting() const;
    [[nodiscard]] std::string status() const;
    [[nodiscard]] std::vector<std::string> debugMessages() const;
    [[nodiscard]] std::uint32_t validationErrorCount() const;
    [[nodiscard]] std::uint64_t dispatchCount() const;
    // Sum of GPU intervals bracketing individual DXR compute dispatches. AS
    // builds, inter-dispatch barriers, history copies and raster work are outside
    // the intervals. Read after render for the preceding submission; frameId 0
    // means that no completed, valid timing was collected.
    [[nodiscard]] HardwareTransportTiming lastGpuTiming() const;
    [[nodiscard]] GlobalIlluminationStatus globalIlluminationStatus() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rae::renderer::d3d12
