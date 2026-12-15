#include "RestArtEngine/Renderer/RenderFeatures.h"
#include "RestArtEngine/Renderer/RenderPipeline.h"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace rae::renderer;
unsigned checks = 0;

void require(bool condition, const std::string& message) {
    ++checks;
    if (!condition) throw std::runtime_error(message);
}

PipelineBuildInputs inputs(RenderPath path) {
    PipelineBuildInputs result;
    result.path = path;
    result.rasterShadowMap = true;
    return result;
}

const RenderPassDeclaration& passAt(const RenderPipeline& pipeline, std::size_t index) {
    require(index < pipeline.passes.size(), "Pass index out of range.");
    return pipeline.passes[index];
}

bool hasKind(const RenderPipeline& pipeline, RenderPassKind kind) {
    for (const auto& pass : pipeline.passes)
        if (pass.kind == kind) return true;
    return false;
}

std::size_t indexOf(const RenderPipeline& pipeline, RenderPassKind kind) {
    for (std::size_t index = 0; index < pipeline.passes.size(); ++index)
        if (pipeline.passes[index].kind == kind) return index;
    return pipeline.passes.size();
}

void deferredBaseline() {
    auto build = inputs(RenderPath::Deferred);
    const auto pipeline = buildScenePipeline(build);
    require(pipeline.passes.size() == 3, "A plain Deferred frame is three passes.");
    require(passAt(pipeline, 0).kind == RenderPassKind::ShadowMap, "Shadow map must run first.");
    require(passAt(pipeline, 1).kind == RenderPassKind::GBuffer, "G-Buffer must follow the shadow map.");
    require(passAt(pipeline, 2).kind == RenderPassKind::DeferredLighting, "Lighting must follow the G-Buffer.");
    require(passAt(pipeline, 2).name == "Deferred lighting / debug", "Deferred lighting pass label changed.");
    require(contains(passAt(pipeline, 2).reads, PipelineResource::GBufferAlbedo) &&
        contains(passAt(pipeline, 2).reads, PipelineResource::GBufferNormal) &&
        contains(passAt(pipeline, 2).reads, PipelineResource::GBufferPosition),
        "Deferred lighting must declare the three G-buffer inputs.");
    require(contains(passAt(pipeline, 2).writes, PipelineResource::SceneColor),
        "Deferred lighting produces SceneColor.");
    require(contains(passAt(pipeline, 1).writes, PipelineResource::SceneDepth),
        "G-Buffer must declare SceneDepth as its output.");
    require(contains(passAt(pipeline, 2).reads, PipelineResource::ShadowMap),
        "With the raster map enabled, lighting consumes it.");
    const auto validation = validatePipeline(pipeline);
    require(validation.valid, "Deferred baseline rejected: " + validation.error);
    const auto text = describePipeline(pipeline);
    require(text.find("[Deferred] 3 passes") == 0, "Pipeline description does not name the path and count.");
    require(text.find("GBuffer") != std::string::npos &&
        text.find("Deferred lighting / debug") != std::string::npos,
        "Pipeline description is missing pass labels.");
}

void forwardBaseline() {
    auto build = inputs(RenderPath::Forward);
    const auto pipeline = buildScenePipeline(build);
    require(pipeline.passes.size() == 3, "A plain Forward frame is three passes.");
    require(passAt(pipeline, 1).kind == RenderPassKind::ForwardBackground, "Forward draws the background first.");
    require(passAt(pipeline, 2).kind == RenderPassKind::ForwardGeometry, "Forward geometry follows the background.");
    require(contains(passAt(pipeline, 2).reads, PipelineResource::SceneColor),
        "Forward geometry must read the background colour it composites onto.");
    require(contains(passAt(pipeline, 2).writes, PipelineResource::SceneDepth),
        "Forward geometry owns the scene depth.");
    const auto validation = validatePipeline(pipeline);
    require(validation.valid, "Forward baseline rejected: " + validation.error);
}

void disabledShadowMap() {
    auto build = inputs(RenderPath::Deferred);
    build.rasterShadowMap = false;
    const auto pipeline = buildScenePipeline(build);
    require(!hasKind(pipeline, RenderPassKind::ShadowMap), "No shadow map pass may be declared when it does not run.");
    require(!contains(passAt(pipeline, 1).reads, PipelineResource::ShadowMap),
        "Lighting must not declare a shadow map it cannot read.");
    require(validatePipeline(pipeline).valid, "Pipeline without a shadow map is inconsistent.");
}

void analyticRayInputs() {
    auto build = inputs(RenderPath::Deferred);
    build.rayTriangleScene = true;
    const auto pipeline = buildScenePipeline(build);
    require(contains(passAt(pipeline, 2).reads, PipelineResource::RayTriangleScene),
        "Analytic ray effects must declare the triangle scene input.");
    require(validatePipeline(pipeline).valid, "Ray pipeline is inconsistent.");
}

void screenSpaceGiInputs() {
    auto build = inputs(RenderPath::Deferred);
    build.screenSpaceGi = true;
    const auto pipeline = buildScenePipeline(build);
    const auto trace = indexOf(pipeline, RenderPassKind::ScreenSpaceGi);
    const auto composite = indexOf(pipeline, RenderPassKind::ScreenSpaceGiComposite);
    require(trace < pipeline.passes.size() && composite < pipeline.passes.size(),
        "SSGI trace/composite passes are missing.");
    const auto linear = indexOf(pipeline, RenderPassKind::ProbeLinearSource);
    require(linear < pipeline.passes.size(), "SSGI linear direct source pass missing.");
    require(contains(passAt(pipeline, linear).writes, PipelineResource::ProbeLinearRadiance),
        "SSGI linear source must publish linear radiance.");
    require(contains(passAt(pipeline, trace).reads, PipelineResource::ProbeLinearRadiance),
        "SSGI trace must declare the linear direct radiance it integrates.");
    require(contains(passAt(pipeline, trace).writes, PipelineResource::ScreenSpaceRawIndirect),
        "SSGI trace must publish raw indirect.");
    require(contains(passAt(pipeline, composite).reads, PipelineResource::ScreenSpaceRawIndirect) &&
        contains(passAt(pipeline, composite).reads, PipelineResource::ScreenSpaceHistory) &&
        contains(passAt(pipeline, composite).reads, PipelineResource::ScreenSpaceDirectCurrent),
        "SSGI composite must consume linear direct, raw indirect and denoised history.");
    require(contains(passAt(pipeline, composite).reads, PipelineResource::GBufferAlbedo),
        "SSGI composite must read receiver albedo.");
    require(contains(passAt(pipeline, composite).writes, PipelineResource::ScreenSpaceHistory),
        "SSGI composite must publish the next indirect history.");
    require(validatePipeline(pipeline).valid, "SSGI pipeline is inconsistent.");
    build.probeFallbackGi = true;
    const auto software = buildScenePipeline(build);
    const auto filter = indexOf(software, RenderPassKind::ScreenSpaceDiffuseFilter);
    require(indexOf(software, RenderPassKind::ScreenSpaceGi) < filter &&
        filter < indexOf(software, RenderPassKind::ScreenSpaceGiComposite) &&
        contains(passAt(software, filter).writes, PipelineResource::ScreenSpaceFilteredIndirect) &&
        contains(passAt(software, indexOf(software, RenderPassKind::ScreenSpaceGiComposite)).reads,
            PipelineResource::ScreenSpaceFilteredIndirect) && validatePipeline(software).valid,
        "Software SSGI must reconstruct diffuse before the full-resolution composite.");
    build.screenSpaceDiffuse = false;
    require(!hasKind(buildScenePipeline(build), RenderPassKind::ScreenSpaceDiffuseFilter),
        "Specular-only rendering must skip the diffuse filter.");
}

void probeGridInputs() {
    auto build = inputs(RenderPath::Deferred);
    build.probeGridGi = true;
    const auto pipeline = buildScenePipeline(build);
    const auto rayTrace = indexOf(pipeline, RenderPassKind::ProbeRayTrace);
    require(rayTrace < pipeline.passes.size() &&
        contains(passAt(pipeline, rayTrace).reads, PipelineResource::ProbeHistory),
        "Screen probe scheduling must read the raw per-probe change estimate.");
    require(!hasKind(pipeline, RenderPassKind::DeferredLighting),
        "GI linear source must shade the deferred G-buffer only once.");
    const auto update = indexOf(pipeline, RenderPassKind::ProbeUpdate);
    require(update < pipeline.passes.size(), "DDGI probe update pass missing.");
    const auto filter = indexOf(pipeline, RenderPassKind::ProbeSpatialFilter);
    require(update < filter && filter < indexOf(pipeline, RenderPassKind::ProbeComposite) &&
        contains(passAt(pipeline, update).writes, PipelineResource::ProbeHistory) &&
        contains(passAt(pipeline, filter).reads, PipelineResource::ProbeHistory |
            PipelineResource::GBufferPosition | PipelineResource::GBufferNormal) &&
        contains(passAt(pipeline, filter).writes, PipelineResource::ProbeAtlas),
        "Filter the new raw probe history into a separate atlas before shading.");
    const auto linear = indexOf(pipeline, RenderPassKind::ProbeLinearSource);
    require(linear < pipeline.passes.size(), "DDGI linear source pass missing.");
    require(contains(passAt(pipeline, linear).writes, PipelineResource::ProbeLinearRadiance),
        "DDGI linear source must publish linear direct radiance.");
    const auto composite = indexOf(pipeline, RenderPassKind::ProbeComposite);
    require(composite < pipeline.passes.size(), "DDGI composite pass missing.");
    require(contains(passAt(pipeline, composite).reads, PipelineResource::ProbeAtlas) &&
        contains(passAt(pipeline, composite).reads, PipelineResource::ScreenSpaceDirectCurrent) &&
        contains(passAt(pipeline, composite).writes, PipelineResource::SceneColor),
        "DDGI composite must add the atlas to the linear direct radiance.");
    require(composite > update, "DDGI composite must run after the probe update.");
    require(validatePipeline(pipeline).valid, "DDGI pipeline is inconsistent.");
    build.giDebugProbes = true;
    const auto debugPipeline = buildScenePipeline(build);
    const auto overlay = indexOf(debugPipeline, RenderPassKind::GiDebugOverlay);
    require(overlay < debugPipeline.passes.size(), "GI probe debug overlay pass missing.");
    require(contains(passAt(debugPipeline, overlay).reads, PipelineResource::ProbeAtlas) &&
        contains(passAt(debugPipeline, overlay).writes, PipelineResource::SceneColor),
        "GI probe debug overlay must sample the atlas and draw into the scene colour.");
    require(validatePipeline(debugPipeline).valid, "GI probe debug pipeline is inconsistent.");
    build.worldProbeGi = true;
    for (const bool dirty : {true, false}) {
        build.worldProbeLightingDirty = dirty;
        const auto world = buildScenePipeline(build);
        const auto trace = indexOf(world, RenderPassKind::ProbeRayTrace);
        const auto project = indexOf(world, RenderPassKind::ProbeUpdate);
        const auto filterWorld = indexOf(world, RenderPassKind::ProbeSpatialFilter);
        require(hasKind(world, RenderPassKind::WorldProbeLighting) == dirty &&
            (!dirty || indexOf(world, RenderPassKind::WorldProbeLighting) < trace),
            "World lighting is reinjected before ray tracing only when its cache is dirty.");
        require(passAt(world, trace).reads == (PipelineResource::WorldProbeScene | PipelineResource::WorldProbeRadiance) &&
            trace < project && project < filterWorld && filterWorld < indexOf(world, RenderPassKind::ProbeComposite) &&
            passAt(world, project).writes == PipelineResource::ProbeHistory &&
            passAt(world, filterWorld).reads == (PipelineResource::ProbeHistory | PipelineResource::WorldProbeScene) &&
            passAt(world, filterWorld).writes == PipelineResource::ProbeAtlas,
            "World probes must filter raw temporal SH against world geometry into a separate atlas.");
        require(!hasKind(world, RenderPassKind::HardwareTransport) &&
            contains(passAt(world, indexOf(world, RenderPassKind::ProbeComposite)).reads, PipelineResource::ProbeAtlas) &&
            contains(passAt(world, indexOf(world, RenderPassKind::GiDebugOverlay)).reads, PipelineResource::ProbeAtlas) &&
            validatePipeline(world).valid, "World probes render and debug their atlas independently of screen/DXR transport.");
    }
    build.worldProbeAtlasCached = true;
    build.worldProbeLightingDirty = false;
    const auto reused = buildScenePipeline(build);
    require(validatePipeline(reused).valid && !hasKind(reused, RenderPassKind::ProbeRayTrace) &&
        !hasKind(reused, RenderPassKind::ProbeUpdate) && !hasKind(reused, RenderPassKind::WorldProbeLighting) &&
        !hasKind(reused, RenderPassKind::ProbeSpatialFilter) &&
        contains(passAt(reused, indexOf(reused, RenderPassKind::ProbeComposite)).reads, PipelineResource::CachedWorldProbeAtlas) &&
        contains(passAt(reused, indexOf(reused, RenderPassKind::GiDebugOverlay)).reads, PipelineResource::CachedWorldProbeAtlas),
        "A completed filtered world atlas feeds composition and debug without repeating the filter or transport.");
    build.worldProbeLightingDirty = true;
    const auto changed = buildScenePipeline(build);
    require(hasKind(changed, RenderPassKind::WorldProbeLighting) && hasKind(changed, RenderPassKind::ProbeRayTrace) &&
        hasKind(changed, RenderPassKind::ProbeUpdate) && validatePipeline(changed).valid,
        "World lighting edits must override a cached world atlas in the current frame.");
}

void hybridDiffuseTransport() {
    PipelineBuildInputs inputs;
    inputs.screenSpaceGi = inputs.hybridDiffuse = true;
    for (const bool diffuse : {true, false}) {
        for (const bool dirty : {true, false}) {
            inputs.worldProbeLightingDirty = dirty;
            inputs.screenSpaceDiffuse = diffuse;
            const auto pipeline = buildScenePipeline(inputs);
            const auto trace = indexOf(pipeline, RenderPassKind::ScreenSpaceGi);
            const auto cache = PipelineResource::WorldProbeScene | PipelineResource::WorldProbeRadiance;
            require(validatePipeline(pipeline).valid && hasKind(pipeline, RenderPassKind::WorldProbeLighting) == (diffuse && dirty) &&
                (!diffuse || !dirty || indexOf(pipeline, RenderPassKind::WorldProbeLighting) < trace),
                "Only dirty hybrid surface lighting runs before the trace.");
            require(contains(passAt(pipeline, trace).reads, cache) == diffuse &&
                hasKind(pipeline, RenderPassKind::ScreenSpaceDiffuseFilter) == diffuse &&
                !hasKind(pipeline, RenderPassKind::ProbeUpdate),
                "Hybrid GI consumes the surface cache without double-counting a diffuse probe volume.");
        }
    }
    FeatureRequests request;
    request.globalIllumination = GlobalIlluminationMethod::Hybrid;
    require(evaluateRenderFeatures(request, {}).isActive(RenderFeature::HybridGI), "Hybrid GI is available without DXR.");
    request.path = RenderPath::Forward;
    require(evaluateRenderFeatures(request, {}).at(RenderFeature::HybridGI).state == FeatureState::BlockedByDependency,
        "Forward reports the hybrid G-buffer dependency.");
}

void probeGridReflections() {
    auto build = inputs(RenderPath::Deferred);
    build.probeGridGi = true;
    build.screenSpaceSpecular = true;
    auto pipeline = buildScenePipeline(build);
    auto reflections = indexOf(pipeline, RenderPassKind::ScreenSpaceGiSpecular);
    auto composite = indexOf(pipeline, RenderPassKind::ProbeComposite);
    require(indexOf(pipeline, RenderPassKind::ProbeLinearSource) < reflections && reflections < composite,
        "DDGI screen reflections must use the shaded scene before probe-grid composition.");
    require(contains(passAt(pipeline, reflections).reads, PipelineResource::ScreenSpaceDirectCurrent) &&
        !contains(passAt(pipeline, reflections).reads, PipelineResource::ProbeLinearRadiance),
        "DDGI screen reflection hits need visible scene radiance, including direct specular.");
    require(contains(passAt(pipeline, composite).reads, PipelineResource::ProbeAtlas | PipelineResource::ScreenSpaceRawSpecular),
        "The DDGI composite must combine probe diffuse and screen-space reflections.");
    require(!hasKind(pipeline, RenderPassKind::ScreenSpaceGi) && validatePipeline(pipeline).valid,
        "DDGI plus SSR must execute without an SSGI trace.");

    build.hardwareTransport = build.hardwareProbeGi = build.hardwareReflection = true;
    build.screenSpaceSpecular = false;
    pipeline = buildScenePipeline(build);
    const auto transport = indexOf(pipeline, RenderPassKind::HardwareTransport);
    const auto sharedOutputs = PipelineResource::ProbeAtlas | PipelineResource::ProbeDepthMoments |
        PipelineResource::ScreenSpaceRawSpecular;
    require(contains(passAt(pipeline, transport).writes, sharedOutputs) &&
        contains(passAt(pipeline, indexOf(pipeline, RenderPassKind::ProbeComposite)).reads, sharedOutputs),
        "Combined DXR must publish the probe atlas, moments and scene reflections.");
    require(!hasKind(pipeline, RenderPassKind::ScreenSpaceGiSpecular) &&
        !hasKind(pipeline, RenderPassKind::WorldProbeLighting) &&
        !contains(passAt(pipeline, indexOf(pipeline, RenderPassKind::ProbeComposite)).reads, PipelineResource::WorldProbeScene) &&
        !hasKind(pipeline, RenderPassKind::HardwareResolve) && validatePipeline(pipeline).valid,
        "DDGI plus DXR reflections must composite without SSR or a hardware image resolve.");

    build.updateProbeGrid = false;
    build.hardwareProbeGi = false;
    pipeline = buildScenePipeline(build);
    const auto reflectiveReads = passAt(pipeline, indexOf(pipeline, RenderPassKind::ProbeComposite)).reads;
    require(!contains(reflectiveReads, PipelineResource::ProbeAtlas) &&
        !contains(reflectiveReads, PipelineResource::ProbeDepthMoments) &&
        contains(reflectiveReads, PipelineResource::ScreenSpaceRawSpecular),
        "A DDGI reflection-only frame must need only the reflection term.");
    require(!hasKind(pipeline, RenderPassKind::ProbeUpdate) && validatePipeline(pipeline).valid,
        "DXR reflections must work without a probe update.");

    build.hardwareTransport = build.hardwareReflection = false;
    build.screenSpaceSpecular = true;
    pipeline = buildScenePipeline(build);
    require(hasKind(pipeline, RenderPassKind::ScreenSpaceGiSpecular) &&
        !hasKind(pipeline, RenderPassKind::ProbeRayTrace) && !hasKind(pipeline, RenderPassKind::ProbeUpdate) &&
        validatePipeline(pipeline).valid, "SSR must also work without a probe update.");
    build.worldReflectionFallback = true;
    build.rasterShadowMap = true;
    const auto worldInputs = PipelineResource::WorldProbeScene | PipelineResource::WorldProbeRadiance;
    for (const bool dirty : {true, false}) {
        build.worldProbeLightingDirty = dirty;
        pipeline = buildScenePipeline(build);
        require(hasKind(pipeline, RenderPassKind::WorldProbeLighting) == dirty &&
            !hasKind(pipeline, RenderPassKind::ProbeRayTrace) && !hasKind(pipeline, RenderPassKind::ProbeUpdate) &&
            contains(passAt(pipeline, indexOf(pipeline, RenderPassKind::ScreenSpaceGiSpecular)).reads, worldInputs) &&
            contains(passAt(pipeline, indexOf(pipeline, RenderPassKind::ProbeComposite)).reads, worldInputs) &&
            validatePipeline(pipeline).valid, "World reflection-only frames must reuse surface lighting independently of diffuse probes.");
    }
}

void sharedSoftwareReflections() {
    for (const bool ssgi : {true, false}) {
        auto build = inputs(RenderPath::Deferred);
        build.screenSpaceGi = ssgi;
        build.probeGridGi = !ssgi;
        build.hardwareTransport = build.hardwareProbeGi = !ssgi;
        build.screenSpaceSpecular = true;
        build.worldProbeLightingDirty = true;
        const auto compositeKind = ssgi ? RenderPassKind::ScreenSpaceGiComposite : RenderPassKind::ProbeComposite;
        for (const bool primitive : {true, false}) {
            build.primitiveReflections = primitive;
            build.worldReflectionFallback = !primitive;
            build.probeFallbackGi = ssgi && !primitive;
            const auto pipeline = buildScenePipeline(build);
            const auto specular = indexOf(pipeline, RenderPassKind::ScreenSpaceGiSpecular);
            const auto composite = indexOf(pipeline, compositeKind);
            require(validatePipeline(pipeline).valid &&
                indexOf(pipeline, RenderPassKind::ProbeLinearSource) < specular && specular < composite,
                "Software reflections must trace the current HDR source before GI composition.");
            require(hasKind(pipeline, RenderPassKind::WorldProbeLighting) == !primitive &&
                (primitive || indexOf(pipeline, RenderPassKind::WorldProbeLighting) < specular),
                "Mixed geometry needs fresh voxel lighting; analytic scenes can skip the voxel pass.");
            for (const auto pass : {specular, composite}) {
                const auto reads = passAt(pipeline, pass).reads;
                require(contains(reads, PipelineResource::ScreenSpaceDirectCurrent) &&
                    !contains(reads, PipelineResource::ProbeLinearRadiance) &&
                    contains(reads, PipelineResource::ShadowMap) == primitive &&
                    contains(reads, PipelineResource::WorldProbeScene) == !primitive &&
                    contains(reads, PipelineResource::WorldProbeRadiance) == !primitive,
                    "Rough and mirror reflections must declare the same HDR source and active world inputs.");
            }
            require(contains(passAt(pipeline, specular).writes, PipelineResource::ScreenSpaceRawSpecular) &&
                contains(passAt(pipeline, composite).reads, PipelineResource::ScreenSpaceRawSpecular),
                "Software reflections must publish the rough specular term for composition.");
            if (ssgi) {
                const auto diffuseReads = passAt(pipeline, indexOf(pipeline, RenderPassKind::ScreenSpaceGi)).reads;
                require(contains(diffuseReads, PipelineResource::ProbeLinearRadiance) &&
                    !contains(diffuseReads, PipelineResource::ScreenSpaceDirectCurrent) &&
                    !contains(diffuseReads, PipelineResource::WorldProbeRadiance) &&
                    contains(passAt(pipeline, composite).reads, build.probeFallbackGi ?
                        PipelineResource::ScreenSpaceFilteredIndirect : PipelineResource::ScreenSpaceRawIndirect),
                    "SSGI diffuse must keep its diffuse bounce source and its own reconstruction.");
            } else {
                const auto probeResources = PipelineResource::ProbeAtlas | PipelineResource::ProbeDepthMoments;
                require(passAt(pipeline, indexOf(pipeline, RenderPassKind::HardwareTransport)).writes == probeResources &&
                    contains(passAt(pipeline, composite).reads, probeResources),
                    "Hardware DDGI probes must coexist with software specular.");
            }
        }
        build.primitiveReflections = true;
        build.worldReflectionFallback = build.rasterShadowMap = false;
        const auto unshadowed = buildScenePipeline(build);
        require(validatePipeline(unshadowed).valid &&
            !contains(passAt(unshadowed, indexOf(unshadowed, RenderPassKind::ScreenSpaceGiSpecular)).reads, PipelineResource::ShadowMap) &&
            !contains(passAt(unshadowed, indexOf(unshadowed, compositeKind)).reads, PipelineResource::ShadowMap),
            "Primitive reflection hits sample sun shadows only when the raster shadow map is available.");
    }
}

void hardwareTransport() {
    auto build = inputs(RenderPath::Deferred);
    build.hardwareTransport = true;
    build.realtimeIndirect = true;
    const auto pipeline = buildScenePipeline(build);
    const auto transport = indexOf(pipeline, RenderPassKind::HardwareTransport);
    require(transport < pipeline.passes.size(), "Hardware transport pass missing.");
    require(transport < indexOf(pipeline, RenderPassKind::GBuffer), "Transport must precede raster shading.");
    require(passAt(pipeline, transport).writes == PipelineResource::IndirectLighting,
        "Realtime transport must declare only the indirect image it publishes.");
    require(contains(passAt(pipeline, transport + 2).reads, PipelineResource::IndirectLighting),
        "Raster lighting must declare the indirect image it consumes.");
    require(hasKind(pipeline, RenderPassKind::HardwareResolve), "Hardware resolve pass missing.");
    require(passAt(pipeline, indexOf(pipeline, RenderPassKind::HardwareResolve)).skipped &&
        !compileRenderGraph(pipeline).versionAt(PipelineResource::HardwareImage, static_cast<std::uint32_t>(transport), false),
        "Realtime GI must not invent a whole-frame DXR output.");
    require(validatePipeline(pipeline).valid, "Hardware pipeline is inconsistent.");
    build.hardwareProbeGi = true;
    build.probeGridGi = true;
    const auto ddgiPipeline = buildScenePipeline(build);
    const auto ddgiTransport = indexOf(ddgiPipeline, RenderPassKind::HardwareTransport);
    require(contains(passAt(ddgiPipeline, ddgiTransport).writes, PipelineResource::ProbeAtlas),
        "Hardware DDGI transport must publish the probe atlas.");
    require(!hasKind(ddgiPipeline, RenderPassKind::ProbeUpdate),
        "Hardware DDGI must not run the raster probe update pass.");
    require(hasKind(ddgiPipeline, RenderPassKind::ProbeLinearSource) &&
        hasKind(ddgiPipeline, RenderPassKind::ProbeComposite),
        "Hardware DDGI must still composite linear direct radiance with SH probe irradiance.");
    require(!hasKind(ddgiPipeline, RenderPassKind::HardwareResolve),
        "Hardware DDGI must leave raster scene colour untouched.");
    const auto ddgiDeferred = indexOf(ddgiPipeline, RenderPassKind::ProbeComposite);
    require(contains(passAt(ddgiPipeline, ddgiDeferred).reads, PipelineResource::ProbeAtlas | PipelineResource::ProbeDepthMoments),
        "Hardware DDGI deferred lighting must read the ray-traced probe atlas.");
    require(validatePipeline(ddgiPipeline).valid, "Hardware DDGI pipeline is inconsistent.");
}

void postChain() {
    auto build = inputs(RenderPath::Deferred);
    build.depthOfField = true;
    build.selectionOutline = true;
    build.frameCapture = true;
    const auto pipeline = buildScenePipeline(build);
    const auto copy = indexOf(pipeline, RenderPassKind::DepthOfFieldCopy);
    const auto dof = indexOf(pipeline, RenderPassKind::DepthOfField);
    const auto mask = indexOf(pipeline, RenderPassKind::SelectionMask);
    const auto composite = indexOf(pipeline, RenderPassKind::SelectionComposite);
    const auto capture = indexOf(pipeline, RenderPassKind::FrameCapture);
    require(copy < dof && passAt(pipeline, copy).reads == PipelineResource::SceneColor &&
        passAt(pipeline, copy).writes == PipelineResource::DepthOfFieldSource &&
        passAt(pipeline, dof).reads == (PipelineResource::DepthOfFieldSource | PipelineResource::SceneDepth) &&
        passAt(pipeline, dof).writes == PipelineResource::SceneColor,
        "Depth of field must read a distinct snapshot and write to scene color.");
    require(dof < mask && mask < composite && composite < capture,
        "Post-processing order must be depth of field, outline, then capture.");
    require(contains(passAt(pipeline, mask).writes, PipelineResource::SelectionMask),
        "The mask pass produces the outline mask.");
    require(contains(passAt(pipeline, composite).reads, PipelineResource::SelectionMask),
        "The composite pass consumes the outline mask.");
    require(validatePipeline(pipeline).valid, "Post-processing pipeline is inconsistent.");
}

void rejectsBrokenDeclarations() {
    {
        RenderPipeline pipeline;
        pipeline.path = RenderPath::Deferred;
        pipeline.passes.push_back({RenderPassKind::DeferredLighting, "Lighting",
            PipelineResource::GBufferAlbedo | PipelineResource::GBufferNormal |
                PipelineResource::GBufferPosition,
            PipelineResource::SceneColor});
        pipeline.passes.push_back({RenderPassKind::GBuffer, "GBuffer",
            PipelineResource::None,
            PipelineResource::GBufferAlbedo | PipelineResource::GBufferNormal |
                PipelineResource::GBufferPosition});
        const auto validation = validatePipeline(pipeline);
        require(!validation.valid, "A consumer before its producer must be rejected.");
        require(validation.error.find("reads") != std::string::npos &&
            validation.error.find("GBufferAlbedo") != std::string::npos,
            "Rejection must name the missing resource: " + validation.error);
    }
    {
        auto build = inputs(RenderPath::Deferred);
        auto pipeline = buildScenePipeline(build);
        pipeline.passes[2].name = "GBuffer";
        const auto validation = validatePipeline(pipeline);
        require(!validation.valid && validation.error.find("reuses") != std::string::npos,
            "Duplicate pass names must be rejected.");
    }
    {
        auto build = inputs(RenderPath::Deferred);
        auto pipeline = buildScenePipeline(build);
        pipeline.passes.push_back({RenderPassKind::ForwardGeometry, "Forward geometry",
            PipelineResource::SceneColor, PipelineResource::SceneColor});
        const auto validation = validatePipeline(pipeline);
        require(!validation.valid && validation.error.find("Forward pass") != std::string::npos,
            "A Forward pass inside a Deferred pipeline must be rejected.");
    }
    {
        RenderPipeline pipeline;
        pipeline.path = RenderPath::Forward;
        pipeline.passes.push_back({RenderPassKind::ForwardGeometry, "Forward geometry",
            PipelineResource::None, PipelineResource::SceneColor});
        const auto validation = validatePipeline(pipeline);
        require(!validation.valid, "A Forward pipeline without a background pass must be rejected.");
    }
}

void antiAliasingChain() {
    for (auto path : {RenderPath::Forward,RenderPath::Deferred}) {
        for (bool temporal : {false,true}) {
            auto build=inputs(path);
            build.depthOfField=true; build.antiAliasing=true; build.temporalAntiAliasing=temporal;
            build.selectionOutline=true; build.frameCapture=true;
            const auto pipeline=buildScenePipeline(build);
            require(validatePipeline(pipeline).valid,"AA pipeline has an unproduced dependency.");
            require(passAt(pipeline, indexOf(pipeline, RenderPassKind::DepthOfFieldCopy)).reads ==
                    PipelineResource::AntiAliasingSource &&
                passAt(pipeline, indexOf(pipeline, RenderPassKind::DepthOfField)).writes ==
                    PipelineResource::AntiAliasingSource,
                "Depth of field must operate on the AA input before either AA resolve.");
            const auto aa=indexOf(pipeline,RenderPassKind::AntiAliasing);
            require(indexOf(pipeline,RenderPassKind::DepthOfField)<aa &&
                aa<indexOf(pipeline,RenderPassKind::SelectionMask),"AA must run after DOF and before editor overlays.");
            require(contains(passAt(pipeline,aa).reads,PipelineResource::AntiAliasingSource),
                "AA must read a distinct source image to avoid read/write aliasing.");
            if (temporal) {
                require(contains(passAt(pipeline,aa).reads,PipelineResource::PreviousAntiAliasingHistory),
                    "TAA needs its previous-frame dependency.");
                const auto present=indexOf(pipeline,RenderPassKind::AntiAliasingPresent);
                require(aa<present && present<indexOf(pipeline,RenderPassKind::SelectionMask),
                    "TAA must publish the new history before overlays.");
                require(contains(passAt(pipeline,present).writes,PipelineResource::SceneColor),
                    "TAA presentation must produce final SceneColor.");
            } else require(!hasKind(pipeline,RenderPassKind::AntiAliasingPresent),"FXAA writes final scene directly.");
        }
    }
}

void graphScheduleAndLifetimes() {
    using R = PipelineResource;
    using P = RenderPassKind;
    using D = RenderDependencyKind;
    auto build = inputs(RenderPath::Deferred);
    build.probeGridGi = true;
    build.antiAliasing = build.temporalAntiAliasing = true;
    build.selectionOutline = build.giDebugProbes = build.frameCapture = true;
    auto graph = compileRenderGraph(buildScenePipeline(build));
    require(graph.valid(), "Failed to compile DDGI, TAA and editor overlays: " + graph.error);
    const auto index = [&](P kind) { return static_cast<std::uint32_t>(indexOf(graph.pipeline, kind)); };
    const auto depends = [&](P source, P destination, D kind, R resource) {
        return std::any_of(graph.dependencies.begin(), graph.dependencies.end(), [&](const RenderDependency& edge) {
            return edge.kind == kind && edge.resource == resource &&
                edge.from == index(source) && edge.to == index(destination);
        });
    };
    const auto* history = graph.versionAt(R::ProbeHistory, index(P::ProbeUpdate), true);
    const auto* next = graph.versionAt(R::ProbeHistory, index(P::ProbeUpdate), false);
    require(history && history->version == 0 && history->producer == noGraphPass &&
        history->firstUse == index(P::ProbeRayTrace) && history->lastUse == index(P::ProbeUpdate) &&
        history->readBy(index(P::ProbeRayTrace)) && history->readBy(index(P::ProbeUpdate)),
        "Probe history must be imported once and retain both readers before the update.");
    require(next && next->version == 1 && next->producer == index(P::ProbeUpdate) &&
        next->readBy(index(P::ProbeSpatialFilter)) && !next->readBy(index(P::ProbeUpdate)) &&
        next->exported == RenderGraphExport::History, "Probe updates must produce a separate exported version.");
    require(depends(P::ProbeRayTrace, P::ProbeUpdate, D::WriteAfterRead, R::ProbeHistory) &&
        depends(P::ProbeRayTrace, P::ProbeUpdate, D::ReadAfterWrite, R::ProbeRayRadiance) &&
        depends(P::ProbeUpdate, P::ProbeSpatialFilter, D::ReadAfterWrite, R::ProbeHistory),
        "DDGI must order the old history reads before replacing it and filtering its new version.");
    const auto* initial = graph.versionAt(R::SceneColor, index(P::SelectionComposite), true);
    const auto* outlined = graph.versionAt(R::SceneColor, index(P::SelectionComposite), false);
    const auto* final = graph.versionAt(R::SceneColor, index(P::FrameCapture), true);
    require(initial && initial->version == 1 && initial->producer == index(P::AntiAliasingPresent) &&
        initial->lastUse == index(P::SelectionComposite) && initial->exported == RenderGraphExport::None &&
        outlined && outlined->version == 2 && outlined->readBy(index(P::GiDebugOverlay)) &&
        final && final->version == 3 && final->producer == index(P::GiDebugOverlay) &&
        final->readBy(index(P::FrameCapture)) && final->exported == RenderGraphExport::Display,
        "Present, outline, overlay and capture must reference distinct ordered SceneColor versions.");
    require(depends(P::AntiAliasingPresent, P::SelectionComposite, D::WriteAfterWrite, R::SceneColor) &&
        depends(P::SelectionComposite, P::GiDebugOverlay, D::ReadAfterWrite, R::SceneColor) &&
        depends(P::GiDebugOverlay, P::FrameCapture, D::ReadAfterWrite, R::SceneColor),
        "Missing SceneColor read or overwrite ordering constraint.");
    require(!graph.versionAt(R::SceneColor, index(P::AntiAliasingPresent), true) &&
        !graph.versionAt(R::HardwareImage, 0, true) && !graph.versionAt(R::SceneDepth, noGraphPass, false),
        "Never expose uninitialized versions or invalid graph indices.");
    for (const auto& edge : graph.dependencies)
        require(edge.from < edge.to && edge.to < graph.pipeline.passes.size(), "Self-edge or non-topological edge.");

    // Reordering the independent shadow and G-buffer jobs also has to remap
    // their version lifetimes and dependent lighting stage.
    auto pipeline = buildScenePipeline(inputs(RenderPath::Deferred));
    pipeline.passes[0].after = P::GBuffer;
    graph = compileRenderGraph(pipeline);
    require(graph.valid() && index(P::GBuffer) == 0 && index(P::ShadowMap) == 1 &&
        depends(P::GBuffer, P::ShadowMap, D::Order, R::None) &&
        depends(P::ShadowMap, P::DeferredLighting, D::ReadAfterWrite, R::ShadowMap) &&
        graph.versionAt(R::GBufferAlbedo, 2, true)->producer == 0,
        "Independent stages with an explicit dependency must be scheduled in executable order.");
    pipeline.passes[0].after = P::DeferredLighting;
    graph = compileRenderGraph(pipeline);
    require(!graph.valid() && graph.pipeline.passes.empty() && graph.error.find("cycle") != std::string::npos &&
        graph.error.find("Shadow map") != std::string::npos && graph.error.find("Deferred lighting") != std::string::npos,
        "Reject a resource/order cycle with actionable stage names and no partial schedule.");
    pipeline.passes[0].after.reset();
    pipeline.passes.back().after = P::ProbeUpdate;
    graph = compileRenderGraph(pipeline);
    require(!graph.valid() && graph.pipeline.passes.empty() && graph.versions.empty() &&
        graph.dependencies.empty() && graph.error.find("missing pass") != std::string::npos,
        "A missing explicit prerequisite must discard even previously resolved versions.");
    pipeline.passes.back().after.reset();
    pipeline.passes[0].writes |= static_cast<R>(1ull << 63);
    require(!validatePipeline(pipeline).valid, "Unmapped resource bits must be rejected.");
}

void graphFallbackAndLimits() {
    using R = PipelineResource;
    using P = RenderPassKind;
    auto build = inputs(RenderPath::Forward);
    build.hardwareTransport = build.frameCapture = true;
    auto pipeline = buildScenePipeline(build);
    auto& transport = pipeline.passes[indexOf(pipeline, P::HardwareTransport)];
    transport.writes = R::None;
    transport.reason = "Injected transport failure.";
    require(!compileRenderGraph(pipeline).valid(), "A dependent resolve cannot read a failed producer.");
    auto& resolve = pipeline.passes[indexOf(pipeline, P::HardwareResolve)];
    resolve.skipped = true;
    require(!compileRenderGraph(pipeline).valid(), "Skipped nodes cannot retain stale inputs or outputs.");
    resolve.reads = resolve.writes = R::None;
    resolve.reason = "Raster retained.";
    auto graph = compileRenderGraph(pipeline);
    const auto capture = static_cast<std::uint32_t>(indexOf(pipeline, P::FrameCapture));
    require(graph.valid() && !graph.versionAt(R::HardwareImage, capture, true) &&
        graph.versionAt(R::SceneColor, capture, true)->producer == indexOf(pipeline, P::ForwardGeometry) &&
        graph.versionAt(R::SceneDepth, capture, true)->version == 2,
        "An unavailable resolve must retain the raster color and Forward's cleared-then-loaded depth.");
    build.capturePassBoundary = true;
    graph = compileRenderGraph(buildScenePipeline(build));
    require(graph.valid() && graph.pipeline.passes.back().reads == R::None &&
        graph.versions.back().exported == RenderGraphExport::Capture,
        "Publishing a selected boundary must not manufacture reads of final images.");
    pipeline = buildScenePipeline(inputs(RenderPath::Deferred));
    while (pipeline.passes.size() < maxGraphPasses) {
        pipeline.passes.push_back({P::SelectionComposite, "Overlay " + std::to_string(pipeline.passes.size()),
            R::SceneColor, R::SceneColor});
    }
    graph = compileRenderGraph(pipeline);
    require(graph.valid() && graph.versionAt(R::SceneColor, maxGraphPasses - 1, true)->readBy(maxGraphPasses - 1),
        "The last representable graph reader must survive full-capacity scheduling.");
    pipeline.passes.push_back({P::SelectionComposite, "Overflow", R::SceneColor, R::SceneColor});
    require(!compileRenderGraph(pipeline).valid(), "Reject excess stages instead of dropping timers or readers.");
}

FeatureRequests featureRequests(RenderPath path = RenderPath::Deferred) {
    FeatureRequests requests;
    requests.path = path;
    return requests;
}

FeatureCapabilities capableDevice() {
    FeatureCapabilities capabilities;
    capabilities.shaderPipelineReady = true;
    capabilities.hardwareRayTracingBuilt = true;
    capabilities.hardwareRayTracingDevice = true;
    capabilities.hardwarePipelineReady = true;
    capabilities.hardwareDepthCompatible = true;
    return capabilities;
}

void pathAndShadowFeatures() {
    auto requests = featureRequests();
    requests.shadowMethod = ShadowMethod::ShadowMapPCSS;
    const auto matrix = evaluateRenderFeatures(requests, FeatureCapabilities{});
    require(matrix.isActive(RenderFeature::DeferredPath), "Deferred path must be active.");
    require(!matrix.isActive(RenderFeature::ForwardPath), "Forward path must be off for a Deferred frame.");
    require(matrix.isActive(RenderFeature::ShadowMapPCSS), "PCSS must be active.");
    require(!matrix.isActive(RenderFeature::ShadowMapPCF), "Only one raster variant runs.");
    require(matrix.effectiveCount() == 2, "Deferred + PCSS is exactly two effective features.");

    auto forward = featureRequests(RenderPath::Forward);
    forward.shadowMethod = ShadowMethod::GTAO;
    const auto gtao = evaluateRenderFeatures(forward, FeatureCapabilities{});
    require(gtao.isActive(RenderFeature::ShadowMapPCF),
        "GTAO keeps the raster base map in Forward.");
    require(gtao.at(RenderFeature::AmbientOcclusionGTAO).state == FeatureState::BlockedByDependency,
        "GTAO in Forward must report a blocked dependency, not silently run.");
    require(gtao.at(RenderFeature::AmbientOcclusionGTAO).reason.find("Deferred") != std::string::npos,
        "The blocking reason must name the Deferred G-buffer.");

    auto analytic = featureRequests();
    analytic.shadowMethod = ShadowMethod::AnalyticRay;
    analytic.rayTracing = true;
    const auto rays = evaluateRenderFeatures(analytic, FeatureCapabilities{});
    require(rays.isActive(RenderFeature::AnalyticRayTracing), "Analytic rays must be active.");
    require(!rays.isActive(RenderFeature::ShadowMapPCF), "Analytic shadows do not run the raster map.");
}

void hardwareFeatureLayers() {
    auto requests = featureRequests();
    requests.hardwareRayTracing = true;
    requests.globalIllumination = GlobalIlluminationMethod::PathTracing;
    requests.globalIlluminationMode = GlobalIlluminationMode::Progressive;
    auto capabilities = capableDevice();
    capabilities.hardwareRayTracingDevice = false;
    const auto unsupported = evaluateRenderFeatures(requests, capabilities);
    require(unsupported.at(RenderFeature::HardwareRayTracing).state == FeatureState::UnsupportedByDevice,
        "A request on a device without DXR must report the device layer.");
    require(unsupported.at(RenderFeature::HardwareRayTracing).reason.find("DXR") != std::string::npos,
        "The device layer reason must name DXR.");
    require(unsupported.at(RenderFeature::PathTracingGI).state == FeatureState::BlockedByDependency,
        "GI inherits the hardware blocking reason.");

    auto builtOut = capableDevice();
    builtOut.hardwareRayTracingBuilt = false;
    const auto noBuild = evaluateRenderFeatures(requests, builtOut);
    require(noBuild.at(RenderFeature::HardwareRayTracing).state == FeatureState::UnavailableInBuild,
        "Build availability is checked before the device.");

    auto strictBackend = capableDevice();
    strictBackend.hardwareRayTracingBackendAllowed = false;
    strictBackend.hardwareRayTracingDevice = false;
    const auto blockedBackend = evaluateRenderFeatures(requests, strictBackend);
    require(blockedBackend.at(RenderFeature::HardwareRayTracing).state == FeatureState::UnsupportedByDevice,
        "Strict D3D11 blocks the backend layer, not the compiled module.");
    require(blockedBackend.at(RenderFeature::HardwareRayTracing).reason.find("strict D3D11") != std::string::npos,
        "Backend blocking must not be misreported as missing DXR hardware.");
    require(blockedBackend.at(RenderFeature::PathTracingGI).reason.find("strict D3D11") != std::string::npos,
        "GI must explain the backend constraint while retaining the request.");

    auto depth = capableDevice();
    depth.hardwareDepthCompatible = false;
    const auto incompatible = evaluateRenderFeatures(requests, depth);
    require(incompatible.at(RenderFeature::HardwareRayTracing).state == FeatureState::BlockedByDependency,
        "A raster-only depth material blocks the hardware frame.");
    require(incompatible.at(RenderFeature::HardwareRayTracing).reason.find("depth state") != std::string::npos,
        "The depth reason must be reported.");

    auto graph = capableDevice();
    graph.hardwareMaterialGraph = true;
    auto graphRequests = requests;
    graphRequests.rayTracing = true;
    const auto supportedGraph = evaluateRenderFeatures(graphRequests, graph);
    require(supportedGraph.isActive(RenderFeature::HardwareRayTracing) &&
            supportedGraph.isActive(RenderFeature::PathTracingGI) &&
            !supportedGraph.isActive(RenderFeature::AnalyticRayTracing),
        "A supported material graph must block only the legacy analytic preview.");
    graph.hardwareMaterialGraphBlockReason = "DXR material 47 node 2: pixel derivatives unavailable.";
    const auto pixelOnly = evaluateRenderFeatures(graphRequests, graph);
    require(pixelOnly.at(RenderFeature::HardwareRayTracing).state == FeatureState::BlockedByDependency &&
            pixelOnly.at(RenderFeature::HardwareRayTracing).reason == graph.hardwareMaterialGraphBlockReason &&
            pixelOnly.at(RenderFeature::PathTracingGI).reason.find("node 2") != std::string::npos,
        "Pixel-only graph nodes must explain the hardware and GI fallback.");

    auto failed = capableDevice();
    failed.hardwareFrameFailed = true;
    const auto runtime = evaluateRenderFeatures(requests, failed);
    require(runtime.at(RenderFeature::HardwareRayTracing).state == FeatureState::BlockedByDependency,
        "A failed dispatch must not be reported as active.");
    require(runtime.at(RenderFeature::HardwareRayTracing).reason.find("failed at runtime") != std::string::npos,
        "The runtime failure reason must be reported.");

    auto active = requests;
    active.globalIllumination = GlobalIlluminationMethod::PathTracing;
    active.globalIlluminationMode = GlobalIlluminationMode::Progressive;
    const auto gi = evaluateRenderFeatures(active, capableDevice());
    require(gi.isActive(RenderFeature::HardwareRayTracing), "Hardware tracing must be active.");
    require(gi.isActive(RenderFeature::PathTracingGI), "Progressive path-traced GI must be active.");
    require(!gi.isActive(RenderFeature::RealtimeGI), "Progressive mode does not run realtime GI.");
    require(gi.at(RenderFeature::HardwareReflections).state == FeatureState::BlockedByDependency,
        "Path-traced GI owns indirect specular; reflections must report the takeover.");
    require(gi.isActive(RenderFeature::HardwareShadows), "Progressive GI still uses hardware shadows.");

    active.globalIlluminationMode = GlobalIlluminationMode::Realtime;
    const auto realtime = evaluateRenderFeatures(active, capableDevice());
    require(realtime.isActive(RenderFeature::RealtimeGI), "Realtime GI must be active.");
    require(realtime.at(RenderFeature::HardwareShadows).state == FeatureState::BlockedByDependency,
        "Realtime GI owns direct shadows; the hardware shadow request is retained but blocked.");
    require(realtime.at(RenderFeature::HardwareShadows).reason.find("Realtime") != std::string::npos,
        "The realtime shadow reason must say who took over.");
    auto raster = capableDevice();
    raster.rasterGiHardwareExecuted = raster.rasterGiHardwareReflectionsExecuted = true;
    for (auto method : {GlobalIlluminationMethod::ScreenSpace, GlobalIlluminationMethod::SoftwareWorld,
            GlobalIlluminationMethod::ProbeGrid}) {
        active.globalIllumination = method;
        const auto reflectionOnly = evaluateRenderFeatures(active, raster);
        require(reflectionOnly.isActive(RenderFeature::HardwareReflections) &&
            reflectionOnly.at(RenderFeature::HardwareShadows).state == FeatureState::BlockedByDependency,
            "A reflection-only dispatch cannot activate the independent DXR probe shadow option.");
    }
    raster.rasterGiHardwareProbesExecuted = true;
    require(evaluateRenderFeatures(active, raster).isActive(RenderFeature::HardwareShadows),
        "DDGI with actual DXR probe rays uses the shadow preference.");
}

void postAndEditorFeatures() {
    auto requests = featureRequests();
    requests.depthOfField = true;
    auto capabilities = FeatureCapabilities{};
    capabilities.thinLensDepthOfField = true;
    const auto thinLens = evaluateRenderFeatures(requests, capabilities);
    require(thinLens.at(RenderFeature::DepthOfField).state == FeatureState::Degraded,
        "Thin-lens path tracing must report screen-space depth of field as degraded.");

    requests.selectionOutline = true;
    const auto noSelection = evaluateRenderFeatures(requests, FeatureCapabilities{});
    require(noSelection.at(RenderFeature::SelectionOutline).state == FeatureState::BlockedByDependency,
        "An outline request without editor state must be reported as blocked.");
    const auto summary = noSelection.summary();
    require(!summary.empty() && summary.find("Selection outline") != std::string::npos,
        "The summary must list non-off features with their state.");
}

void nativeBackendFeatureAvailability() {
    auto requests = featureRequests();
    requests.rayTracing = true;
    requests.depthOfField = true;
    requests.selectionOutline = true;
    requests.hardwareRayTracing = true;
    requests.globalIllumination = GlobalIlluminationMethod::PathTracing;
    requests.globalIlluminationMode = GlobalIlluminationMode::Realtime;
    requests.shadowMethod = ShadowMethod::ShadowMapPCSS;
    auto native = capableDevice();
    native.nativeD3D12 = true;
    native.analyticRayTracingAvailable = false;
    native.editorSelection = true;
    const auto shared = evaluateRenderFeatures(requests, native);
    require(shared.isActive(RenderFeature::DepthOfField) && shared.isActive(RenderFeature::SelectionOutline),
        "Native D3D12 shares both raster depth of field and editor selection with D3D11.");
    // Simulate a stripped build independently of the production backend capabilities.
    native.depthOfFieldAvailable = false;
    native.selectionOutlineAvailable = false;
    native.hardwareRayTracingBackendAllowed = false;
    const auto matrix = evaluateRenderFeatures(requests, native);
    for (const auto feature : {RenderFeature::AnalyticRayTracing, RenderFeature::DepthOfField,
            RenderFeature::SelectionOutline}) {
        require(matrix.at(feature).state == FeatureState::UnavailableInBuild,
            "A feature not ported to the active native backend cannot be reported as running.");
        require(matrix.at(feature).reason.find("active backend") != std::string::npos &&
            matrix.at(feature).reason.find("retained") != std::string::npos,
            "Missing backend implementations must explain that the request is retained.");
    }
    require(matrix.at(RenderFeature::HardwareRayTracing).state == FeatureState::UnavailableInBuild,
        "The missing native DXR implementation is a build limitation, not missing D3D12 hardware.");
    for (const auto feature : {RenderFeature::HardwareRayTracing, RenderFeature::PathTracingGI,
            RenderFeature::RealtimeGI}) {
        require(matrix.at(feature).reason.find("Native D3D12") != std::string::npos &&
            matrix.at(feature).reason.find("strict D3D11") == std::string::npos,
            "Native D3D12 feature diagnostics must not claim that strict D3D11 was selected.");
    }
    require(matrix.at(RenderFeature::PathTracingGI).state == FeatureState::BlockedByDependency &&
        matrix.at(RenderFeature::RealtimeGI).state == FeatureState::BlockedByDependency,
        "Requested GI remains visible but blocked on the absent native DXR implementation.");
    require(matrix.isActive(RenderFeature::DeferredPath) && matrix.isActive(RenderFeature::ShadowMapPCSS),
        "Native backend limitations do not disable its shared raster path or shadows.");
    for (const auto method : {ShadowMethod::GTAO, ShadowMethod::ContactShadow}) {
        auto screen = requests;
        screen.shadowMethod = method;
        const auto supported = evaluateRenderFeatures(screen, native);
        require(supported.isActive(RenderFeature::ShadowMapPCF) && supported.isActive(
            method == ShadowMethod::GTAO ? RenderFeature::AmbientOcclusionGTAO : RenderFeature::ContactShadows),
            "Shared Deferred GTAO and contact shadows remain available in native D3D12.");
    }

    auto builtOut = native;
    builtOut.hardwareRayTracingBuilt = false;
    const auto noNativeDxr = evaluateRenderFeatures(requests, builtOut);
    require(noNativeDxr.at(RenderFeature::HardwareRayTracing).state == FeatureState::UnavailableInBuild &&
        noNativeDxr.at(RenderFeature::HardwareRayTracing).reason.find("Native D3D12") != std::string::npos,
        "Missing native DXR must not say that D3D12 itself is absent from the build.");

    // The same retained requests become usable when returning to a backend
    // that implements them; capability evaluation must never clear preferences.
    auto compatible = capableDevice();
    compatible.editorSelection = true;
    const auto restored = evaluateRenderFeatures(requests, compatible);
    for (const auto feature : {RenderFeature::AnalyticRayTracing, RenderFeature::DepthOfField,
            RenderFeature::SelectionOutline, RenderFeature::HardwareRayTracing, RenderFeature::RealtimeGI})
        require(restored.isActive(feature), "Switching to a capable backend restores the retained feature request.");

    auto unavailableThinLens = native;
    unavailableThinLens.thinLensDepthOfField = true;
    require(evaluateRenderFeatures(requests, unavailableThinLens).at(RenderFeature::DepthOfField).state ==
        FeatureState::UnavailableInBuild,
        "Missing backend DOF cannot be hidden by a stale thin-lens capability.");
    unavailableThinLens.editorSelection = false;
    require(evaluateRenderFeatures(requests, unavailableThinLens).at(RenderFeature::SelectionOutline).state ==
        FeatureState::UnavailableInBuild,
        "The missing outline implementation is reported before frame-specific editor prerequisites.");

    auto shadowOnly = featureRequests();
    shadowOnly.shadowMethod = ShadowMethod::AnalyticRay;
    require(evaluateRenderFeatures(shadowOnly, native).at(RenderFeature::AnalyticRayTracing).state ==
        FeatureState::UnavailableInBuild,
        "Analytic shadows also check implementation availability without the reflection request.");
    const auto off = evaluateRenderFeatures(featureRequests(), native);
    for (const auto feature : {RenderFeature::AnalyticRayTracing, RenderFeature::DepthOfField,
            RenderFeature::SelectionOutline, RenderFeature::HardwareRayTracing})
        require(off.at(feature).state == FeatureState::Off,
            "An unavailable implementation does not turn an unrequested feature into an error.");
}

} // namespace

int main() {
    try {
        deferredBaseline();
        forwardBaseline();
        disabledShadowMap();
        analyticRayInputs();
        screenSpaceGiInputs();
        probeGridInputs();
        hybridDiffuseTransport();
        probeGridReflections();
        sharedSoftwareReflections();
        hardwareTransport();
        postChain();
        antiAliasingChain();
        rejectsBrokenDeclarations();
        graphScheduleAndLifetimes();
        graphFallbackAndLimits();
        pathAndShadowFeatures();
        hardwareFeatureLayers();
        postAndEditorFeatures();
        nativeBackendFeatureAvailability();
        std::cout << "RenderPipelineTests: " << checks << " checks passed.\n";
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << "RenderPipelineTests failed: " << failure.what() << '\n';
        return 1;
    }
}
