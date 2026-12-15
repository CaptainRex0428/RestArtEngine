#include <RestArtEngine/Renderer/RenderPipeline.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <utility>

namespace rae::renderer {
namespace {

struct ResourceName {
    PipelineResource resource;
    const char* name;
};

constexpr std::array<ResourceName, 29> resourceNames{{
    {PipelineResource::SceneColor, "SceneColor"},
    {PipelineResource::SceneDepth, "SceneDepth"},
    {PipelineResource::ShadowMap, "ShadowMap"},
    {PipelineResource::GBufferAlbedo, "GBufferAlbedo"},
    {PipelineResource::GBufferNormal, "GBufferNormal"},
    {PipelineResource::GBufferPosition, "GBufferPosition"},
    {PipelineResource::RayTriangleScene, "RayTriangleScene"},
    {PipelineResource::IndirectLighting, "IndirectLighting"},
    {PipelineResource::HardwareImage, "HardwareImage"},
    {PipelineResource::SelectionMask, "SelectionMask"},
    {PipelineResource::DepthOfFieldSource, "DepthOfFieldSource"},
    {PipelineResource::FrameCapture, "FrameCapture"},
    {PipelineResource::AntiAliasingSource, "AntiAliasingSource"},
    {PipelineResource::AntiAliasingHistory, "AntiAliasingHistory"},
    {PipelineResource::PreviousAntiAliasingHistory, "PreviousAntiAliasingHistory"},
    {PipelineResource::ScreenSpaceHistory, "ScreenSpaceHistory"},
    {PipelineResource::ProbeAtlas, "ProbeAtlas"},
    {PipelineResource::WorldProbeRadiance, "World probe radiance"},
    {PipelineResource::WorldProbeScene, "World probe scene"},
    {PipelineResource::ProbeHistory, "Raw probe history"},
    {PipelineResource::CachedWorldProbeAtlas, "Cached filtered world probe atlas"},
    {PipelineResource::ProbeRayRadiance, "Probe ray radiance"},
    {PipelineResource::ScreenSpaceDirectCurrent, "ScreenSpaceDirectCurrent"},
    {PipelineResource::MotionVectors, "MotionVectors"},
    {PipelineResource::ProbeLinearRadiance, "Diffuse bounce source"},
    {PipelineResource::ProbeDepthMoments, "Probe depth moments"},
    {PipelineResource::ScreenSpaceRawSpecular, "Indirect specular"},
    {PipelineResource::ScreenSpaceFilteredIndirect, "Filtered SSGI diffuse"},
    {PipelineResource::ScreenSpaceRawIndirect, "ScreenSpaceRawIndirect"},
}};

bool isForwardOnly(RenderPassKind kind) noexcept {
    return kind == RenderPassKind::ForwardBackground || kind == RenderPassKind::ForwardGeometry;
}

bool isDeferredOnly(RenderPassKind kind) noexcept {
    return kind == RenderPassKind::GBuffer || kind == RenderPassKind::DeferredLighting ||
        kind == RenderPassKind::ScreenSpaceGi || kind == RenderPassKind::ScreenSpaceGiSpecular ||
        kind == RenderPassKind::ScreenSpaceGiComposite || kind == RenderPassKind::ScreenSpaceDiffuseFilter ||
        kind == RenderPassKind::ProbeRayTrace || kind == RenderPassKind::ProbeLinearSource || kind == RenderPassKind::ProbeUpdate ||
        kind == RenderPassKind::WorldProbeLighting || kind == RenderPassKind::ProbeSpatialFilter || kind == RenderPassKind::ProbeComposite;
}

} // namespace

std::string describePipelineResources(PipelineResource resources) {
    if (resources == PipelineResource::None) return "none";
    std::string result;
    for (const auto& entry : resourceNames) {
        if (!contains(resources, entry.resource)) continue;
        if (!result.empty()) result += " | ";
        result += entry.name;
    }
    return result.empty() ? "none" : result;
}

const char* toString(RenderPath path) noexcept {
    return path == RenderPath::Deferred ? "Deferred" : "Forward";
}

const char* toString(RenderPassKind kind) noexcept {
    switch (kind) {
    case RenderPassKind::ShadowMap: return "Shadow map";
    case RenderPassKind::HardwareTransport: return "Hardware transport";
    case RenderPassKind::GBuffer: return "G-Buffer";
    case RenderPassKind::DeferredLighting: return "Deferred lighting";
    case RenderPassKind::ScreenSpaceGi: return "SSGI trace";
    case RenderPassKind::ScreenSpaceGiSpecular: return "Screen-space reflections";
    case RenderPassKind::ScreenSpaceDiffuseFilter: return "SSGI diffuse filter";
    case RenderPassKind::ScreenSpaceGiComposite: return "SSGI composite";
    case RenderPassKind::ProbeLinearSource: return "DDGI linear source";
    case RenderPassKind::WorldProbeLighting: return "World probe surface lighting";
    case RenderPassKind::ProbeRayTrace: return "Screen-space probe rays";
    case RenderPassKind::ProbeSpatialFilter: return "Filter probe SH";
    case RenderPassKind::ProbeUpdate: return "DDGI probe update";
    case RenderPassKind::ProbeComposite: return "DDGI composite";
    case RenderPassKind::ForwardBackground: return "Forward background";
    case RenderPassKind::ForwardGeometry: return "Forward geometry";
    case RenderPassKind::HardwareResolve: return "Hardware resolve";
    case RenderPassKind::DepthOfFieldCopy: return "Depth of field source copy";
    case RenderPassKind::DepthOfField: return "Depth of field";
    case RenderPassKind::AntiAliasing: return "Anti-aliasing";
    case RenderPassKind::AntiAliasingPresent: return "Anti-aliasing present";
    case RenderPassKind::SelectionMask: return "Selection mask";
    case RenderPassKind::SelectionComposite: return "Selection composite";
    case RenderPassKind::GiDebugOverlay: return "GI probe debug overlay";
    case RenderPassKind::FrameCapture: return "Frame capture";
    }
    return "Unknown";
}

RenderPipeline buildScenePipeline(const PipelineBuildInputs& inputs) {
    RenderPipeline pipeline;
    pipeline.path = inputs.path;
    const auto rasterColor = inputs.antiAliasing ? PipelineResource::AntiAliasingSource : PipelineResource::SceneColor;
    const auto add = [&pipeline](RenderPassKind kind, std::string_view name,
                                 PipelineResource reads, PipelineResource writes) {
        pipeline.passes.push_back({kind, std::string(name), reads, writes});
    };

    // Resources consumed by whichever direct-lighting stage runs. Analytic
    // reflections and visibility rays read the prepared triangle scene; the
    // raster shadow map is only a real dependency when the map pass ran.
    PipelineResource directLightingReads = PipelineResource::None;
    if (inputs.rayTriangleScene) directLightingReads |= PipelineResource::RayTriangleScene;
    if (inputs.rasterShadowMap) directLightingReads |= PipelineResource::ShadowMap;
    if (inputs.realtimeIndirect) directLightingReads |= PipelineResource::IndirectLighting;
    PipelineResource worldReflectionReads = PipelineResource::None;
    if (inputs.worldReflectionFallback)
        worldReflectionReads = PipelineResource::WorldProbeScene | PipelineResource::WorldProbeRadiance;
    if (inputs.primitiveReflections && inputs.rasterShadowMap)
        worldReflectionReads |= PipelineResource::ShadowMap;

    if (inputs.rasterShadowMap)
        add(RenderPassKind::ShadowMap, "Shadow map",
            PipelineResource::None, PipelineResource::ShadowMap);

    if (inputs.hardwareTransport) {
        PipelineResource writes = inputs.hardwareReflection || inputs.hardwareProbeGi || inputs.realtimeIndirect
            ? PipelineResource::None : PipelineResource::HardwareImage;
        if (inputs.realtimeIndirect) writes |= PipelineResource::IndirectLighting;
        if (inputs.hardwareProbeGi) writes |= PipelineResource::ProbeAtlas | PipelineResource::ProbeDepthMoments;
        if (inputs.hardwareReflection) writes |= PipelineResource::ScreenSpaceRawSpecular;
        const auto label = inputs.hardwareProbeGi || inputs.hardwareReflection ? "DXR handoff / raster queue" :
            (inputs.realtimeIndirect ? "DXR realtime GI transport / resolve" : "DXR hardware scene");
        add(RenderPassKind::HardwareTransport, label, PipelineResource::None, writes);
    }

    const bool cachedWorldProbes = inputs.worldProbeGi && inputs.worldProbeAtlasCached && !inputs.worldProbeLightingDirty;
    const auto diffuseAtlas = cachedWorldProbes ? PipelineResource::CachedWorldProbeAtlas : PipelineResource::ProbeAtlas;
    if (inputs.path == RenderPath::Deferred) {
        add(RenderPassKind::GBuffer, "GBuffer",
            PipelineResource::None,
            PipelineResource::GBufferAlbedo | PipelineResource::GBufferNormal |
                PipelineResource::GBufferPosition | PipelineResource::SceneDepth |
                PipelineResource::MotionVectors);
        const auto shadingInputs = PipelineResource::GBufferAlbedo | PipelineResource::GBufferNormal |
            PipelineResource::GBufferPosition | directLightingReads;
        if (inputs.screenSpaceGi || inputs.probeGridGi)
            add(RenderPassKind::ProbeLinearSource, "GI linear lighting", shadingInputs,
                PipelineResource::ProbeLinearRadiance | PipelineResource::ScreenSpaceDirectCurrent);
        else
            add(RenderPassKind::DeferredLighting, "Deferred lighting / debug", shadingInputs, rasterColor);
        const bool hybrid = inputs.screenSpaceGi && inputs.screenSpaceDiffuse && inputs.hybridDiffuse;
        if ((inputs.worldProbeGi || inputs.worldReflectionFallback || hybrid) && inputs.worldProbeLightingDirty)
            add(RenderPassKind::WorldProbeLighting, "World probe surface lighting",
                PipelineResource::WorldProbeScene, PipelineResource::WorldProbeRadiance);
        if (inputs.probeFallbackGi || (inputs.probeGridGi && inputs.updateProbeGrid && !inputs.hardwareProbeGi && !cachedWorldProbes)) {
            add(RenderPassKind::ProbeRayTrace, inputs.worldProbeGi ? "World-space probe rays" : "Screen-space probe rays",
                inputs.worldProbeGi ? PipelineResource::WorldProbeScene | PipelineResource::WorldProbeRadiance :
                    PipelineResource::GBufferPosition | PipelineResource::GBufferNormal | PipelineResource::ProbeLinearRadiance |
                    (inputs.probeGridGi ? PipelineResource::ProbeHistory : PipelineResource::None),
                PipelineResource::ProbeRayRadiance);
            add(RenderPassKind::ProbeUpdate, "Project probe rays into SH",
                PipelineResource::ProbeRayRadiance | PipelineResource::ProbeHistory,
                PipelineResource::ProbeHistory);
            const auto filterGeometry = inputs.worldProbeGi ? PipelineResource::WorldProbeScene :
                PipelineResource::GBufferPosition | PipelineResource::GBufferNormal;
            add(RenderPassKind::ProbeSpatialFilter, inputs.worldProbeGi ? "Filter world probe SH" : "Filter screen probe SH",
                PipelineResource::ProbeHistory | filterGeometry, PipelineResource::ProbeAtlas);
        }
        const bool filterDiffuse = (inputs.probeFallbackGi || hybrid) && inputs.screenSpaceDiffuse;
        if (inputs.screenSpaceGi) {
            PipelineResource traceReads =
                PipelineResource::GBufferNormal |
                PipelineResource::GBufferPosition | PipelineResource::ProbeLinearRadiance;
            traceReads |= PipelineResource::MotionVectors | PipelineResource::ScreenSpaceHistory;
            if (inputs.probeFallbackGi) traceReads = traceReads | PipelineResource::ProbeAtlas;
            if (hybrid) traceReads |= PipelineResource::WorldProbeScene | PipelineResource::WorldProbeRadiance;
            add(RenderPassKind::ScreenSpaceGi, hybrid ? "Hybrid GI trace" : "SSGI trace",
                traceReads,
                PipelineResource::ScreenSpaceRawIndirect);
            if (filterDiffuse)
                add(RenderPassKind::ScreenSpaceDiffuseFilter, "SSGI diffuse filter",
                    PipelineResource::ScreenSpaceRawIndirect | PipelineResource::GBufferNormal | PipelineResource::GBufferPosition |
                        PipelineResource::MotionVectors | PipelineResource::ScreenSpaceHistory,
                    PipelineResource::ScreenSpaceFilteredIndirect);
        }
        if (inputs.screenSpaceSpecular) {
            add(RenderPassKind::ScreenSpaceGiSpecular, "Screen-space reflections",
                PipelineResource::GBufferNormal | PipelineResource::GBufferPosition |
                    PipelineResource::GBufferAlbedo | PipelineResource::ScreenSpaceDirectCurrent | worldReflectionReads |
                    (inputs.probeFallbackGi ? PipelineResource::ProbeAtlas : PipelineResource::None),
                PipelineResource::ScreenSpaceRawSpecular);
        }
        if (inputs.screenSpaceGi) {
            PipelineResource compositeReads =
                PipelineResource::ScreenSpaceDirectCurrent |
                (filterDiffuse ? PipelineResource::ScreenSpaceFilteredIndirect : PipelineResource::ScreenSpaceRawIndirect) |
                PipelineResource::ScreenSpaceHistory |
                PipelineResource::MotionVectors |
                PipelineResource::GBufferAlbedo | PipelineResource::GBufferNormal |
                PipelineResource::GBufferPosition | worldReflectionReads;
            if (inputs.probeFallbackGi) compositeReads |= PipelineResource::ProbeAtlas;
            if (inputs.screenSpaceSpecular || inputs.hardwareReflection)
                compositeReads = compositeReads | PipelineResource::ScreenSpaceRawSpecular;
            add(RenderPassKind::ScreenSpaceGiComposite, "SSGI composite",
                compositeReads,
                rasterColor | PipelineResource::ScreenSpaceHistory);
        }
        if (inputs.probeGridGi) {
            auto compositeReads = PipelineResource::ScreenSpaceDirectCurrent |
                PipelineResource::GBufferAlbedo | PipelineResource::GBufferNormal |
                PipelineResource::GBufferPosition;
            if (inputs.updateProbeGrid) compositeReads |= diffuseAtlas;
            if (inputs.hardwareProbeGi) compositeReads |= PipelineResource::ProbeDepthMoments;
            compositeReads |= worldReflectionReads;
            if (inputs.screenSpaceSpecular || inputs.hardwareReflection)
                compositeReads |= PipelineResource::ScreenSpaceRawSpecular;
            add(RenderPassKind::ProbeComposite, "DDGI composite", compositeReads, rasterColor);
        }
    } else {
        // The background writes the first colour; geometry draws on top of it,
        // so SceneColor is both an input and an output of the geometry pass.
        add(RenderPassKind::ForwardBackground, "Forward background",
            PipelineResource::None, rasterColor | PipelineResource::SceneDepth);
        add(RenderPassKind::ForwardGeometry, "Forward geometry / debug",
            directLightingReads | rasterColor | PipelineResource::SceneDepth,
            rasterColor | PipelineResource::SceneDepth);
    }

    // A resolved hardware image replaces the raster colour after lighting.
    // DDGI and SSGI consume hardware probe or reflection resources in their
    // raster composite, while a resolved path-traced image replaces raster colour.
    if (inputs.hardwareTransport && !inputs.hardwareProbeGi && !inputs.hardwareReflection &&
        !inputs.screenSpaceGi) {
        if (inputs.realtimeIndirect) {
            // ResolveRealtimeGi publishes the indirect texture only. A previous
            // full-frame allocation is not a product of the current dispatch.
            pipeline.passes.push_back({RenderPassKind::HardwareResolve, "Hardware image resolve",
                PipelineResource::None, PipelineResource::None, {}, true,
                "Realtime indirect lighting is composited during raster shading."});
        } else {
            add(RenderPassKind::HardwareResolve, "Hardware image resolve",
                PipelineResource::HardwareImage, rasterColor);
        }
    }

    if (inputs.depthOfField) {
        add(RenderPassKind::DepthOfFieldCopy, "Depth of field source copy",
            rasterColor, PipelineResource::DepthOfFieldSource);
        add(RenderPassKind::DepthOfField, "Screen-space depth of field",
            PipelineResource::DepthOfFieldSource | PipelineResource::SceneDepth,
            rasterColor);
    }

    if (inputs.antiAliasing) {
        add(RenderPassKind::AntiAliasing, inputs.temporalAntiAliasing ? "TAA resolve" : "FXAA resolve",
            rasterColor | PipelineResource::SceneDepth | (inputs.temporalAntiAliasing
                ? PipelineResource::PreviousAntiAliasingHistory : PipelineResource::None),
            inputs.temporalAntiAliasing ? PipelineResource::AntiAliasingHistory : PipelineResource::SceneColor);
        if (inputs.temporalAntiAliasing)
            add(RenderPassKind::AntiAliasingPresent, "TAA present",
                PipelineResource::AntiAliasingHistory, PipelineResource::SceneColor);
    }

    if (inputs.selectionOutline) {
        add(RenderPassKind::SelectionMask, "Selection masks",
            PipelineResource::SceneDepth, PipelineResource::SelectionMask);
        add(RenderPassKind::SelectionComposite, "Selection composite",
            PipelineResource::SceneColor | PipelineResource::SceneDepth |
                PipelineResource::SelectionMask,
            PipelineResource::SceneColor);
    }

    if (inputs.giDebugProbes && inputs.updateProbeGrid) {
        add(RenderPassKind::GiDebugOverlay, "GI probe debug overlay",
            PipelineResource::SceneColor | PipelineResource::SceneDepth | diffuseAtlas, PipelineResource::SceneColor);
    }

    if (inputs.frameCapture) {
        PipelineResource reads = PipelineResource::SceneColor | PipelineResource::SceneDepth;
        if (inputs.path == RenderPath::Deferred)
            reads |= PipelineResource::GBufferAlbedo | PipelineResource::GBufferNormal |
                PipelineResource::GBufferPosition;
        // Selected pass images were copied at that boundary. The terminal
        // transaction publishes them without reading the final attachments.
        add(RenderPassKind::FrameCapture, "Frame capture",
            inputs.capturePassBoundary ? PipelineResource::None : reads, PipelineResource::FrameCapture);
    }
    return pipeline;
}

namespace {

constexpr auto knownResources = [] {
    PipelineResource mask = PipelineResource::None;
    for (const auto& item : resourceNames) mask |= item.resource;
    return mask;
}();

PipelineValidation validateDeclarations(const RenderPipeline& pipeline) {
    PipelineValidation result;
    if (pipeline.passes.size() > maxGraphPasses) return {false, "Render graph exceeds the pass budget."};
    if (pipeline.path != RenderPath::Forward && pipeline.path != RenderPath::Deferred)
        return {false, "Unknown render path."};
    if (!contains(PipelineResource::PreviousAntiAliasingHistory | PipelineResource::ScreenSpaceHistory |
            PipelineResource::ProbeHistory, pipeline.resetInputs))
        return {false, "Only imported temporal histories can be reset."};
    if (pipeline.passes.empty()) {
        result.valid = false;
        result.error = "the pipeline declares no passes.";
        return result;
    }

    // Frame inputs exist before the pass list starts.
    PipelineResource available = pipelineFrameInputs;
    std::vector<std::string_view> names;
    bool hasGBuffer = false, hasDeferredLighting = false;
    bool hasForwardBackground = false, hasForwardGeometry = false;
    names.reserve(pipeline.passes.size());
    for (std::size_t index = 0; index < pipeline.passes.size(); ++index) {
        const auto& pass = pipeline.passes[index];
        const auto prefix = [&] { return "pass " + std::to_string(index + 1) + " ('" + pass.name + "') "; };
        if (std::string_view(toString(pass.kind)) == "Unknown")
            return {false, prefix() + "has an unknown stage kind."};
        if (!contains(knownResources, pass.reads | pass.writes))
            return {false, prefix() + "declares an unknown resource bit."};
        if (pass.kind == RenderPassKind::FrameCapture && index + 1 != pipeline.passes.size())
            return {false, prefix() + "must be the terminal capture transaction."};
        if (pass.name.empty()) {
            result.valid = false;
            result.error = prefix() + "has no diagnostic name.";
            return result;
        }
        for (const auto existing : names) {
            if (existing == pass.name) {
                result.valid = false;
                result.error = prefix() + "reuses the pass name '" + pass.name + "'.";
                return result;
            }
        }
        names.push_back(pass.name);
        if (pass.skipped) {
            if (pass.reason.empty() || (pass.reads | pass.writes) != PipelineResource::None ||
                pass.kind == RenderPassKind::FrameCapture)
                return {false, prefix() + "has an inconsistent skip reason or resource usage."};
            continue;
        }
        if (pass.writes == PipelineResource::None &&
            (pass.kind != RenderPassKind::HardwareTransport || pass.reason.empty())) {
            result.valid = false;
            result.error = prefix() + "writes no GPU resource.";
            return result;
        }
        const auto missing = static_cast<std::uint64_t>(pass.reads) &
            ~static_cast<std::uint64_t>(available);
        if (missing != 0) {
            result.valid = false;
            result.error = prefix() + "reads " +
                describePipelineResources(static_cast<PipelineResource>(missing)) +
                " before any earlier pass produces it.";
            return result;
        }
        if (isForwardOnly(pass.kind)) {
            if (pipeline.path == RenderPath::Deferred) {
                result.valid = false;
                result.error = prefix() + "is a Forward pass inside a Deferred pipeline.";
                return result;
            }
        }
        if (isDeferredOnly(pass.kind) && pipeline.path == RenderPath::Forward) {
            result.valid = false;
            result.error = prefix() + "is a Deferred pass inside a Forward pipeline.";
            return result;
        }
        switch (pass.kind) {
        case RenderPassKind::GBuffer: hasGBuffer = true; break;
        case RenderPassKind::ProbeLinearSource:
        case RenderPassKind::DeferredLighting: hasDeferredLighting = true; break;
        case RenderPassKind::ForwardBackground: hasForwardBackground = true; break;
        case RenderPassKind::ForwardGeometry: hasForwardGeometry = true; break;
        default: break;
        }
        available |= pass.writes;
    }

    if (!contains(available, PipelineResource::SceneColor)) {
        result.valid = false;
        result.error = "no pass produces SceneColor, the image the caller presents.";
        return result;
    }
    if (pipeline.path == RenderPath::Deferred) {
        if (!hasGBuffer) {
            result.valid = false;
            result.error = "the Deferred pipeline declares no G-Buffer pass.";
        } else if (!hasDeferredLighting) {
            result.valid = false;
            result.error = "the Deferred pipeline declares no deferred lighting pass.";
        }
    } else if (!hasForwardBackground) {
        result.valid = false;
        result.error = "the Forward pipeline declares no background pass.";
    } else if (!hasForwardGeometry) {
        result.valid = false;
        result.error = "the Forward pipeline declares no geometry pass.";
    }
    return result;
}

using Prerequisites = std::array<std::uint64_t, maxGraphPasses>;

// Every access binds to the most recent logical version. In particular, a
// load-and-store pass reads vN before it publishes vN+1, never its own output.
// Readers keep the previous contents alive until the next overwrite is safe.
void buildDependencies(RenderGraph& graph, Prerequisites& prerequisites) {
    const auto& passes = graph.pipeline.passes;
    std::array<std::uint32_t, 64> current;
    current.fill(noGraphPass);
    auto& versions = graph.versions;
    const auto edge = [&](std::uint32_t from, std::uint32_t to, RenderDependencyKind kind,
                          const RenderResourceVersion& value = {}) {
        prerequisites[to] |= 1ull << from;
        graph.dependencies.push_back({from, to, kind, value.resource, value.version});
    };
    for (std::uint32_t index = 0; index < passes.size(); ++index) {
        const auto& pass = passes[index];
        if (pass.after) {
            std::uint32_t predecessor = noGraphPass;
            for (std::uint32_t i = 0; i < passes.size(); ++i) {
                if (passes[i].kind != *pass.after) continue;
                if (predecessor != noGraphPass) {
                    graph.error = pass.name + " has an ambiguous ordering dependency on " + toString(*pass.after) + ".";
                    return;
                }
                predecessor = i;
            }
            if (predecessor == noGraphPass) {
                graph.error = pass.name + " requires a missing pass: " + toString(*pass.after) + ".";
                return;
            }
            edge(predecessor, index, RenderDependencyKind::Order);
        }
        auto mask = static_cast<std::uint64_t>(pass.reads | pass.writes);
        while (mask) {
            const unsigned bit = std::countr_zero(mask);
            const auto resource = static_cast<PipelineResource>(1ull << bit);
            mask &= mask - 1;
            auto& latest = current[bit];
            if (contains(pass.reads, resource)) {
                if (latest == noGraphPass) {
                    // validateDeclarations has already rejected missing
                    // producers unless this is an imported frame input.
                    latest = static_cast<std::uint32_t>(versions.size());
                    versions.push_back({resource, 0, noGraphPass, index, index});
                    versions.back().initialized = !contains(graph.pipeline.resetInputs, resource);
                }
                auto& input = versions[latest];
                if (input.producer != noGraphPass)
                    edge(input.producer, index, RenderDependencyKind::ReadAfterWrite, input);
                input.readers |= 1ull << index;
                input.lastUse = index;
            }
            if (!contains(pass.writes, resource)) continue;
            std::uint32_t next = 1;
            if (latest != noGraphPass) {
                const auto& previous = versions[latest];
                next = previous.version + 1;
                if (previous.producer != noGraphPass)
                    edge(previous.producer, index, RenderDependencyKind::WriteAfterWrite, previous);
                for (auto readers = previous.readers & ~(1ull << index); readers; readers &= readers - 1)
                    edge(std::countr_zero(readers), index, RenderDependencyKind::WriteAfterRead, previous);
            }
            latest = static_cast<std::uint32_t>(versions.size());
            versions.push_back({resource, next, index, index, index});
        }
        if (pass.kind == RenderPassKind::FrameCapture) {
            // Snapshot publication also freezes command/event metadata for
            // passes which are not producers of the selected images.
            for (std::uint32_t i = 0; i < index; ++i)
                if (!(prerequisites[index] & (1ull << i))) edge(i, index, RenderDependencyKind::Order);
        }
    }
    for (const auto latest : current) {
        if (latest == noGraphPass) continue;
        auto& value = versions[latest];
        if (value.producer == noGraphPass) continue;
        switch (value.resource) {
        case PipelineResource::SceneColor: value.exported = RenderGraphExport::Display; break;
        case PipelineResource::FrameCapture: value.exported = RenderGraphExport::Capture; break;
        case PipelineResource::AntiAliasingHistory:
        case PipelineResource::ScreenSpaceHistory:
        case PipelineResource::ProbeHistory:
        case PipelineResource::WorldProbeRadiance:
            value.exported = RenderGraphExport::History;
            break;
        case PipelineResource::ProbeAtlas:
            if (contains(passes[value.producer].reads, PipelineResource::WorldProbeScene))
                value.exported = RenderGraphExport::History;
            break;
        default: break;
        }
    }
}

} // namespace

RenderGraph compileRenderGraph(RenderPipeline pipeline) {
    RenderGraph graph;
    const auto validation = validateDeclarations(pipeline);
    if (!validation.valid) {
        graph.error = validation.error;
        return graph;
    }
    graph.pipeline = std::move(pipeline);
    auto& passes = graph.pipeline.passes;
    graph.versions.reserve(passes.size() * 3);
    graph.dependencies.reserve(passes.size() * 3);
    Prerequisites prerequisites{};
    buildDependencies(graph, prerequisites);
    if (!graph.error.empty()) {
        RenderGraph failed;
        failed.error = std::move(graph.error);
        return failed;
    }

    // Stable topological sort. Equal-priority independent jobs retain their
    // registration order, so adding diagnostics does not perturb GPU work.
    std::array<std::uint32_t, maxGraphPasses> order{};
    std::uint64_t ready = 0;
    bool reordered = false;
    for (std::uint32_t slot = 0; slot < passes.size(); ++slot) {
        std::uint32_t selected = noGraphPass;
        for (std::uint32_t i = 0; i < passes.size(); ++i) {
            if (!(ready & (1ull << i)) && !(prerequisites[i] & ~ready)) {
                selected = i;
                break;
            }
        }
        if (selected == noGraphPass) {
            RenderGraph failed;
            failed.error = "Render graph dependency cycle blocks:";
            for (std::uint32_t i = 0; i < passes.size(); ++i)
                if (!(ready & (1ull << i))) failed.error += " " + passes[i].name;
            return failed;
        }
        ready |= 1ull << selected;
        order[slot] = selected;
        reordered |= selected != slot;
    }
    if (reordered) {
        auto unsorted = std::move(passes);
        passes.clear();
        passes.reserve(unsorted.size());
        for (std::uint32_t i = 0; i < unsorted.size(); ++i)
            passes.push_back(std::move(unsorted[order[i]]));
        // Publish lifetimes and every edge in execution coordinates.
        graph.versions.clear();
        graph.dependencies.clear();
        prerequisites.fill(0);
        buildDependencies(graph, prerequisites);
    }
    return graph;
}

PipelineValidation validatePipeline(const RenderPipeline& pipeline) {
    auto graph = compileRenderGraph(pipeline);
    return {graph.valid(), std::move(graph.error)};
}

const RenderResourceVersion* RenderGraph::versionAt(
    PipelineResource resource, std::uint32_t pass, bool before) const noexcept {
    if (pass >= pipeline.passes.size() || pipeline.passes[pass].skipped) return nullptr;
    for (auto it = versions.rbegin(); it != versions.rend(); ++it) {
        if (it->resource != resource || it->firstUse > pass) continue;
        if (before && it->producer == pass) continue;
        return &*it;
    }
    return nullptr;
}

const char* toString(RenderDependencyKind kind) noexcept {
    switch (kind) {
    case RenderDependencyKind::ReadAfterWrite: return "RAW";
    case RenderDependencyKind::WriteAfterRead: return "WAR";
    case RenderDependencyKind::WriteAfterWrite: return "WAW";
    case RenderDependencyKind::Order: return "Order";
    }
    return "Unknown";
}

const char* toString(RenderGraphExport target) noexcept {
    switch (target) {
    case RenderGraphExport::Display: return "Display";
    case RenderGraphExport::History: return "History";
    case RenderGraphExport::Capture: return "Capture";
    case RenderGraphExport::None: return "None";
    }
    return "Unknown";
}

std::string describePipeline(const RenderPipeline& pipeline) {
    std::string result = std::string("[") + toString(pipeline.path) + "] " +
        std::to_string(pipeline.passes.size()) + " passes\n";
    for (std::size_t index = 0; index < pipeline.passes.size(); ++index) {
        const auto& pass = pipeline.passes[index];
        result += "  " + std::to_string(index + 1) + ". " + std::string(pass.name) +
            " | reads: " + describePipelineResources(pass.reads) +
            " | writes: " + describePipelineResources(pass.writes) + "\n";
    }
    return result;
}

} // namespace rae::renderer
