#pragma once

#include <bit>
#include <cstdint>
#include <string>
#include <vector>
#include <array>
#include <RestArtEngine/Core/TraceProfiler.h>
#include <RestArtEngine/Renderer/RenderPipeline.h>

namespace rae::renderer {

enum class DebugTextureChannel { RGB, R, G, B, A };
enum class GpuTimingStatus { Unavailable, Pending, Ready, Disjoint };

// Timestamp interval on the DXR command list. A zero frameId means unavailable.
struct HardwareTransportTiming {
    std::uint64_t frameId = 0;
    double gpuMs = 0;
    bool probeUpdate = false, reflectionOnly = false;
    bool pathTracing = false, realtime = false;
    double traceMs = 0, resolveMs = 0;
};

struct RenderPassTiming {
    std::string name;
    double cpuMs = 0.0;
    double gpuMs = 0.0; // Valid only in a Ready GPU sample.
    std::uint64_t drawCalls = 0;
    double cpuStartMs = 0.0;
    std::uint64_t firstEventId = 0, lastEventId = 0;
    std::vector<std::string> reads, writes;
};

struct RenderBindingVersions {
    PipelineResource resource = PipelineResource::None;
    bool load = false;
    std::optional<std::uint32_t> read, write;
    bool operator==(const RenderBindingVersions&) const = default;
};

struct RenderResourceBinding {
    std::string stage, kind, name, format;
    std::uint32_t slot = 0, width = 0, height = 0, layer = 0, stride = 0, offset = 0;
    std::uint64_t bytes = 0;
    RenderBindingVersions graph;
};

// A physical image may serve different roles on different paths. Match its
// identity against the executed pass, never its debug name or shader slot.
// A sampled ping-pong input cannot also publish the output version. Only a
// loaded attachment can reference both versions on a single binding.
[[nodiscard]] inline RenderBindingVersions graphBindingVersions(
    const RenderGraph& graph, std::uint32_t index, const RenderResourceBinding& binding) noexcept {
    if (index >= graph.pipeline.passes.size()) return {};
    const auto& pass = graph.pipeline.passes[index];
    const bool sampled = binding.kind == "Sampled texture";
    if (sampled ? binding.graph.load :
        (binding.kind != "Color attachment" && binding.kind != "Depth attachment")) return {};
    const auto reads = sampled || binding.graph.load ? pass.reads & binding.graph.resource : PipelineResource::None;
    const auto writes = sampled ? PipelineResource::None : pass.writes & binding.graph.resource;
    RenderBindingVersions result;
    result.resource = reads | writes;
    if (!std::has_single_bit(static_cast<std::uint64_t>(result.resource))) return {};
    result.load = binding.graph.load;
    if (reads != PipelineResource::None) {
        const auto* input = graph.versionAt(reads, index, true);
        if (!input || !input->readBy(index)) return {};
        result.read = input->version;
    }
    if (writes != PipelineResource::None) {
        const auto* output = graph.versionAt(writes, index, false);
        if (!output || output->producer != index) return {};
        result.write = output->version;
    }
    return result;
}
struct RenderConstantBinding {
    std::string stage, name;
    std::uint32_t slot = 0;
    std::uint64_t version = 0;
    std::vector<std::uint8_t> bytes;
};

struct RenderDrawEvent {
    std::string pass;
    std::uint64_t actorId = 0, meshId = 0, materialId = 0;
    std::uint32_t indexCount = 0, vertexCount = 0;
    std::uint64_t shaderRevision = 0;
    std::uint64_t eventId = 0;
    std::uint32_t passIndex = 0, firstIndex = 0, materialSlot = 0;
    std::int32_t baseVertex = 0;
    std::string command, actorName, meshName, materialName, vertexShader, pixelShader;
    std::string pipelineState;
    std::array<float, 6> viewport{};
    std::vector<RenderResourceBinding> bindings;
    std::vector<RenderConstantBinding> constants;
    bool detailedState = false;
};

struct RenderDiagnosticsFrame {
    std::uint64_t frameId = 0;
    double cpuSubmitMs = 0.0;
    std::uint64_t drawCalls = 0, triangles = 0;
    std::vector<RenderPassTiming> passes;
    std::vector<RenderDrawEvent> events;
    // GPU results are asynchronous and explicitly identify their own frame.
    std::uint64_t gpuFrameId = 0;
    GpuTimingStatus gpuStatus = GpuTimingStatus::Unavailable;
    double gpuTotalMs = 0.0;
    std::vector<RenderPassTiming> gpuPasses;
    std::uint64_t droppedEvents = 0;
    RenderGraph graph; // This CPU frame only, never a later asynchronous GPU sample.
};

struct CapturedRenderResource {
    std::string name, format;
    std::uint32_t width = 0, height = 0;
    std::uint64_t bytes = 0;
    std::string pass, boundary = "Final";
    std::uint32_t layer = 0;
    std::uint32_t displayKind = 0;
    std::uint64_t eventId = 0;
    PipelineResource logicalResource = PipelineResource::None;
    std::uint32_t version = 0;
};

// A captured image identifies the version present at its copy boundary.
// A before-image can also be the previous contents of a write-only target.
[[nodiscard]] inline const RenderResourceVersion* capturedVersion(
    const RenderGraph& graph, const CapturedRenderResource& image) noexcept {
    const bool final = image.boundary == "Final";
    if (!final && image.boundary != "Before" && image.boundary != "After") return nullptr;
    for (std::uint32_t index = 0; index < graph.pipeline.passes.size(); ++index) {
        const auto& pass = graph.pipeline.passes[index];
        if (final ? (pass.kind != RenderPassKind::FrameCapture || image.pass != "Final outputs") :
            (pass.name != image.pass || pass.kind == RenderPassKind::FrameCapture)) continue;
        const auto mask = final ? pass.reads : (image.boundary == "Before" ? pass.reads | pass.writes : pass.writes);
        if (!contains(mask, image.logicalResource)) return nullptr;
        const auto* version = graph.versionAt(image.logicalResource, index, image.boundary != "After");
        return version && version->initialized ? version : nullptr;
    }
    return nullptr;
}

struct FrameCaptureOptions {
    // Empty selects final outputs. A named logical pass captures only that
    // pass's produced attachments. Before images exist only where initialized.
    std::string pass;
    bool beforeAfter = false;
    std::uint64_t budgetBytes = 256ull * 1024 * 1024;
};

struct RenderFrameCapture {
    bool valid = false;
    std::uint64_t frameId = 0, shaderRevision = 0;
    std::string renderPath;
    double cpuSubmitMs = 0.0;
    std::vector<CapturedRenderResource> resources;
    std::vector<RenderDrawEvent> events;
    std::string status = "No frame captured.";
    bool metadataOnlyExport = true;
    std::string backend;
    std::uint32_t width = 0, height = 0;
    float nearPlane = .05f, farPlane = 100.f;
    bool orthographic = false, offline = false;
    std::uint64_t gpuFrameId = 0;
    GpuTimingStatus gpuStatus = GpuTimingStatus::Unavailable;
    double gpuTotalMs = 0;
    std::vector<RenderPassTiming> gpuPasses;
    std::vector<RenderPassTiming> passes;
    std::string materialShaderSource, pipelineShaderSource;
    rae::diagnostics::TraceSnapshot cpuTrace;
    std::uint64_t droppedEvents = 0;
    RenderGraph graph; // Empty for legacy v2 captures.
};

} // namespace rae::renderer
