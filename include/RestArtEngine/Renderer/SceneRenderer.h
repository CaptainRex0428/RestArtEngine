#pragma once

#include <RestArtEngine/Core/GarbageCollector.h>
#include <RestArtEngine/Core/LoadProgress.h>
#include <RestArtEngine/Renderer/BackendSelection.h>
#include <RestArtEngine/Renderer/Rhi.h>
#include <RestArtEngine/Renderer/RenderDiagnostics.h>
#include <RestArtEngine/Renderer/SceneGeometryStatistics.h>
#include <RestArtEngine/Renderer/GlobalIllumination.h>
#include <RestArtEngine/Renderer/AntiAliasing.h>
#include <RestArtEngine/Renderer/RenderFeatures.h>
#include <RestArtEngine/Renderer/RenderPipeline.h>
#include <RestArtEngine/Camera/Camera.h>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct HWND__;
struct ID3D11Device;
struct ID3D11DeviceContext;

namespace rae::scene { class World; }
namespace rae::assets { class AssetLibrary; struct MaterialAsset; struct MaterialGraph; }

namespace rae::renderer {

// Logical cache allocations, not driver residency or process working set.
struct RendererCacheStats {
    std::uint64_t meshCount = 0;
    std::uint64_t meshGpuBytesEstimate = 0;
    std::uint64_t rayTriangleCount = 0;
    std::uint64_t rayGpuBytesEstimate = 0;
};

// Each tool owns its preview image; rendering another slot never replaces it.
enum class PreviewSlot { MaterialEditor, AssetDetails, SceneThumbnail, Camera, Viewport0, Viewport1, Viewport2, Viewport3 };

inline bool depthOfFieldEligible(const camera::Lens& lens) {
    if (!camera::valid(lens) || !lens.depthOfField.enabled || lens.projection != camera::Projection::Perspective) return false;
    const float focalLength = lens.depthOfField.sensorHeightMm*.001f /
        (2.0f*std::tan(lens.verticalFovDegrees*.008726646259971648f));
    return lens.depthOfField.focusDistance > focalLength + .0001f;
}

// RenderPath and ShadowMethod describe pipeline organization and feature
// selection; both live in RenderPipeline.h so the declaration layer stays free
// of SceneRenderer dependencies.

struct SceneSettings {
    RenderPath path = RenderPath::Deferred;
    // Conservative per-mesh bounds culling for each raster camera/light view.
    // Never removes offscreen reflection/GI contributors from the DXR scene.
    bool frustumCulling = true;
    ShadowMethod shadowMethod = ShadowMethod::ShadowMapPCF16;
    // Analytic GPU ray tracing for every visible MeshAsset (exact built-in
    // intersections plus structured mesh triangles), not hardware DXR.
    bool rayTracing = false;
    // Project-level request. The active state also depends on the selected
    // device, compiler and pipeline; unsupported requests retain their value.
    bool hardwareRayTracing = false;
    bool hardwareRayTracingReflections = true;
    bool hardwareRayTracingShadows = true;
    GlobalIlluminationSettings globalIllumination;
    // Raw render callers opt in; project rendering preferences default to FXAA.
    AntiAliasingSettings antiAliasing{AntiAliasingMethod::Disabled};
    float roughness = 0.25f;
    float metallic = 0.65f;
    float baseColor[3] = {0.85f, 0.28f, 0.08f};
    float lightIntensity = 5.0f;
    float cameraYaw = 0.65f;
    float cameraPitch = 0.3f;
    float cameraDistance = 6.0f;
    // Orbit focus point. Yaw/pitch/distance are relative to this target, so
    // middle-mouse panning translates it and the camera follows.
    float cameraTarget[3] = {0.0f, 1.0f, 0.0f};
    camera::Lens cameraLens;
    std::optional<camera::Pose> cameraPose;
    // Logical image stream identity, distinct from the authored camera identity.
    std::uint64_t viewId = 1;
    // Orbit pitch limits. Negative pitch lets the camera look at the scene from
    // below; the pole margin keeps the look-at up vector from degenerating.
    static constexpr float minPitch = -1.55f;
    static constexpr float maxPitch = 1.55f;
    float exposure = 1.0f;
    // 0..4: Lit, Unlit, Albedo, World normals, World position.
    // 5..10: Roughness, Metallic, Specular F0, Linear depth (0..100m),
    // Direct diffuse, Direct specular. Data modes bypass exposure/tone mapping.
    int debugView = 0;
    int giDebugExposureEv = 0; // Display-only stops in the raster GI indirect view.
    // Pixels in the selected render target, not desktop/window coordinates.
    // An external editor Scene Viewport starts at (0,0) in its scene texture.
    int viewportX = 0, viewportY = 0, viewportWidth = 0, viewportHeight = 0;
    // Editor panels composite the scene texture through their own window draw
    // list. An inactive dock tab must not fall back to fullscreen rendering.
    bool editorViewport = false;
    // Render into the offscreen scene target while keeping editor-only branches
    // (outline, viewport rect tracking) disabled. Used by tool previews.
    bool offscreenTarget = false;
    bool viewportVisible = true;
    // Editor-only selection outline. `outlineActors` is borrowed for the render
    // call only; runtime callers leave it null, so the outline pass is never
    // created outside the editor.
    const std::uint64_t* outlineActors = nullptr;
    std::uint32_t outlineActorCount = 0;
    // rgb + alpha, normally the active theme accent.
    float outlineColor[4] = {0.992f, 0.471f, 0.016f, 1.0f};
    // Ring radius in scene-texture pixels.
    float outlineThickness = 2.0f;
    // Outline geometry in front of the selection too (symmetric depth test).
    bool outlineFrontObjects = false;

};

inline camera::Camera resolveCamera(const SceneSettings& settings) {
    if (settings.cameraPose) return {*settings.cameraPose, settings.cameraLens};
    return camera::orbitCamera(settings.cameraYaw,
        std::clamp(settings.cameraPitch, SceneSettings::minPitch, SceneSettings::maxPitch),
        std::isfinite(settings.cameraDistance) && settings.cameraDistance > 0 ? settings.cameraDistance : 6.0f,
        settings.cameraTarget, settings.cameraLens);
}

// Scene execution uses RHI; native window/UI interop stays backend-private.
// D3D11Dxr adds the optional DXR bridge to the D3D11 main renderer.
class SceneRenderer {
public:
    SceneRenderer();
    ~SceneRenderer();
    SceneRenderer(const SceneRenderer&) = delete;
    SceneRenderer& operator=(const SceneRenderer&) = delete;

    // Two-stage startup so the caller can present a loading screen between the
    // fast device creation and the slower shader compile. `initialize` performs
    // both stages and keeps the historical one-call behaviour.
    bool initializeDevice(HWND__* window, std::uint32_t width, std::uint32_t height,
                          std::string& error, const MainBackendRequest& backend = {});
    // Reports completed startup work synchronously, between shader/PSO builds.
    // An observer may present the loading UI; it must not render a scene or
    // change the renderer's device, surface, or shader lifecycle.
    bool initializePipeline(std::string& error, const LoadProgress& progress = {});
    bool initialize(HWND__* window, std::uint32_t width, std::uint32_t height,
                    std::string& error, const MainBackendRequest& backend = {});
    // Startup selection is immutable for the device lifetime. UI drafts take
    // effect only on the next initialization, never during an existing frame.
    [[nodiscard]] const MainBackendSelection& mainBackendSelection() const;
    [[nodiscard]] bool mainBackendReady() const;
    [[nodiscard]] bool d3d12InitializationAttempted() const;
    [[nodiscard]] const std::string& backendInitializationError() const;
    bool resize(std::uint32_t width, std::uint32_t height, std::string& error);
    // The editor's scene texture can outgrow or move outside the main swap
    // chain. Call before borrowing sceneTexture() into a UI draw list. Failure
    // retains the previous scene targets and never resizes the swap chain.
    bool ensureSceneTargetSize(std::uint32_t width, std::uint32_t height, std::string& error);
    // After all main/platform UI submissions, or between frames. Present also
    // releases these retired targets. Never call while UI draw lists are pending.
    void releaseRetiredSceneTargets();
    // Binds the renderer to another window, rebuilding only the swap chain and
    // window-sized targets. The device, shaders and GPU caches are reused.
    bool attachWindow(HWND__* window, std::uint32_t width, std::uint32_t height, std::string& error);
    // Releases the swap chain and window-sized targets while the HWND is alive.
    void detachWindow();
    bool render(const SceneSettings& settings, std::string& error);
    // Renders a single lit sphere with the given material parameters into an
    // offscreen texture and returns it for UI display. The main scene targets are
    // reused and then overwritten by the frame's regular render call.
    bool renderMaterialPreview(const assets::MaterialAsset& material, std::uint32_t size, std::string& error,
                               PreviewSlot slot = PreviewSlot::MaterialEditor);
    // Same preview target with an explicit orbit camera for the material ball.
    bool renderMaterialPreview(const assets::MaterialAsset& material, std::uint32_t size,
                               float yaw, float pitch, float distance, std::string& error,
                               PreviewSlot slot = PreviewSlot::MaterialEditor);
    // Renders the given scene into the preview target with a camera framed to the
    // visible actors; used for thumbnails and the orbitable mesh preview. The
    // target remains the bounds centre, so yaw/pitch always orbit the object.
    bool renderScenePreview(const scene::World& world, const assets::AssetLibrary& assets,
                            std::uint32_t size, std::string& error,
                            PreviewSlot slot = PreviewSlot::SceneThumbnail,
                            float yaw = 0.65f, float pitch = 0.32f, float zoom = 1.0f);
    // Borrowed backend-specific ImGui texture ID until replacement/shutdown.
    // Requested size is bounded to the available scene target dimensions.
    [[nodiscard]] void* previewTexture(PreviewSlot slot) const;
    // Raster tool view; call before the main scene render, like other previews.
    bool renderCameraPreview(const scene::World& world, const assets::AssetLibrary& assets,
        const camera::Camera& camera, std::uint32_t width, std::uint32_t height,
        std::string& error, float exposure = 1.0f, PreviewSlot slot = PreviewSlot::Camera);
    // Independent raster image for an inactive viewport. Render before the main
    // view; caller keeps a stable slot per viewport and sizes the shared scratch
    // target to contain the largest requested image. Editor overlays are retained.
    bool renderViewportPreview(const SceneSettings& settings, const scene::World& world,
        const assets::AssetLibrary& assets, const assets::MaterialAsset* materialOverride,
        std::uint32_t width, std::uint32_t height, std::string& error, PreviewSlot slot);
    bool readPreviewPixels(PreviewSlot slot, std::vector<std::uint8_t>& pixels,
                           std::uint32_t& width, std::uint32_t& height, std::string& error) const;
    // Compatibility helpers always address the MaterialEditor slot.
    [[nodiscard]] void* materialPreviewTexture() const;
    // Copies the material editor preview image back to CPU memory (RGBA8).
    bool readMaterialPreviewPixels(std::vector<std::uint8_t>& pixels, std::uint32_t& width,
                                   std::uint32_t& height, std::string& error) const;
    // Optional per-frame material override, matched by asset ID across raster
    // and ray paths. Borrowed only for this call; the asset library is unchanged.
    bool render(const SceneSettings& settings, const scene::World& world,
                const assets::AssetLibrary& assets, std::string& error,
                const assets::MaterialAsset* materialOverride = nullptr);
    // Clears the swap-chain target without drawing a scene. Used by the
    // project manager, which only needs the GPU surface for its UI.
    bool clear(const float color[4], std::string& error);
    void setShaderRoot(std::filesystem::path root);
    // Engine pipeline source and project material source have separate ownership.
    // Project Content mount for UTF-8 relative material texture paths.
    void setMaterialTextureRoot(std::filesystem::path projectContentRoot);
    // Validate and prepare both raster programs before publishing an edited graph.
    bool prepareMaterialGraph(const assets::MaterialGraph& graph, std::string& error);
    void setMaterialShaderPath(std::filesystem::path path);
    std::filesystem::path materialShaderPath() const;
    bool applyShaderSource(const std::string& materialSource, std::string& diagnostics);
    std::string shaderSource() const;
    std::uint64_t shaderRevision() const;
    bool reloadShaders(std::string& diagnostics);
    bool saveShaderSource(std::string& error);
    bool rayTracingSupported(const scene::World& world, const assets::AssetLibrary& assets) const;
    std::string rayTracingStatus(const scene::World& world, const assets::AssetLibrary& assets) const;
    [[nodiscard]] bool hardwareRayTracingSupported() const;
    [[nodiscard]] bool hardwareRayTracingActive() const;
    [[nodiscard]] std::string hardwareRayTracingStatus() const;
    [[nodiscard]] std::uint64_t hardwareRayTracingDispatchCount() const;
    [[nodiscard]] GlobalIlluminationStatus globalIlluminationStatus() const;
    [[nodiscard]] AntiAliasingStatus antiAliasingStatus() const;
    // RGBA8 final scene target, available on either active graphics backend.
    bool readScenePixels(std::vector<std::uint8_t>& pixels, std::uint32_t& width,
                         std::uint32_t& height, std::string& error) const;
    // Invalidates only the main scene's progressive history, never assets or
    // offscreen tool previews. The next visible frame starts new samples.
    void resetGlobalIllumination();
    bool present(bool vsync, std::string& error);
    // Main/render thread only, after UI submission/capture/Present (or between
    // frames while minimized). Retains caches used by the latest scene frame.
    rae::GarbageCollectionMemoryStats collectGarbage(double maxIdleSeconds);
    [[nodiscard]] RendererCacheStats cacheStats() const;
    [[nodiscard]] rhi::Statistics rhiStatistics() const;
    void shutdown();
    ID3D11Device* device() const;
    ID3D11DeviceContext* context() const;
    [[nodiscard]] std::shared_ptr<rhi::Device> graphicsDevice() const;
    // Backend-specific ImGui texture ID borrowed until target replacement/shutdown. Replaced images
    // remain alive until releaseRetiredSceneTargets()/Present, after UI submit.
    // render() fills it before the UI submits that draw list.
    void* sceneTexture() const;
    std::uint32_t sceneTextureWidth() const;
    std::uint32_t sceneTextureHeight() const;
    std::string adapterName() const;
    bool validationEnabled() const;
    std::uint32_t validationErrorCount() const;
    // Captures the current backbuffer before Present, including any UI drawn.
    bool saveScreenshot(const wchar_t* path, std::string& error);
    // Writes BMP at the current position of a borrowed binary output stream.
    // Caller owns flushing/closing it and checking the final close result.
    bool saveScreenshot(std::FILE* file, std::string& error);

    void setDiagnosticsEnabled(bool enabled);
    [[nodiscard]] bool diagnosticsEnabled() const;
    [[nodiscard]] const RenderDiagnosticsFrame& diagnosticsFrame() const;
    [[nodiscard]] HardwareTransportTiming hardwareTransportTiming() const;
    // Ordered pass declaration and three-layer feature policy for the latest
    // main-scene frame. Tool previews never replace either snapshot.
    [[nodiscard]] const RenderPipeline& activePipeline() const;
    [[nodiscard]] const RenderFeatureMatrix& renderFeatures() const;
    // Always collected for the main scene, independently of Profiler/capture.
    // GPU counts are asynchronous and never include offscreen tool previews.
    [[nodiscard]] const SceneGeometryStatistics& geometryStatistics() const;
    // Captures the next main scene render, never a tool preview. One immutable
    // resource set, bounded to 256 MiB, retained until clear/replacement/shutdown.
    void requestFrameCapture();
    void setFrameCaptureOptions(const FrameCaptureOptions& options);
    [[nodiscard]] const FrameCaptureOptions& frameCaptureOptions() const;
    [[nodiscard]] const RenderFrameCapture& frameCapture() const;
    // Display conversion is generated on demand and cached per resource/channel.
    // Borrowed until clear/replacement/shutdown; resize and hot reload are safe.
    void* capturedTexture(std::size_t resourceIndex,
                          DebugTextureChannel channel = DebugTextureChannel::RGB);
    // Explicit synchronous GPU readback of one raw texel (can stall the CPU).
    bool readCapturedPixel(std::size_t resourceIndex, std::uint32_t x, std::uint32_t y,
                           float (&value)[4], std::string& error) const;
    // Read the actual cached RGBA8 display conversion, distinct from raw data.
    // Conversion/readback is synchronous and may wait for the GPU.
    bool readCapturedDisplayPixel(std::size_t resourceIndex, DebugTextureChannel channel,
                                  std::uint32_t x, std::uint32_t y, float (&value)[4], std::string& error);
    void clearFrameCapture();
    // JSON metadata only: resource image payloads and replay are not exported.
    bool exportFrameCapture(const std::filesystem::path& path, std::string& error) const;
    // Versioned resources + immutable event/constant/trace metadata, not replay.
    bool saveFrameCapture(const std::filesystem::path& path, std::string& error) const;
    bool loadFrameCapture(const std::filesystem::path& path, std::string& error);
    [[nodiscard]] std::vector<std::string> debugMessages() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
private:
    bool renderPreviewFrame(const SceneSettings& settings, const scene::World& world,
                            const assets::AssetLibrary& assets, const assets::MaterialAsset* materialOverride,
                            std::uint32_t size, std::string& error, PreviewSlot slot, std::uint32_t height = 0);
};

} // namespace rae::renderer
