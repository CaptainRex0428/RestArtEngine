#pragma once

// Declarative description of how one scene frame is organized into passes.
//
// Three independent dimensions are deliberately kept apart:
//   - render path (this header): Forward / Deferred, i.e. the *pipeline shape*;
//   - render system (future): PBR / NPR, i.e. the shading model family;
//   - graphics API (RenderBackend.h): DX11 / DX12 / Vulkan / OpenGL.
//
// A declaration is data only: pass order plus the GPU resources each pass reads
// and writes. Both scene executors use the compiled schedule. The Inspector
// keeps an owned copy with the frame's actual resource versions and fallback
// decisions. See docs/RenderPipeline.md for the guided tour.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rae::renderer {

// How one frame is split into stages. This is not the shading model family and
// not the graphics API; a future NPR system can reuse either path.
enum class RenderPath { Forward, Deferred };

// Direct-light shadowing strategy. Raster variants share the persistent depth
// array; GTAO and ContactShadow additionally use the Deferred G-buffer and fall
// back to the raster map under Forward. AnalyticRay traces built-in primitives
// plus the common mesh-triangle scene and runs no raster shadow pass.
enum class ShadowMethod {
    ShadowMap,
    AnalyticRay,
    Disabled,
    ShadowMapHard,
    ShadowMapPCF9,
    ShadowMapPCF16,
    ShadowMapPCSS,
    ShadowMapCSM2,
    GTAO,
    ContactShadow,
};

// GPU resources that can form a producer/consumer edge between passes.
// Constant buffers and samplers are implicit bindings owned by the renderer;
// they are not data-flow edges and are intentionally absent here.
enum class PipelineResource : std::uint64_t {
    None = 0,
    SceneColor = 1ull << 0,
    SceneDepth = 1ull << 1,
    ShadowMap = 1ull << 2,
    GBufferAlbedo = 1ull << 3,
    GBufferNormal = 1ull << 4,
    GBufferPosition = 1ull << 5,
    RayTriangleScene = 1ull << 6,
    IndirectLighting = 1ull << 7,
    HardwareImage = 1ull << 8,
    SelectionMask = 1ull << 9,
    DepthOfFieldSource = 1ull << 10,
    FrameCapture = 1ull << 11,
    AntiAliasingSource = 1ull << 12,
    AntiAliasingHistory = 1ull << 13,
    PreviousAntiAliasingHistory = 1ull << 14,
    ScreenSpaceHistory = 1ull << 15,
    ProbeAtlas = 1ull << 16,
    ProbeRayRadiance = 1ull << 17,
    ScreenSpaceDirectCurrent = 1ull << 18,
    ScreenSpaceRawIndirect = 1ull << 19,
    ProbeLinearRadiance = 1ull << 20,
    MotionVectors = 1ull << 21,
    ScreenSpaceRawSpecular = 1ull << 22,
    ProbeDepthMoments = 1ull << 23,
    ProbeHistory = 1ull << 24,
    ScreenSpaceFilteredIndirect = 1ull << 25,
    WorldProbeScene = 1ull << 26,
    WorldProbeRadiance = 1ull << 27,
    CachedWorldProbeAtlas = 1ull << 28,
};

constexpr PipelineResource operator|(PipelineResource left, PipelineResource right) noexcept {
    return static_cast<PipelineResource>(
        static_cast<std::uint64_t>(left) | static_cast<std::uint64_t>(right));
}
constexpr PipelineResource operator&(PipelineResource left, PipelineResource right) noexcept {
    return static_cast<PipelineResource>(
        static_cast<std::uint64_t>(left) & static_cast<std::uint64_t>(right));
}
constexpr PipelineResource& operator|=(PipelineResource& left, PipelineResource right) noexcept {
    left = left | right;
    return left;
}
// True when every bit of `value` is set in `set`. PipelineResource::None is
// vacuously contained and should be handled by callers before formatting.
constexpr bool contains(PipelineResource set, PipelineResource value) noexcept {
    return (static_cast<std::uint64_t>(set) & static_cast<std::uint64_t>(value)) ==
        static_cast<std::uint64_t>(value);
}

// The numeric identifiers above and below are persisted in frame captures.
// Append new values without renumbering an existing resource or pass.
enum class RenderPassKind : std::uint8_t {
    ShadowMap,
    HardwareTransport,
    GBuffer,
    DeferredLighting,
    ScreenSpaceGi,
    ScreenSpaceGiSpecular,
    ScreenSpaceGiComposite,
    ProbeLinearSource,
    ProbeRayTrace,
    ProbeUpdate,
    ProbeComposite,
    ForwardBackground,
    ForwardGeometry,
    HardwareResolve,
    DepthOfField,
    AntiAliasing,
    AntiAliasingPresent,
    SelectionMask,
    SelectionComposite,
    GiDebugOverlay,
    FrameCapture,
    ProbeSpatialFilter,
    ScreenSpaceDiffuseFilter,
    WorldProbeLighting,
    DepthOfFieldCopy,
};

struct RenderPassDeclaration {
    RenderPassKind kind = RenderPassKind::GBuffer;
    std::string name; // Unique, owned label, including for offline captures.
    PipelineResource reads = PipelineResource::None;
    PipelineResource writes = PipelineResource::None;
    // An ordering constraint for side effects not represented by a texture.
    std::optional<RenderPassKind> after;
    // A skipped pass contributes neither a producer nor a consumer. A pass
    // that executed with fewer outputs keeps the real masks and a reason.
    bool skipped = false;
    std::string reason;
};

struct RenderPipeline {
    RenderPath path = RenderPath::Deferred;
    std::vector<RenderPassDeclaration> passes;
    // Allocations may be bound on the first frame after a reset. The shader
    // discards those histories and the Inspector must not offer their pixels.
    PipelineResource resetInputs = PipelineResource::None;
};

// Per-frame decisions that determine which passes exist. Capabilities are
// already resolved by the caller: `hardwareTransport` is false unless the DXR
// frame is actually dispatched this frame, and `depthOfField` is false unless
// the screen-space pass is eligible. The declaration therefore describes what
// executes, not what the user wishes were possible; the wish/effect split lives
// in RenderFeatures.h.
struct PipelineBuildInputs {
    RenderPath path = RenderPath::Deferred;
    bool rasterShadowMap = false;
    bool rayTriangleScene = false;
    bool hardwareTransport = false;
    bool realtimeIndirect = false;
    bool hardwareProbeGi = false;
    bool worldProbeGi = false;
    bool primitiveReflections = false;
    bool worldReflectionFallback = false;
    bool worldProbeLightingDirty = false;
    bool worldProbeAtlasCached = false;
    bool screenSpaceGi = false;
    bool hybridDiffuse = false;
    bool screenSpaceSpecular = false;
    bool hardwareReflection = false;
    bool probeFallbackGi = false;
    bool screenSpaceDiffuse = true;
    bool probeGridGi = false;
    // Probe-grid composition also supports a reflection-only frame.
    bool updateProbeGrid = true;
    bool giDebugProbes = false;
    bool depthOfField = false;
    bool antiAliasing = false;
    bool temporalAntiAliasing = false;
    bool selectionOutline = false;
    bool frameCapture = false;
    bool capturePassBoundary = false;
};

// Resources supplied outside the pass list: the renderer prepares the
// world-space triangle scene before the frame, so validation accepts it as an
// input instead of demanding a producer pass.
inline constexpr PipelineResource pipelineFrameInputs = PipelineResource::RayTriangleScene |
    PipelineResource::PreviousAntiAliasingHistory | PipelineResource::ScreenSpaceHistory |
    PipelineResource::ProbeHistory | PipelineResource::WorldProbeScene | PipelineResource::WorldProbeRadiance |
    PipelineResource::CachedWorldProbeAtlas;

[[nodiscard]] RenderPipeline buildScenePipeline(const PipelineBuildInputs& inputs);

struct PipelineValidation {
    bool valid = true;
    std::string error;
};

// One version per logical write. Imported resources begin at v0. All indices
// refer to the compiled schedule, including skipped stages and capture. Each
// version records the inclusive interval in which its contents are needed,
// independently of the lifetime of the backing texture owned by the renderer.
inline constexpr std::uint32_t maxGraphPasses = 64;
inline constexpr std::uint32_t noGraphPass = UINT32_MAX;

enum class RenderGraphExport { None, Display, History, Capture };
struct RenderResourceVersion {
    PipelineResource resource = PipelineResource::None;
    std::uint32_t version = 0;
    std::uint32_t producer = noGraphPass;
    std::uint32_t firstUse = 0, lastUse = 0;
    std::uint64_t readers = 0;
    RenderGraphExport exported = RenderGraphExport::None;
    bool initialized = true;
    [[nodiscard]] bool readBy(std::uint32_t pass) const noexcept {
        return pass < maxGraphPasses && (readers & (1ull << pass)) != 0;
    }
};

enum class RenderDependencyKind { ReadAfterWrite, WriteAfterRead, WriteAfterWrite, Order };
struct RenderDependency {
    std::uint32_t from = 0, to = 0;
    RenderDependencyKind kind = RenderDependencyKind::Order;
    // RAW identifies the version read. WAR and WAW identify the version
    // about to be replaced. Order dependencies have no resource.
    PipelineResource resource = PipelineResource::None;
    std::uint32_t version = 0;
};

struct RenderGraph {
    RenderPipeline pipeline; // Executable, stable topological order.
    std::vector<RenderResourceVersion> versions;
    std::vector<RenderDependency> dependencies;
    std::string error;
    [[nodiscard]] bool valid() const noexcept { return error.empty() && !pipeline.passes.empty(); }
    [[nodiscard]] const RenderResourceVersion* versionAt(
        PipelineResource resource, std::uint32_t pass, bool before) const noexcept;
};

// Declaration order defines which logical version a read refers to. The graph
// compiler then schedules those dependencies and explicit ordering constraints.
// A failed compilation never returns a partially executable schedule.
[[nodiscard]] RenderGraph compileRenderGraph(RenderPipeline pipeline);
[[nodiscard]] const char* toString(RenderDependencyKind kind) noexcept;
[[nodiscard]] const char* toString(RenderGraphExport target) noexcept;

// Checks the declaration's internal consistency: every read must be produced
// earlier (or be a frame input), the path must contain its required passes and
// must not contain the other path's passes, and something must produce
// SceneColor. A failure is a programming error and aborts the frame.
[[nodiscard]] PipelineValidation validatePipeline(const RenderPipeline& pipeline);

// Human-readable pass order and resource edges, one pass per line. Used by the
// diagnostics panel, logs and tests.
[[nodiscard]] std::string describePipeline(const RenderPipeline& pipeline);
[[nodiscard]] std::string describePipelineResources(PipelineResource resources);
[[nodiscard]] const char* toString(RenderPath path) noexcept;
[[nodiscard]] const char* toString(RenderPassKind kind) noexcept;

} // namespace rae::renderer
