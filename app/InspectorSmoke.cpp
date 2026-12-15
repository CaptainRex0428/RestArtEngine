#include "InspectorSmoke.h"

#include <RestArtEngine/Assets/AssetLibrary.h>
#include <RestArtEngine/Core/TraceProfiler.h>
#include <RestArtEngine/Renderer/FrameCaptureArchive.h>
#include <RestArtEngine/Renderer/SceneRenderer.h>
#include <RestArtEngine/Scene/World.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>

namespace {
using Pixel = std::array<float, 4>;
using Json = nlohmann::json;
constexpr std::uint32_t Width = 256, Height = 256;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("Frame Inspector smoke: " + message);
}
bool same(const Pixel& a, const Pixel& b, float tolerance = .00001f) {
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::abs(a[i] - b[i]) > tolerance) return false;
    return true;
}
struct FrameScope {
    FrameScope() { rae::diagnostics::beginFrame(); }
    ~FrameScope() { rae::diagnostics::endFrame(); }
};
std::vector<std::uint8_t> readBytes(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    require(static_cast<bool>(stream), "Could not open a saved capture fixture.");
    return {std::istreambuf_iterator<char>(stream), {}};
}
void writeBytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    stream.close();
    require(static_cast<bool>(stream), "Could not write a damaged capture fixture.");
}
bool hasWord(const std::string& text, const char* lower, const char* title) {
    return text.find(lower) != std::string::npos || text.find(title) != std::string::npos;
}
} // namespace

bool runInspectorSmoke(rae::renderer::SceneRenderer& renderer,
    const std::filesystem::path& captureDirectory, std::string& error) {
    using namespace rae;
    error.clear();
    Json report{{"format", "RestArtEngine.FrameInspectorSmoke"}, {"version", 1},
        {"backend", renderer::mainRenderBackendKey(renderer.mainBackendSelection().effective)},
        {"checks", Json::array()}, {"passed", false}, {"supportsReplay", false}};
    const auto output = std::filesystem::absolute(captureDirectory);
    const auto saveReport = [&] {
        std::ofstream stream(output / "inspector-report.json", std::ios::binary | std::ios::trunc);
        stream << report.dump(2) << '\n';
        stream.close();
        require(static_cast<bool>(stream), "Could not write the inspector report.");
    };
    const auto passed = [&](const char* message) {
        report["checks"].push_back(message);
        std::cout << "PASS: Frame Inspector " << message << '\n';
    };
    const auto originalWidth = renderer.sceneTextureWidth(), originalHeight = renderer.sceneTextureHeight();
    const auto originalOptions = renderer.frameCaptureOptions();
    const auto originalDiagnostics = renderer.diagnosticsEnabled();
    const auto originalRecording = diagnostics::profiler().isRecording();
    struct Restore {
        renderer::SceneRenderer& renderer;
        std::uint32_t width, height;
        renderer::FrameCaptureOptions options;
        bool diagnostics, recording;
        ~Restore() {
            try {
                renderer.setFrameCaptureOptions(options);
                renderer.setDiagnosticsEnabled(diagnostics);
                if (!recording) rae::diagnostics::profiler().stop();
                std::string ignored;
                if (width && height) renderer.resize(width, height, ignored);
            } catch (...) { /* Preserve the self-test's original result. */ }
        }
    } restore{renderer, originalWidth, originalHeight, originalOptions, originalDiagnostics, originalRecording};

    try {
        std::filesystem::create_directories(output);
        require(renderer.mainBackendReady(), "The main backend is not initialized.");
        require(renderer.resize(Width, Height, error), error);
        renderer.clearFrameCapture();
        renderer.setDiagnosticsEnabled(true);
        renderer.setFrameCaptureOptions({});
        if (!originalRecording) diagnostics::profiler().start();

        assets::AssetLibrary assets;
        assets.createDefaults();
        auto* material = assets.findMaterial(1);
        auto* mesh = assets.findMesh(1);
        require(material && mesh && mesh->indices.size() >= 6, "Default in-memory fixture assets are unavailable.");
        material->baseColor[0] = .25f; material->baseColor[1] = .5f; material->baseColor[2] = .75f;
        material->roughness = .33f; material->metallic = .72f; material->grid = false;
        const auto materialId = material->id;
        // Preserve the complete mesh while exercising a real nonzero firstIndex
        // and material section. Both sections intentionally use the same asset.
        const auto totalIndices = static_cast<std::uint32_t>(mesh->indices.size());
        const auto split = (totalIndices / 6) * 3;
        mesh->materialSlots = {{"First half", "first", materialId}, {"Second half", "second", materialId}};
        mesh->sections = {{0, split, 0}, {split, totalIndices - split, 1}};
        mesh->markGeometryModified();
        const auto meshId = mesh->id;
        scene::World world;
        world.blackBackground = true;
        const auto actor = world.createActor("Inspector center sphere", meshId, materialId);
        const auto secondActor = world.createActor("Inspector offset sphere", meshId, materialId);
        world.findActor(secondActor)->transform.position[0] = 2.4f;
        renderer::SceneSettings settings;
        settings.path = renderer::RenderPath::Deferred;
        settings.editorViewport = true;
        settings.viewportWidth = Width; settings.viewportHeight = Height;
        settings.shadowMethod = renderer::ShadowMethod::Disabled;
        settings.frustumCulling = false;
        settings.cameraYaw = std::atan2(-3.f, -2.f);
        settings.cameraPitch = std::atan2(6.f, std::sqrt(13.f));
        settings.cameraDistance = 5.f;
        settings.cameraTarget[0] = settings.cameraTarget[1] = settings.cameraTarget[2] = 0;
        settings.cameraLens.nearClip = .2f;
        settings.cameraLens.farClip = 80.f;

        const auto frame = [&](bool capture = false, bool preview = false) {
            FrameScope applicationFrame;
            diagnostics::TraceScope scope("Inspector self-test frame", "Test");
            const auto id = diagnostics::currentFrameId();
            const auto oldCaptureFrame = renderer.frameCapture().frameId;
            if (capture) renderer.requestFrameCapture();
            if (preview) {
                require(renderer.renderMaterialPreview(*material, 64, error), error);
                require(renderer.frameCapture().frameId == oldCaptureFrame &&
                    hasWord(renderer.frameCapture().status, "pending", "Pending"),
                    "An offscreen material preview consumed the pending main-scene capture.");
            }
            require(renderer.render(settings, world, assets, error), error);
            require(renderer.present(false, error), error);
            return id;
        };
        const auto pixel = [&](std::size_t resource, std::uint32_t x = Width / 2, std::uint32_t y = Height / 2) {
            const auto& images = renderer.frameCapture().resources;
            std::ostringstream description;
            description << "resource=" << resource << ", x=" << x << ", y=" << y;
            if (resource < images.size()) {
                const auto& image = images[resource];
                description << ", name=" << image.name << ", format=" << image.format << ", layer=" << image.layer
                    << ", size=" << image.width << 'x' << image.height << ", pass=" << image.pass
                    << ", boundary=" << image.boundary;
            }
            float rgba[4]{};
            const bool read = renderer.readCapturedPixel(resource, x, y, rgba, error);
            const auto readError = error;
            description << ", RGBA=[" << rgba[0] << ", " << rgba[1] << ", " << rgba[2] << ", " << rgba[3] << ']';
            if (!read || std::any_of(std::begin(rgba), std::end(rgba), [](const auto value) { return !std::isfinite(value); }))
                report["failedPixel"] = description.str();
            require(read, "Captured texel readback failed: " + readError + "; " + description.str());
            for (const auto value : rgba)
                require(std::isfinite(value), "Captured raw texel contains a non-finite value; " + description.str());
            return Pixel{rgba[0], rgba[1], rgba[2], rgba[3]};
        };
        const auto resource = [&](const std::string& fragment) {
            const auto& resources = renderer.frameCapture().resources;
            const auto found = std::find_if(resources.begin(), resources.end(), [&](const auto& item) {
                return item.name.find(fragment) != std::string::npos;
            });
            require(found != resources.end(), "Captured resource not found: " + fragment);
            return static_cast<std::size_t>(found - resources.begin());
        };
        const auto verifyDisplays = [&] {
            const auto& capture = renderer.frameCapture();
            for (std::size_t index = 0; index < capture.resources.size(); ++index) {
                const auto& image = capture.resources[index];
                const auto x = image.width / 2, y = image.height / 2;
                const auto raw = pixel(index, x, y);
                Pixel rgb = raw;
                for (std::size_t c = 0; c < 3; ++c) {
                    if (image.displayKind == 1) rgb[c] = std::pow(std::clamp(raw[c], 0.f, 1.f), 1.f / 2.2f);
                    if (image.displayKind == 2) rgb[c] = raw[c] * .5f + .5f;
                    if (image.displayKind == 3) rgb[c] = std::abs(raw[c]) * .25f - std::floor(std::abs(raw[c]) * .25f);
                    if (image.displayKind == 4) {
                        const auto n = capture.nearPlane, f = capture.farPlane;
                        rgb[c] = (capture.orthographic ? n + raw[0] * (f - n) : n * f / (f - raw[0] * (f - n))) / 100.f;
                    }
                }
                for (unsigned channel = 0; channel < 5; ++channel) {
                    Pixel expected = rgb;
                    if (channel) {
                        float component = raw[channel - 1];
                        if ((image.displayKind == 2 || image.displayKind == 3) && channel < 4) component = rgb[channel - 1];
                        if (image.displayKind == 4 && channel == 1) component = rgb[0];
                        expected = {component, component, component, 1};
                    }
                    expected[3] = 1;
                    for (auto& component : expected) component = std::clamp(component, 0.f, 1.f);
                    float actual[4]{};
                    require(renderer.readCapturedDisplayPixel(index, static_cast<renderer::DebugTextureChannel>(channel),
                        x, y, actual, error), error);
                    require(same({actual[0], actual[1], actual[2], actual[3]}, expected, 1.5f / 255.f),
                        "GPU display readback disagrees with stored resource channels: resource=" + std::to_string(index) +
                        ", channel=" + std::to_string(channel));
                }
            }
        };

        // Warm the pipelines before the frame whose timing/pixels are captured.
        frame();
        const auto capturedFrame = frame(true, true);
        const auto initial = renderer.frameCapture();
        require(initial.valid && initial.frameId == capturedFrame && initial.width == Width && initial.height == Height,
            "The immutable capture must identify its actual main application frame and dimensions.");
        require(initial.resources.size() >= 5 && initial.shaderRevision == renderer.shaderRevision() &&
            initial.renderPath == "Deferred" && !initial.backend.empty(),
            "The final Deferred capture is missing its resources or pipeline/backend identities.");
        using Resource = renderer::PipelineResource;
        using Pass = renderer::RenderPassKind;
        const auto requireGraph = [&](const renderer::RenderFrameCapture& capture) {
            const auto& graph = capture.graph;
            require(graph.valid() && graph.pipeline.passes.back().kind == Pass::FrameCapture &&
                !graph.versions.empty() && !graph.dependencies.empty(), "The capture has no complete render graph.");
            for (const auto& image : capture.resources) {
                const auto* version = renderer::capturedVersion(graph, image);
                require(version && version->version == image.version,
                    "Frozen image does not identify a specific graph version: " + image.name);
                if (image.boundary == "Final")
                    require(version->readBy(static_cast<std::uint32_t>(graph.pipeline.passes.size() - 1)),
                        "The captured final image is not read by the terminal graph node.");
            }
            for (const auto& edge : graph.dependencies) {
                require(edge.from < edge.to && edge.to < graph.pipeline.passes.size(),
                    "Runtime execution violated a resource dependency.");
            }
        };
        requireGraph(initial);
        report["graph"] = {{"passes", initial.graph.pipeline.passes.size()},
            {"versions", initial.graph.versions.size()}, {"dependencies", initial.graph.dependencies.size()}};
        passed("compiled dependencies, resource versions and final frozen-image provenance");
        require(std::abs(initial.nearPlane - settings.cameraLens.nearClip) < .00001f &&
            std::abs(initial.farPlane - settings.cameraLens.farClip) < .00001f,
            "Capture lens metadata was replaced by hard-coded depth conversion constants.");
        const auto albedoIndex = resource("GBuffer0");
        const auto baseline = pixel(albedoIndex);
        require(same(baseline, Pixel{.25f, .5f, .75f, .33f}, .002f),
            "Actual captured GBuffer0 does not contain the fixture's evaluated albedo/roughness.");
        report["capturedFrameId"] = capturedFrame;
        report["rawAlbedoRoughness"] = baseline;
        verifyDisplays();
        passed("all five resources and RGB/R/G/B/A display channels verified from actual GPU conversion pixels");
        report["resourceCount"] = initial.resources.size();
        report["drawCount"] = initial.events.size();
        passed("next-main-frame capture, preview exclusion, raw material texel and captured camera lens");

        std::set<std::uint64_t> eventIds, objectVersions;
        std::vector<std::vector<std::uint8_t>> objectValues;
        bool firstIndexObserved = false, secondActorObserved = false, bindingsObserved = false;
        for (const auto& event : initial.events) {
            require(event.eventId != 0 && eventIds.insert(event.eventId).second && event.passIndex < initial.passes.size(),
                "Draw events need unique nonzero IDs and valid captured Pass indices.");
            if (!event.actorId) continue;
            require(event.detailedState && event.meshId == meshId && event.materialId == materialId &&
                event.shaderRevision == initial.shaderRevision && !event.actorName.empty() &&
                !event.meshName.empty() && !event.materialName.empty() &&
                !event.vertexShader.empty() && !event.pipelineState.empty() &&
                event.viewport[2] > 0 && event.viewport[3] > 0,
                "A scene mesh Draw is missing its captured identity, PSO, Shader or viewport.");
            firstIndexObserved |= event.actorId == actor && event.firstIndex == split && event.materialSlot == 1;
            secondActorObserved |= event.actorId == secondActor;
            bindingsObserved |= !event.bindings.empty();
            for (const auto& constants : event.constants) {
                if (constants.slot != 1 || constants.bytes.empty()) continue;
                objectVersions.insert(constants.version);
                if (std::find(objectValues.begin(), objectValues.end(), constants.bytes) == objectValues.end())
                    objectValues.push_back(constants.bytes);
            }
        }
        require(firstIndexObserved && secondActorObserved && bindingsObserved && objectVersions.size() >= 2 && objectValues.size() >= 2,
            "Detailed Draw capture lost firstIndex/materialSlot, a second Actor, resource bindings or per-Draw constant versions.");
        require(!initial.materialShaderSource.empty() && !initial.pipelineShaderSource.empty(),
            "An offline inspection needs the captured Shader source identities/content.");
        require(std::any_of(initial.cpuTrace.events.begin(), initial.cpuTrace.events.end(), [&](const auto& event) {
            return event.frameId == capturedFrame && event.durationUs >= 0;
        }), "Captured CPU trace contains no completed scope from the captured application frame.");
        require(!initial.passes.empty() && std::all_of(initial.passes.begin(), initial.passes.end(), [](const auto& pass) {
            return std::isfinite(pass.cpuMs) && pass.cpuMs >= 0 && std::isfinite(pass.cpuStartMs) && pass.cpuStartMs >= 0;
        }), "Pass timings need finite frame-relative CPU data.");
        report["constantVersions"] = objectVersions.size();
        report["capturedCpuEvents"] = initial.cpuTrace.events.size();
        passed("unique Draw/Pass identities, real section offsets, binding/PSO/Shader details and immutable constant versions");

        for (unsigned attempt = 0; attempt < 24 &&
            renderer.frameCapture().gpuStatus != renderer::GpuTimingStatus::Ready; ++attempt) frame();
        require(renderer.frameCapture().gpuStatus == renderer::GpuTimingStatus::Ready &&
            renderer.frameCapture().gpuFrameId == capturedFrame && !renderer.frameCapture().gpuPasses.empty(),
            "The frozen capture must retain its own completed GPU timing, not a prior Live frame's sample.");
        const auto timed = renderer.diagnosticsFrame();
        require(timed.gpuStatus == renderer::GpuTimingStatus::Ready && timed.gpuFrameId != 0 &&
            timed.gpuFrameId <= timed.frameId && std::isfinite(timed.gpuTotalMs) && timed.gpuTotalMs >= 0 &&
            !timed.gpuPasses.empty(),
            "Real GPU timestamp results did not become Ready with an originating frame ID.");
        for (const auto& pass : timed.gpuPasses)
            require(std::isfinite(pass.gpuMs) && pass.gpuMs >= 0, "A Ready GPU Pass result is invalid.");
        report["gpuFrameId"] = timed.gpuFrameId;
        report["gpuTotalMs"] = timed.gpuTotalMs;
        report["gpuPasses"] = Json::array();
        for (const auto& pass : timed.gpuPasses) report["gpuPasses"].push_back({{"name", pass.name}, {"ms", pass.gpuMs}});
        passed("real GPU timestamp completion with original GPU frame identity and finite Pass times");

        const auto archivePath = output / "original-frame.raframe";
        require(renderer.saveFrameCapture(archivePath, error), error);
        require(renderer.exportFrameCapture(output / "frame-metadata.json", error), error);
        material->baseColor[0] = .85f; material->roughness = .81f;
        frame();
        require(renderer.renderMaterialPreview(*material, 80, error), error);
        require(renderer.resize(320, 192, error), error);
        frame();
        renderer.collectGarbage(0);
        require(renderer.frameCapture().frameId == capturedFrame && same(pixel(albedoIndex), baseline),
            "Later live rendering, preview, resize or GC changed a frozen capture.");
        for (unsigned channel = 0; channel < 5; ++channel)
            require(renderer.capturedTexture(albedoIndex, static_cast<renderer::DebugTextureChannel>(channel)) != nullptr,
                "Captured RGB/channel display allocation failed for the actual backend.");
        passed("frozen resources survive live material changes, independent preview, resize, GC and channel display creation");

        require(renderer.resize(Width, Height, error), error);
        frame(true);
        require(!same(pixel(resource("GBuffer0")), baseline, .01f),
            "A fresh capture did not observe the actual live material change.");
        require(renderer.loadFrameCapture(archivePath, error), error);
        require(renderer.frameCapture().valid && renderer.frameCapture().offline &&
            renderer.frameCapture().frameId == capturedFrame && same(pixel(resource("GBuffer0")), baseline),
            "Offline archive loading failed to restore original raw resource pixels independently of the live scene.");
        requireGraph(renderer.frameCapture());
        verifyDisplays();
        const auto originalPayload = readBytes(archivePath);
        require(originalPayload.size() > 64, "The saved bundle has no actual resource payloads.");
        auto corrupted = originalPayload;
        corrupted.back() ^= 0x80;
        writeBytes(output / "damaged-payload.raframe", corrupted);
        require(!renderer.loadFrameCapture(output / "damaged-payload.raframe", error) && !error.empty() &&
            renderer.frameCapture().valid && renderer.frameCapture().frameId == capturedFrame &&
            same(pixel(resource("GBuffer0")), baseline),
            "A damaged image payload must fail without replacing the last valid capture.");
        renderer::captureArchive::Archive malformed;
        require(renderer::captureArchive::load(archivePath, malformed, error), error);
        auto metadata = Json::parse(malformed.metadataJson);
        require(metadata.at("version") == 3 && metadata.contains("renderGraph"),
            "A new capture package must include a versioned dependency graph.");
        auto damagedGraph = metadata;
        damagedGraph["renderGraph"]["versions"][0]["producer"] = 8888;
        malformed.metadataJson = damagedGraph.dump();
        require(renderer::captureArchive::save(output / "damaged-graph.raframe", malformed, error), error);
        require(!renderer.loadFrameCapture(output / "damaged-graph.raframe", error) && !error.empty() &&
            renderer.frameCapture().frameId == capturedFrame && same(pixel(resource("GBuffer0")), baseline),
            "An impossible producer must fail even when the archive checksum matches.");
        auto legacy = metadata;
        legacy["version"] = 2;
        legacy.erase("renderGraph");
        for (auto& draw : legacy.at("events"))
            for (auto& binding : draw.at("bindings")) binding.erase("graph");
        for (auto& image : legacy.at("resources")) {
            image.erase("logicalResource");
            image.erase("version");
        }
        malformed.metadataJson = legacy.dump();
        require(renderer::captureArchive::save(output / "legacy-v2.raframe", malformed, error), error);
        require(renderer.loadFrameCapture(output / "legacy-v2.raframe", error) &&
            !renderer.frameCapture().graph.valid() && same(pixel(resource("GBuffer0")), baseline),
            "Legacy images must remain readable without synthesizing dependency history.");
        require(renderer.loadFrameCapture(archivePath, error), error);
        passed("v3 graph restored across offline load, inconsistent links rejected and legacy v2 pixels retained");
        metadata["version"] = 999;
        malformed.metadataJson = metadata.dump();
        require(renderer::captureArchive::save(output / "unsupported-metadata.raframe", malformed, error), error);
        require(!renderer.loadFrameCapture(output / "unsupported-metadata.raframe", error) && !error.empty() &&
            renderer.frameCapture().frameId == capturedFrame && same(pixel(resource("GBuffer0")), baseline),
            "Unsupported metadata schema must fail transactionally even when archive checksums are valid.");
        passed("resource-bearing offline roundtrip and transactional rejection of damaged payload and unsupported metadata");

        renderer::FrameCaptureOptions limited;
        limited.budgetBytes = 1;
        renderer.setFrameCaptureOptions(limited);
        frame(true);
        require(renderer.frameCapture().valid && renderer.frameCapture().frameId == capturedFrame &&
            same(pixel(resource("GBuffer0")), baseline) && hasWord(renderer.frameCapture().status, "failed", "Failed"),
            "A resource-budget failure must retain the preceding valid capture and report failure.");
        renderer.setFrameCaptureOptions({});
        require(renderer.resize(Width, Height, error), error);
        frame();
        passed("explicit capture budget rejection retains the previous frozen resource set");

        const auto lighting = std::find_if(renderer.activePipeline().passes.begin(), renderer.activePipeline().passes.end(),
            [](const auto& pass) { return pass.kind == renderer::RenderPassKind::DeferredLighting; });
        require(lighting != renderer.activePipeline().passes.end(), "The fixture has no Deferred lighting Pass.");
        const auto lightingName = std::string(lighting->name);
        renderer.setFrameCaptureOptions({lightingName, true});
        frame(true);
        require(renderer.frameCapture().valid, "Selected-Pass capture failed.");
        bool before = false, after = false;
        for (std::size_t i = 0; i < renderer.frameCapture().resources.size(); ++i) {
            const auto& image = renderer.frameCapture().resources[i];
            require(image.pass == lightingName, "A selected-Pass resource has the wrong Pass identity.");
            before |= hasWord(image.boundary, "before", "Before");
            after |= hasWord(image.boundary, "after", "After");
            pixel(i, image.width / 2, image.height / 2);
        }
        require(before && after, "Initialized selected-Pass outputs must provide distinct Before and After resource identities.");
        requireGraph(renderer.frameCapture());
        require(renderer.frameCapture().graph.pipeline.passes.back().reads == Resource::None,
            "Publishing boundary snapshots must not claim to read later final images.");
        require(renderer.saveFrameCapture(output / "lighting-boundaries.raframe", error), error);
        passed("selected lighting Pass Before/After resources retain exact stage identities and readable raw pixels");

        renderer.setFrameCaptureOptions({});
        settings.shadowMethod = renderer::ShadowMethod::ShadowMapCSM2;
        frame();
        const auto shadow = std::find_if(renderer.activePipeline().passes.begin(), renderer.activePipeline().passes.end(),
            [](const auto& pass) { return pass.kind == renderer::RenderPassKind::ShadowMap; });
        require(shadow != renderer.activePipeline().passes.end(), "CSM2 did not execute a Shadow Pass.");
        const auto shadowName = std::string(shadow->name);
        renderer.setFrameCaptureOptions({shadowName, false});
        frame(true);
        require(renderer.frameCapture().valid, "Selected shadow array capture failed.");
        std::set<std::uint32_t> layers;
        for (std::size_t i = 0; i < renderer.frameCapture().resources.size(); ++i) {
            const auto& image = renderer.frameCapture().resources[i];
            require(image.pass == shadowName, "A shadow snapshot has the wrong logical Pass identity.");
            if (image.format.find("32") == std::string::npos) continue;
            layers.insert(image.layer);
            const auto raw = pixel(i, image.width / 2, image.height / 2);
            require(raw[0] >= 0 && raw[0] <= 1, "Captured shadow device depth is outside [0,1]: layer=" +
                std::to_string(image.layer) + ", depth=" + std::to_string(raw[0]) + '.');
        }
        require(layers.contains(0) && layers.contains(1), "CSM2 capture did not preserve both actual array subresources.");
        requireGraph(renderer.frameCapture());
        require(renderer.saveFrameCapture(output / "shadow-cascades.raframe", error), error);
        passed("CSM2 shadow capture stores both depth-array layers with independent subresource metadata");

        const auto bindingVersion = [&](Pass pass, const char* kind, std::uint32_t slot, Resource resourceBit,
                                        std::optional<std::uint32_t> input, std::optional<std::uint32_t> result) {
            const auto& capture = renderer.frameCapture();
            for (const auto& node : capture.graph.pipeline.passes) {
                if (node.kind != pass) continue;
                for (const auto& draw : capture.events) if (draw.pass == node.name) {
                    for (const auto& binding : draw.bindings) {
                        if (binding.kind != kind || binding.slot != slot) continue;
                        require(binding.graph.resource == resourceBit && binding.graph.read == input &&
                            binding.graph.write == result, "Wrong graph role or version on " + binding.name + " in " + node.name);
                        return;
                    }
                }
            }
            throw std::runtime_error(std::string("No linked texture in ") + renderer::toString(pass) +
                " at slot " + std::to_string(slot));
        };
        settings.shadowMethod = renderer::ShadowMethod::Disabled;
        settings.outlineActors = &actor;
        settings.outlineActorCount = 1;
        settings.cameraLens.depthOfField = {true, 2.0f, 0.7f, 36.0f};
        renderer.setFrameCaptureOptions({"Selection composite", true});
        const auto compositeFrame = frame(true);
        require(renderer.frameCapture().valid && renderer.frameCapture().frameId == compositeFrame,
            "Selection pass did not produce a new capture.");
        requireGraph(renderer.frameCapture());
        bindingVersion(Pass::SelectionMask, "Color attachment", 0, Resource::SelectionMask, {}, 1);
        bindingVersion(Pass::SelectionComposite, "Sampled texture", 5, Resource::SelectionMask, 1, {});
        bindingVersion(Pass::DepthOfField, "Sampled texture", 12, Resource::DepthOfFieldSource, 1, {});
        const auto mask = resource("SelectionMask");
        require(renderer.frameCapture().resources[mask].boundary == "Before" &&
            pixel(mask)[0] > 0.99f && pixel(mask, 1, 1)[0] == 0.0f,
            "The visible selection mask did not capture the center sphere and clear background.");
        const auto hasConstant = [](const auto& event, unsigned slot) {
            return std::any_of(event.constants.begin(), event.constants.end(), [slot](const auto& binding) {
                return binding.stage == "PS" && binding.slot == slot && binding.bytes.size() == 32;
            });
        };
        unsigned visible = 0, occluded = 0, composite = 0, dof = 0;
        for (const auto& event : renderer.frameCapture().events) {
            if (event.pass == "Selection masks") {
                require(event.actorId == actor && event.detailedState && event.pixelShader == "PSOutlineMask" &&
                    event.pipelineState.find("ZWrite Off") != std::string::npos,
                    "The selected mesh was not submitted with inspected, read-only depth state.");
                if (event.pipelineState.find("Depth LessEqual") != std::string::npos &&
                    event.pipelineState.find("Write R |") != std::string::npos) ++visible;
                if (event.pipelineState.find("Depth Greater") != std::string::npos &&
                    event.pipelineState.find("Write G |") != std::string::npos) ++occluded;
            } else if (event.pass == "Selection composite") {
                require(event.detailedState && event.pixelShader == "PSOutlineComposite" && hasConstant(event, 4) &&
                    event.pipelineState.find("Blend source alpha") != std::string::npos,
                    "The outline composite did not retain the actual blend mode or constants.");
                ++composite;
            } else if (event.pass == "Screen-space depth of field") {
                require(event.detailedState && event.pixelShader == "PSDepthOfField" && hasConstant(event, 8),
                    "The depth of field draw did not retain the active shader or lens constants.");
                ++dof;
            }
        }
        require(visible == 1 && occluded == 1 && composite == 1 && dof == 1,
            "Missing or duplicated inspection events for the mask, overlay or lens.");
        const auto& passes = renderer.frameCapture().passes;
        const auto copy = std::find_if(passes.begin(), passes.end(), [](const auto& pass) {
            return pass.name == "Depth of field source copy";
        });
        require(copy != passes.end() && copy->drawCalls == 0 && copy->firstEventId == 0 && copy->lastEventId == 0,
            "A texture copy must preserve its own Pass identity without claiming geometry Draw events.");
        require(renderer.saveFrameCapture(output / "selection-composite.raframe", error), error);
        // Exercise the non-sampleable swapchain as well as the editor target.
        // A borrowed actor list alone must not opt runtime renders into outlines.
        settings.editorViewport = false;
        renderer.setFrameCaptureOptions({"Screen-space depth of field", true});
        const auto lensFrame = frame(true);
        require(renderer.frameCapture().valid && renderer.frameCapture().frameId == lensFrame,
            "Depth of field did not produce a new capture.");
        const auto sharpSource = resource("DepthOfFieldSource");
        require(renderer.frameCapture().resources[sharpSource].boundary == "Before" && pixel(sharpSource)[0] > 0.0f,
            "The independent lens input was not captured before the screen-space pass.");
        require(!renderer.renderFeatures().isActive(renderer::RenderFeature::SelectionOutline) &&
            renderer.renderFeatures().isActive(renderer::RenderFeature::DepthOfField) &&
            same(pixel(sharpSource), pixel(resource("Before / SceneColor"))),
            "Runtime lens input must match the original backbuffer without an editor overlay.");
        require(renderer.saveFrameCapture(output / "depth-of-field.raframe", error), error);
        settings.outlineActors = nullptr;
        settings.outlineActorCount = 0;
        settings.editorViewport = true;
        settings.cameraLens.depthOfField.enabled = false;
        passed("RHI outline mask channels, alpha composite, lens input and per-pass shader state");

        const auto snapshot = [&](Pass kind, const char* file) {
            renderer.setFrameCaptureOptions({});
            frame();
            const auto& passes = renderer.activePipeline().passes;
            const auto stage = std::find_if(passes.begin(), passes.end(), [&](const auto& pass) { return pass.kind == kind; });
            require(stage != passes.end() && !stage->skipped,
                std::string("No active graph stage: ") + renderer::toString(kind));
            renderer.setFrameCaptureOptions({stage->name, true});
            const auto id = frame(true);
            const auto& capture = renderer.frameCapture();
            require(capture.valid && capture.frameId == id, "Capture did not publish: " + capture.status);
            requireGraph(capture);
            require(renderer.saveFrameCapture(output / file, error), error);
        };
        const auto boundary = [&](Resource bit, const char* when, std::uint32_t version) {
            const auto& images = renderer.frameCapture().resources;
            for (std::size_t index = 0; index < images.size(); ++index) {
                const auto& image = images[index];
                if (image.logicalResource == bit && image.boundary == when && image.version == version)
                    return pixel(index, image.width / 2, image.height / 2);
            }
            throw std::runtime_error(std::string("Missing frozen version: ") + when + " " +
                renderer::describePipelineResources(bit) + " v" + std::to_string(version));
        };

        settings.shadowMethod = renderer::ShadowMethod::Disabled;
        settings.path = renderer::RenderPath::Forward;
        snapshot(Pass::ForwardGeometry, "forward-load-store.raframe");
        bindingVersion(Pass::ForwardGeometry, "Color attachment", 0, Resource::SceneColor, 1, 2);
        bindingVersion(Pass::ForwardGeometry, "Depth attachment", 0, Resource::SceneDepth, 1, 2);
        require(boundary(Resource::SceneDepth, "Before", 1)[0] == 1.f &&
            boundary(Resource::SceneDepth, "After", 2)[0] < 1.f &&
            !same(boundary(Resource::SceneColor, "Before", 1), boundary(Resource::SceneColor, "After", 2)),
            "Forward geometry must load the cleared background and publish new color/depth versions.");
        passed("Forward load/store versions reflect actual clear and geometry color/depth pixels");

        settings.path = renderer::RenderPath::Deferred;
        settings.globalIllumination.method = renderer::GlobalIlluminationMethod::ScreenSpace;
        snapshot(Pass::ScreenSpaceGiComposite, "ssgi-versions.raframe");
        bindingVersion(Pass::ScreenSpaceGi, "Sampled texture", 15, Resource::ProbeLinearRadiance, 1, {});
        bindingVersion(Pass::ScreenSpaceGiComposite, "Sampled texture", 19, Resource::ScreenSpaceHistory, 0, {});
        bindingVersion(Pass::ScreenSpaceGiComposite, "Color attachment", 1, Resource::ScreenSpaceHistory, {}, 1);
        boundary(Resource::ScreenSpaceHistory, "Before", 0);
        boundary(Resource::ScreenSpaceHistory, "After", 1);
        boundary(Resource::ScreenSpaceDirectCurrent, "Before", 1);
        boundary(Resource::MotionVectors, "Before", 1);
        boundary(Resource::SceneColor, "After", 1);
        settings.globalIllumination.method = renderer::GlobalIlluminationMethod::Hybrid;
        snapshot(Pass::ScreenSpaceGi, "hybrid-versions.raframe");
        bindingVersion(Pass::ScreenSpaceGi, "Sampled texture", 22, Resource::WorldProbeScene, 0, {});
        bindingVersion(Pass::ScreenSpaceGi, "Sampled texture", 23, Resource::WorldProbeRadiance, 0, {});
        boundary(Resource::WorldProbeScene, "Before", 0);
        boundary(Resource::WorldProbeRadiance, "Before", 0);
        boundary(Resource::ScreenSpaceRawIndirect, "After", 1);
        passed("Hybrid GI links the screen trace to the two world-cache inputs");
        settings.globalIllumination.method = renderer::GlobalIlluminationMethod::ProbeGrid;
        snapshot(Pass::ProbeUpdate, "probe-versions.raframe");
        bindingVersion(Pass::ProbeUpdate, "Sampled texture", 14, Resource::ProbeHistory, 0, {});
        bindingVersion(Pass::ProbeUpdate, "Color attachment", 0, Resource::ProbeHistory, {}, 1);
        boundary(Resource::ProbeHistory, "Before", 0);
        boundary(Resource::ProbeHistory, "After", 1);
        boundary(Resource::ProbeRayRadiance, "Before", 1);
        settings.globalIllumination.method = renderer::GlobalIlluminationMethod::SoftwareWorld;
        snapshot(Pass::ProbeRayTrace, "world-versions.raframe");
        bindingVersion(Pass::ProbeRayTrace, "Sampled texture", 22, Resource::WorldProbeScene, 0, {});
        bindingVersion(Pass::ProbeRayTrace, "Sampled texture", 23, Resource::WorldProbeRadiance, 0, {});
        boundary(Resource::WorldProbeScene, "Before", 0);
        boundary(Resource::WorldProbeRadiance, "Before", 0);
        passed("SSGI and DDGI capture imported history, actual ping-pong outputs, motion and probe rays");

        settings.globalIllumination = {};
        settings.antiAliasing.method = renderer::AntiAliasingMethod::TAA;
        renderer.setFrameCaptureOptions({"TAA resolve", true});
        const auto firstTaa = frame(true);
        const auto& cold = renderer.frameCapture();
        require(cold.frameId == firstTaa && std::any_of(cold.graph.versions.begin(), cold.graph.versions.end(), [](const auto& v) {
            return v.resource == Resource::PreviousAntiAliasingHistory && !v.initialized;
        }) && std::none_of(cold.resources.begin(), cold.resources.end(), [](const auto& image) {
            return image.logicalResource == Resource::PreviousAntiAliasingHistory;
        }), "Cold TAA history must remain marked reset and must not offer uninitialized pixels.");
        require(renderer.saveFrameCapture(output / "taa-cold.raframe", error), error);
        snapshot(Pass::AntiAliasing, "taa-versions.raframe");
        bindingVersion(Pass::AntiAliasing, "Sampled texture", 8, Resource::PreviousAntiAliasingHistory, 0, {});
        bindingVersion(Pass::AntiAliasingPresent, "Sampled texture", 7, Resource::AntiAliasingHistory, 1, {});
        boundary(Resource::PreviousAntiAliasingHistory, "Before", 0);
        boundary(Resource::AntiAliasingHistory, "After", 1);
        settings.antiAliasing.method = renderer::AntiAliasingMethod::Disabled;
        const auto retainedFrame = renderer.frameCapture().frameId;
        frame(true);
        require(renderer.frameCapture().frameId == retainedFrame &&
            hasWord(renderer.frameCapture().status, "failed", "Failed"),
            "A disappearing capture target must retain the previous graph and images.");
        passed("TAA imported history and output survive the next frame losing the selected route");

        if (renderer.hardwareRayTracingSupported()) {
            const auto dispatches = renderer.hardwareRayTracingDispatchCount();
            settings.hardwareRayTracing = true;
            settings.globalIllumination.method = renderer::GlobalIlluminationMethod::PathTracing;
            settings.cameraLens.depthOfField.enabled = true;
            snapshot(Pass::HardwareResolve, "path-resolve.raframe");
            const auto& pathPasses = renderer.frameCapture().graph.pipeline.passes;
            require(std::count_if(pathPasses.begin(), pathPasses.end(), [](const auto& pass) {
                return (pass.kind == Pass::DepthOfFieldCopy || pass.kind == Pass::DepthOfField) &&
                    pass.skipped && !pass.reason.empty() && pass.reads == Resource::None && pass.writes == Resource::None;
            }) == 2, "Thin-lens sampling must skip both screen DOF stages in the captured graph.");
            settings.cameraLens.depthOfField.enabled = false;
            require(same(boundary(Resource::HardwareImage, "Before", 1), boundary(Resource::SceneColor, "After", 2)),
                "The resolved color does not match the frozen DXR source.");
            settings.globalIllumination.mode = renderer::GlobalIlluminationMode::Realtime;
            snapshot(Pass::HardwareTransport, "realtime-output.raframe");
            boundary(Resource::IndirectLighting, "After", 1);
            const auto& realtimeOutput = renderer.frameCapture();
            require(std::none_of(realtimeOutput.resources.begin(), realtimeOutput.resources.end(),
                [](const auto& entry) { return entry.logicalResource == Resource::HardwareImage; }) &&
                std::none_of(realtimeOutput.graph.versions.begin(), realtimeOutput.graph.versions.end(),
                [](const auto& version) { return version.resource == Resource::HardwareImage; }),
                "Realtime GI retained a stale whole-frame image from the progressive path.");
            snapshot(Pass::DeferredLighting, "realtime-transport.raframe");
            bindingVersion(Pass::DeferredLighting, "Sampled texture", 9, Resource::IndirectLighting, 1, {});
            boundary(Resource::IndirectLighting, "Before", 1);
            boundary(Resource::SceneColor, "After", 1);
            const auto& actual = renderer.frameCapture().graph.pipeline.passes;
            require(std::any_of(actual.begin(), actual.end(), [](const auto& pass) {
                return pass.kind == Pass::HardwareResolve && pass.skipped && !pass.reason.empty() &&
                    pass.reads == Resource::None && pass.writes == Resource::None;
            }), "Realtime GI invented a resolved color instead of retaining the raster composition.");
            settings.path = renderer::RenderPath::Forward;
            snapshot(Pass::ForwardGeometry, "realtime-forward.raframe");
            bindingVersion(Pass::ForwardGeometry, "Sampled texture", 9, Resource::IndirectLighting, 1, {});
            boundary(Resource::IndirectLighting, "Before", 1);
            settings.path = renderer::RenderPath::Deferred;
            settings.globalIllumination.method = renderer::GlobalIlluminationMethod::ProbeGrid;
            snapshot(Pass::HardwareTransport, "probe-transport.raframe");
            bindingVersion(Pass::ProbeComposite, "Sampled texture", 14, Resource::ProbeAtlas, 1, {});
            bindingVersion(Pass::ProbeComposite, "Sampled texture", 20, Resource::ProbeDepthMoments, 1, {});
            bindingVersion(Pass::ProbeComposite, "Sampled texture", 21, Resource::ScreenSpaceRawSpecular, 1, {});
            boundary(Resource::ProbeAtlas, "After", 1);
            boundary(Resource::ProbeDepthMoments, "After", 1);
            boundary(Resource::ScreenSpaceRawSpecular, "After", 1);
            const auto count = renderer.hardwareRayTracingDispatchCount() - dispatches;
            require(count > 0, "The hardware graph cases did not dispatch any DXR work.");
            report["hardwareDispatches"] = count;
            passed("DXR resolve pixels, skipped realtime resolve, and combined probes/reflections share one graph");
        } else {
            report["hardwareSkipped"] = renderer.hardwareRayTracingStatus();
        }

        renderer.clearFrameCapture();
        float invalid[4]{};
        require(!renderer.frameCapture().valid && !renderer.capturedTexture(0) &&
            !renderer.readCapturedPixel(0, 0, 0, invalid, error),
            "Clear must invalidate capture resources and subsequent pixel reads.");
        require(renderer.validationErrorCount() == 0, "The graphics debug layer reported errors during inspection.");
        report["graphicsValidationErrors"] = renderer.validationErrorCount();
        report["graphicsValidationEnabled"] = renderer.validationEnabled();
        report["debugMessageCount"] = renderer.debugMessages().size();
        report["passed"] = true;
        passed("Clear invalidation and zero graphics debug-layer errors");
        saveReport();
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        error = exception.what();
        report["error"] = error;
        try {
            const auto messages = renderer.debugMessages();
            report["graphicsMessages"] = messages;
            report["graphicsValidationErrors"] = renderer.validationErrorCount();
            for (const auto& message : messages) std::cerr << "Graphics debug: " << message << '\n';
        } catch (const std::exception& diagnosticError) {
            report["graphicsMessageError"] = diagnosticError.what();
        }
        try { saveReport(); } catch (...) {}
        std::cerr << error << '\n';
        return false;
    }
}
