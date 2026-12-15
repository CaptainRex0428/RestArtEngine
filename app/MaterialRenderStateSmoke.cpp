#include "MaterialRenderStateSmoke.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <RestArtEngine/Assets/AssetLibrary.h>
#include <RestArtEngine/Assets/MeshQuery.h>
#include <RestArtEngine/Core/TraceProfiler.h>
#include <RestArtEngine/Project/Project.h>
#include <RestArtEngine/Renderer/SceneRenderer.h>
#include <RestArtEngine/Scene/World.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using Json = nlohmann::json;
using Pixels = std::vector<std::uint8_t>;
constexpr std::uint32_t width = 192, height = 144;

void require(bool value, const std::string& message) {
    if (!value) throw std::runtime_error("Material render states: " + message);
}

// Previous releases load engine shaders from disk and pass no compiler defines.
void checkLegacyMaterialGraphLayout(const std::filesystem::path& sceneShader) {
    ComPtr<ID3DBlob> shader, diagnostics;
    const auto hr = D3DCompileFromFile(sceneShader.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
        "PSForward", "ps_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_SKIP_OPTIMIZATION, 0, &shader, &diagnostics);
    require(SUCCEEDED(hr), diagnostics ? static_cast<const char*>(diagnostics->GetBufferPointer()) : "Compiling legacy PSForward failed.");
    ComPtr<ID3D11ShaderReflection> reflection;
    require(SUCCEEDED(D3DReflect(shader->GetBufferPointer(), shader->GetBufferSize(), IID_PPV_ARGS(&reflection))),
        "Reflecting legacy PSForward failed.");
    D3D11_SHADER_BUFFER_DESC buffer{};
    D3D11_SHADER_INPUT_BIND_DESC binding{};
    require(SUCCEEDED(reflection->GetConstantBufferByName("MaterialGraphConstants")->GetDesc(&buffer)) &&
        SUCCEEDED(reflection->GetResourceBindingDescByName("MaterialGraphConstants", &binding)) &&
        buffer.Size == 528 && binding.Type == D3D_SIT_CBUFFER && binding.BindPoint == 11,
        "Default shader layout no longer matches the legacy 528-byte material graph buffer at b11.");
}

Pixels readScene(rae::renderer::SceneRenderer& renderer) {
    auto* view = static_cast<ID3D11ShaderResourceView*>(renderer.sceneTexture());
    require(view != nullptr, "Missing scene output.");
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    ComPtr<ID3D11Texture2D> source, staging;
    require(SUCCEEDED(resource.As(&source)), "Scene output is not a texture.");
    D3D11_TEXTURE2D_DESC description{};
    source->GetDesc(&description);
    require(description.Width == width && description.Height == height &&
        description.Format == DXGI_FORMAT_R8G8B8A8_UNORM, "Unexpected scene output dimensions or format.");
    description.Usage = D3D11_USAGE_STAGING;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    description.BindFlags = description.MiscFlags = 0;
    require(SUCCEEDED(renderer.device()->CreateTexture2D(&description, nullptr, &staging)), "Create readback failed.");
    renderer.context()->CopyResource(staging.Get(), source.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    require(SUCCEEDED(renderer.context()->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "GPU readback failed.");
    Pixels pixels(static_cast<std::size_t>(width) * height * 4);
    for (UINT y = 0; y < height; ++y)
        std::memcpy(pixels.data() + static_cast<std::size_t>(y) * width * 4,
            static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch, width * 4);
    renderer.context()->Unmap(staging.Get(), 0);
    return pixels;
}

void savePixels(const std::filesystem::path& path, const Pixels& pixels) {
    auto bgra = pixels;
    for (std::size_t i = 0; i < bgra.size(); i += 4) std::swap(bgra[i], bgra[i + 2]);
    BITMAPFILEHEADER file{};
    BITMAPINFOHEADER info{};
    file.bfType = 0x4d42;
    file.bfOffBits = sizeof(file) + sizeof(info);
    file.bfSize = file.bfOffBits + static_cast<DWORD>(bgra.size());
    info.biSize = sizeof(info);
    info.biWidth = width; info.biHeight = -static_cast<LONG>(height);
    info.biPlanes = 1; info.biBitCount = 32; info.biCompression = BI_RGB;
    info.biSizeImage = static_cast<DWORD>(bgra.size());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(&file), sizeof(file));
    stream.write(reinterpret_cast<const char*>(&info), sizeof(info));
    stream.write(reinterpret_cast<const char*>(bgra.data()), static_cast<std::streamsize>(bgra.size()));
    stream.close();
    require(stream.good(), "Cannot save evidence image.");
}

std::array<int, 3> center(const Pixels& pixels) {
    const auto offset = (static_cast<std::size_t>(height / 2) * width + width / 2) * 4;
    return {pixels[offset], pixels[offset + 1], pixels[offset + 2]};
}
bool nearPixel(const std::array<int, 3>& a, const std::array<int, 3>& b, int tolerance = 2) {
    for (unsigned i = 0; i < 3; ++i) if (std::abs(a[i] - b[i]) > tolerance) return false;
    return true;
}
std::size_t changed(const Pixels& a, const Pixels& b, int tolerance = 2) {
    require(a.size() == b.size(), "Mismatched GPU comparison dimensions.");
    std::size_t result = 0;
    for (std::size_t i = 0; i < a.size(); i += 4)
        if (std::abs(int(a[i]) - int(b[i])) > tolerance ||
            std::abs(int(a[i + 1]) - int(b[i + 1])) > tolerance ||
            std::abs(int(a[i + 2]) - int(b[i + 2])) > tolerance) ++result;
    return result;
}

rae::assets::MeshAsset makeQuad() {
    rae::assets::MeshAsset mesh;
    mesh.id = 1001; mesh.name = "Render-state authored +Z quad";
    mesh.primitive = rae::assets::MeshPrimitive::Imported;
    mesh.vertices = {{{-1, -1, 0}, {0, 0, 1}}, {{1, -1, 0}, {0, 0, 1}},
        {{1, 1, 0}, {0, 0, 1}}, {{-1, 1, 0}, {0, 0, 1}}};
    mesh.indices = {0, 1, 2, 0, 2, 3};
    return mesh;
}

struct FrameScope {
    FrameScope() { rae::diagnostics::beginFrame(); }
    ~FrameScope() { rae::diagnostics::endFrame(); }
};
} // namespace

void runMaterialRenderStateSmoke(rae::renderer::SceneRenderer& renderer,
    const std::filesystem::path& outputDirectory) {
    using namespace rae;
    using Cull = assets::MaterialCullMode;
    using Depth = assets::MaterialDepthTest;
    using Path = renderer::RenderPath;
    using Method = renderer::GlobalIlluminationMethod;
    using Mode = renderer::GlobalIlluminationMode;
    const auto output = std::filesystem::absolute(outputDirectory);
    std::filesystem::create_directories(output);
    const auto oldSource = renderer.shaderSource();
    const auto oldWidth = renderer.sceneTextureWidth(), oldHeight = renderer.sceneTextureHeight();
    struct Restore {
        renderer::SceneRenderer& renderer;
        std::string source;
        std::uint32_t oldWidth, oldHeight;
        bool done = false;
        void restore() {
            std::string error;
            require(renderer.applyShaderSource(source, error), "Restore shader: " + error);
            require(renderer.resize(oldWidth, oldHeight, error), "Restore dimensions: " + error);
            renderer.resetGlobalIllumination();
            done = true;
        }
        ~Restore() { if (!done) try { restore(); } catch (...) {} }
    } restore{renderer, oldSource, oldWidth, oldHeight};
    Json report{{"format", "RestArtEngine.MaterialRenderStateSmoke"}, {"version", 1},
        {"adapter", renderer.adapterName()}, {"checks", Json::array()}, {"passed", false}};
    const auto saveReport = [&] {
        std::ofstream stream(output / "material-render-states.json", std::ios::binary | std::ios::trunc);
        stream << report.dump(2) << '\n';
        stream.close();
        require(stream.good(), "Cannot save test report.");
    };
    const auto pass = [&](const char* text) {
        report["checks"].push_back(text);
        std::cout << "PASS: material render states: " << text << '\n';
    };

    try {
        std::string error;
        require(renderer.resize(width, height, error), error);
        require(renderer.applyShaderSource(
            "Surface EvaluateMaterial(float3 p, float3 n, Surface m) { return m; }", error), error);
        assets::AssetLibrary library;
        library.meshes.push_back(makeQuad());
        assets::MaterialAsset red;
        red.id = 101; red.name = "Render-state red";
        red.baseColor[0] = .75f; red.baseColor[1] = .025f; red.baseColor[2] = .02f;
        red.metallic = 0; red.roughness = .8f;
        auto blue = red;
        blue.id = 102; blue.name = "Render-state blue";
        std::swap(blue.baseColor[0], blue.baseColor[2]);
        library.materials = {red, blue};
        scene::World world;
        world.blackBackground = true;
        const auto redActor = world.createActor("Red base", 1001, 101);
        renderer::SceneSettings settings;
        settings.editorViewport = true;
        settings.viewportWidth = width; settings.viewportHeight = height;
        settings.cameraYaw = settings.cameraPitch = 0;
        settings.cameraDistance = 6;
        std::fill(std::begin(settings.cameraTarget), std::end(settings.cameraTarget), 0.f);
        settings.shadowMethod = renderer::ShadowMethod::Disabled;
        settings.debugView = 2;
        const auto render = [&](const assets::MaterialAsset* preview = nullptr) {
            FrameScope frame;
            require(renderer.render(settings, world, library, error, preview), error);
            auto pixels = readScene(renderer);
            require(renderer.present(false, error), error);
            return pixels;
        };

        // Keep the material parameter separate from geometry: switching cull
        // modes must not rebuild a mesh or depend on its authored winding changing.
        for (const auto path : {Path::Forward, Path::Deferred}) {
            settings.path = path;
            for (bool mirrored : {false, true}) {
                for (bool back : {false, true}) {
                    auto& transform = world.findActor(redActor)->transform;
                    transform.rotation[1] = back ? 180.f : 0.f;
                    transform.scale[0] = mirrored ? -1.f : 1.f;
                    for (const auto mode : {Cull::Off, Cull::Front, Cull::Back}) {
                        library.findMaterial(101)->setCullMode(mode);
                        settings.debugView = 2;
                        const auto pixels = render();
                        const auto value = center(pixels);
                        const bool visible = mode == Cull::Off || (back ? mode == Cull::Front : mode == Cull::Back);
                        require(visible ? value[0] > 150 && value[0] > value[2] + 100 : nearPixel(value, {0, 0, 0}),
                            "Raster Cull Off/Front/Back disagrees with the authored front or mirrored transform.");
                        if (visible) {
                            settings.debugView = 3;
                            require(nearPixel(center(render()), {128, 128, 255}), "Rendered back-face normals do not face the camera.");
                        }
                    }
                }
            }
        }
        pass("Forward and Deferred Cull Off/Front/Back, mirrored Actors and back-face shading normals");

        // Exercise the CPU picking accelerator directly using the same authored
        // surface. Existing callers that omit the new flag retain Cull Back.
        {
            assets::MeshQueryCache queries;
            assets::MeshRayHit hit;
            const assets::MeshRay front{{0, 0, 3}, {0, 0, -1}}, back{{0, 0, -3}, {0, 0, 1}};
            const auto& mesh = library.meshes.front();
            require(queries.intersect(mesh, front, 10, false, 1e-8f, hit), "Default picking lost the authored front.");
            require(!queries.intersect(mesh, back, 10, false, 1e-8f, hit), "Default picking accepted a culled back.");
            require(!queries.intersect(mesh, front, 10, false, 1e-8f, hit, true), "Cull Front picking accepted the front.");
            require(queries.intersect(mesh, back, 10, false, 1e-8f, hit, true), "Cull Front picking rejected the back.");
            require(queries.intersect(mesh, front, 10, true, 1e-8f, hit, true) &&
                queries.intersect(mesh, back, 10, true, 1e-8f, hit, true), "Cull Off picking did not override face filtering.");
        }
        pass("CPU picking Cull Off/Front/Back preserves old callers and matches authored sides");

        world.findActor(redActor)->transform = {};
        library.findMaterial(101)->setCullMode(Cull::Back);
        settings.debugView = 2;
        const auto blueActor = world.createActor("Blue comparison", 1001, 102);
        const std::array<Depth, 9> tests{Depth::Never, Depth::Less, Depth::Equal, Depth::LessEqual,
            Depth::Greater, Depth::NotEqual, Depth::GreaterEqual, Depth::Always, Depth::Disabled};
        for (const auto path : {Path::Forward, Path::Deferred}) {
            settings.path = path;
            for (int relation : {-1, 0, 1}) {
                // Positive Z is closer to the camera; the red reference at Z=0
                // is drawn first and establishes the depth buffer value.
                world.findActor(blueActor)->transform.position[2] = static_cast<float>(relation) * .4f;
                for (const auto test : tests) {
                    library.findMaterial(102)->depthTest = test;
                    bool blueWins = false;
                    switch (test) {
                    case Depth::Never: break;
                    case Depth::Less: blueWins = relation > 0; break;
                    case Depth::Equal: blueWins = relation == 0; break;
                    case Depth::LessEqual: blueWins = relation >= 0; break;
                    case Depth::Greater: blueWins = relation < 0; break;
                    case Depth::NotEqual: blueWins = relation != 0; break;
                    case Depth::GreaterEqual: blueWins = relation <= 0; break;
                    case Depth::Always: case Depth::Disabled: blueWins = true; break;
                    }
                    const auto value = center(render());
                    require(blueWins ? value[2] > value[0] + 100 : value[0] > value[2] + 100,
                        "GPU depth comparison selected the wrong overlapping surface (mode=" +
                        std::to_string(static_cast<int>(test)) + ", relative Z=" + std::to_string(relation) + ").");
                }
            }
            library.findMaterial(102)->depthTest = Depth::Less;
            world.findActor(blueActor)->transform.position[2] = -.4f;
            library.findMaterial(101)->depthWrite = false;
            require(center(render())[2] > 150, "ZWrite Off still occludes the later surface.");
            library.findMaterial(101)->depthWrite = true;
            require(center(render())[0] > 150, "Restoring ZWrite On did not restore occlusion.");
        }
        pass("all nine depth modes select expected nearer/equal/farther surfaces in both raster paths; ZWrite restores");

        // Submission culling must affect the query's input count while leaving
        // the final scene image unchanged. Readback flushes the test stream, but
        // production statistics still use their ordinary asynchronous polling.
        world.findActor(blueActor)->transform.position[0] = 100;
        world.findActor(blueActor)->transform.position[2] = 0;
        const auto readCount = [&](std::uint64_t expected) {
            const auto firstFrame = renderer.geometryStatistics().frameId + 1;
            Pixels last;
            for (unsigned frame = 0; frame < 16; ++frame) {
                last = render();
                const auto& statistics = renderer.geometryStatistics();
                if (statistics.status == renderer::GeometrySampleStatus::Ready &&
                    statistics.gpuFrameId >= firstFrame && statistics.inputTriangles == expected) return last;
            }
            throw std::runtime_error("Material render states: Main-view GPU submission count did not reach " + std::to_string(expected));
        };
        for (const auto path : {Path::Forward, Path::Deferred}) {
            settings.path = path;
            settings.frustumCulling = false;
            const auto unculled = readCount(4);
            settings.frustumCulling = true;
            const auto culled = readCount(2);
            require(changed(unculled, culled, 0) == 0, "Frustum culling changed visible raster pixels.");
        }
        report["frustumInputTriangles"] = {{"disabled", 4}, {"enabled", 2}};
        pass("camera frustum culling reduces actual GPU input primitives without changing visible pixels");

        {
            auto savedLibrary = std::move(library);
            auto savedWorld = std::move(world);
            const auto savedSettings = settings;
            library = {};
            library.createDefaults();
            auto importedPlane = *library.findMesh(2);
            importedPlane.id = 1002;
            importedPlane.primitive = assets::MeshPrimitive::Imported;
            library.meshes.push_back(std::move(importedPlane));
            world = {};
            world.blackBackground = true;
            const auto donorActor = world.createActor("Raised reflected red plane", 2, 1);
            auto* donorTransform = &world.findActor(donorActor)->transform;
            donorTransform->position[1] = 2;
            donorTransform->position[2] = -3;
            std::fill(std::begin(donorTransform->scale), std::end(donorTransform->scale), .15f);
            const auto groundActor = world.createActor("Analytic reflection receiver", 2, 2);
            auto* groundTransform = &world.findActor(groundActor)->transform;
            std::fill(std::begin(groundTransform->scale), std::end(groundTransform->scale), .4f);
            auto* donor = library.findMaterial(1);
            donor->baseColor[0] = .8f; donor->baseColor[1] = .15f; donor->baseColor[2] = .04f;
            donor->roughness = .7f; donor->metallic = 0; donor->grid = false;
            auto* ground = library.findMaterial(2);
            ground->baseColor[0] = ground->baseColor[1] = ground->baseColor[2] = .8f;
            ground->roughness = .05f; ground->metallic = 1; ground->grid = false;
            ground->setCullMode(Cull::Back);
            settings.cameraPitch = .4f;
            settings.debugView = 0;
            settings.rayTracing = true;
            for (const auto path : {Path::Forward, Path::Deferred}) for (const bool triangles : {false, true}) {
                settings.path = path;
                world.findActor(donorActor)->mesh.meshId = triangles ? 1002 : 2;
                donor->setCullMode(Cull::Back);
                const auto single = center(render());
                donor->setCullMode(Cull::Off);
                const auto both = center(render());
                donor->setCullMode(Cull::Front);
                const auto front = render();
                require(!nearPixel(single, both, 4), "Secondary-ray fixture did not isolate the reflected back face.");
                require(nearPixel(center(front), both), "Cull Front reflection differs from the equivalent Cull Off back face.");
                if (path == Path::Deferred)
                    savePixels(output / (triangles ? "triangle-cull-front-reflection.bmp" : "analytic-cull-front-reflection.bmp"), front);
            }
            library = std::move(savedLibrary);
            world = std::move(savedWorld);
            settings = savedSettings;
        }
        pass("analytic and generic-triangle reflection rays accept Cull Front back faces in both raster paths");

        {
            auto savedLibrary = std::move(library);
            auto savedWorld = std::move(world);
            const auto savedSettings = settings;
            library = {};
            library.createDefaults();
            library.meshes.push_back(makeQuad());
            world = {};
            world.blackBackground = true;
            world.createActor("Ray-distance GPU probe", 1001, 1);
            const auto closedActor = world.createActor("Offscreen closed primitive", 1, 2);
            world.findActor(closedActor)->transform.position[0] = 10;
            library.findMaterial(1)->setCullMode(Cull::Off);
            settings.debugView = 2;
            settings.rayTracing = true;
            settings.hardwareRayTracing = false;
            // The probe ray misses the visible quad and hits only the remote
            // closed object. Encoding its actual hit distance in a rendered
            // pixel observes near/far root selection independently of lighting.
            for (bool shadow : {false, true}) {
                const std::string probe =
                    "bool TraceScene(float3 o, float3 d, out float t, out float3 n, out int object, bool shadow);\n"
                    "Surface EvaluateMaterial(float3 p, float3 n, Surface m) {\n"
                    "float t; float3 hitNormal; int object;\n"
                    "bool hit = TraceScene(float3(10,0,3), float3(0,0,-1), t, hitNormal, object, " +
                    std::string(shadow ? "true" : "false") +
                    "); m.albedo = hit ? float3(t / 8.0, 0, 1) : float3(0,0,0); return m; }";
                require(renderer.applyShaderSource(probe, error), "Compile ray-distance probe: " + error);
                for (const assets::AssetId meshId : {assets::AssetId{1}, assets::AssetId{3}}) {
                    world.findActor(closedActor)->mesh.meshId = meshId;
                    for (const auto mode : {Cull::Off, Cull::Front, Cull::Back}) {
                        library.findMaterial(2)->setCullMode(mode);
                        const auto value = center(render());
                        const double actualDistance = std::pow(value[0] / 255.0, 2.2) * 8.0;
                        const bool useFarSurface = mode != Cull::Off && (shadow != (mode == Cull::Front));
                        require(value[2] > 250 && std::abs(actualDistance - (useFarSurface ? 4.0 : 2.0)) < .06,
                            "Closed analytic primitive selected the wrong cull/shadow near/far root.");
                    }
                }
            }
            require(renderer.applyShaderSource(
                "Surface EvaluateMaterial(float3 p, float3 n, Surface m) { return m; }", error), error);
            library = std::move(savedLibrary);
            world = std::move(savedWorld);
            settings = savedSettings;
        }
        pass("GPU hit-distance probes verify sphere/cube near/far roots for ordinary and reversed shadow rays");

        world.removeActor(blueActor);
        settings.hardwareRayTracing = true;
        settings.frustumCulling = true;
        settings.debugView = 2;
        (void)render();
        if (renderer.hardwareRayTracingSupported()) {
            require(renderer.hardwareRayTracingActive(), "Available DXR did not activate: " + renderer.hardwareRayTracingStatus());
            const auto initialDispatches = renderer.hardwareRayTracingDispatchCount();
            for (bool mirrored : {false, true}) for (bool back : {false, true}) {
                auto& transform = world.findActor(redActor)->transform;
                transform.rotation[1] = back ? 180.f : 0.f;
                transform.scale[0] = mirrored ? -1.f : 1.f;
                for (const auto mode : {Cull::Off, Cull::Front, Cull::Back}) {
                    library.findMaterial(101)->setCullMode(mode);
                    const auto value = center(render());
                    require(renderer.hardwareRayTracingActive(), "DXR became unavailable during face-state changes.");
                    const bool visible = mode == Cull::Off || (back ? mode == Cull::Front : mode == Cull::Back);
                    require(visible ? value[0] > 150 : nearPixel(value, {0, 0, 0}),
                        "DXR Cull Off/Front/Back disagrees with raster/authoring semantics.");
                }
            }
            report["faceStateDispatches"] = renderer.hardwareRayTracingDispatchCount() - initialDispatches;
            pass("actual DXR candidate filtering follows Cull Off/Front/Back and mirrored Actor changes");

            world.findActor(redActor)->transform = {};
            library.findMaterial(101)->setCullMode(Cull::Back);
            settings.debugView = 0;
            settings.globalIllumination.method = Method::PathTracing;
            settings.globalIllumination.mode = Mode::Realtime;
            settings.globalIllumination.samplesPerFrame = 2;
            settings.globalIllumination.targetSamples = 8;
            settings.globalIllumination.maxBounces = 3;
            (void)render();
            require(renderer.globalIlluminationStatus().effective == Method::PathTracing, "Realtime GI failed to activate.");
            for (const auto test : {Depth::Never, Depth::Equal, Depth::Greater, Depth::NotEqual,
                Depth::GreaterEqual, Depth::Always, Depth::Disabled}) {
                const auto dispatches = renderer.hardwareRayTracingDispatchCount();
                library.findMaterial(101)->depthTest = test;
                (void)render();
                const auto status = renderer.globalIlluminationStatus();
                require(!renderer.hardwareRayTracingActive() && status.requested == Method::PathTracing &&
                    status.effective == Method::Disabled && !status.reason.empty() &&
                    renderer.hardwareRayTracingDispatchCount() == dispatches,
                    "Nonstandard raster depth state produced mismatched hardware/GI visibility or lost its request.");
            }
            library.findMaterial(101)->depthTest = Depth::Less;
            library.findMaterial(101)->depthWrite = false;
            (void)render();
            require(!renderer.hardwareRayTracingActive() && renderer.globalIlluminationStatus().effective == Method::Disabled,
                "ZWrite Off incorrectly retained hardware GI.");
            library.findMaterial(101)->depthWrite = true;
            (void)render();
            require(renderer.hardwareRayTracingActive() && renderer.globalIlluminationStatus().effective == Method::PathTracing &&
                renderer.globalIlluminationStatus().accumulatedSamples == settings.globalIllumination.samplesPerFrame,
                "Restoring standard depth did not reactivate GI with fresh history.");
            pass("nonstandard depth states retain hardware/GI requests, explain inactivity and restore fresh accumulation");

            // A mirror looks back toward a red donor wholly BEHIND the camera.
            // Its raster draw can be culled, but its DXR geometry must survive.
            auto* mirror = library.findMaterial(101);
            mirror->baseColor[0] = mirror->baseColor[1] = mirror->baseColor[2] = .8f;
            mirror->metallic = 1; mirror->roughness = .045f;
            auto* donor = library.findMaterial(102);
            donor->baseColor[0] = .75f; donor->baseColor[1] = .025f; donor->baseColor[2] = .02f;
            const auto donorActor = world.createActor("Behind-camera reflected donor", 1001, 102);
            auto* actor = world.findActor(donorActor);
            actor->transform.position[2] = 8;
            actor->transform.rotation[1] = 180;
            actor->transform.scale[0] = actor->transform.scale[1] = 3;
            for (const bool realtime : {false, true}) {
                settings.globalIllumination.method = realtime ? Method::PathTracing : Method::Disabled;
                settings.frustumCulling = false;
                renderer.resetGlobalIllumination();
                const auto unculled = render();
                settings.frustumCulling = true;
                renderer.resetGlobalIllumination();
                const auto culled = render();
                require(changed(unculled, culled, 1) == 0, "Camera frustum culling removed a DXR/GI contributor.");
                actor->visible = false;
                renderer.resetGlobalIllumination();
                const auto absent = render();
                require(changed(culled, absent, 4) > 30, "Behind-camera donor did not affect reflected GPU pixels.");
                actor->visible = true;
                savePixels(output / (realtime ? "realtime-gi-offscreen-donor.bmp" : "hardware-offscreen-donor.bmp"), culled);
                report[realtime ? "realtimeOffscreenDonorPixels" : "hardwareOffscreenDonorPixels"] = changed(culled, absent, 4);
            }
            pass("offscreen contributors remain visible in hardware reflection and realtime GI when camera culling is enabled");
        } else {
            report["hardwareSkipped"] = renderer.hardwareRayTracingStatus();
            std::cout << "SKIP: material render states hardware checks: " << renderer.hardwareRayTracingStatus() << '\n';
        }
        report["validationErrors"] = renderer.validationErrorCount();
        require(renderer.validationErrorCount() == 0, "GPU validation reported errors.");
        restore.restore();
        report["passed"] = true;
        saveReport();
    } catch (const std::exception& failure) {
        report["error"] = failure.what();
        saveReport();
        throw;
    }
}

// The app calls this with a throwaway project. A two-colour texture distinguishes
// an actual UV lookup from a constant material, across both raster backends.
void runMaterialGraphSmoke(rae::renderer::SceneRenderer& renderer,
    const rae::project::ProjectPaths& project, const std::filesystem::path& outputDirectory) {
    using namespace rae;
    using Op = assets::MaterialOp;
    std::filesystem::create_directories(outputDirectory);
    checkLegacyMaterialGraphLayout(project.engineRoot / "Shaders/Private/Scene.hlsl");
    const auto directory = project.contentRoot / "GraphSmoke";
    std::filesystem::create_directories(directory);
    Pixels texture(width * height * 4, 0);
    for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
        const auto i = (y * width + x) * 4;
        texture[i + (x < width / 2 ? 0 : 2)] = 255;
        texture[i + 3] = 255;
    }
    savePixels(directory / "stripes.bmp", texture);
    for (size_t i = 0; i < texture.size(); i += 4) {
        texture[i] = 0;
        texture[i + 1] = 128;
        texture[i + 2] = 255;
    }
    savePixels(directory / "packed.bmp", texture);
    assets::AssetLibrary library;
    auto mesh = makeQuad();
    mesh.uvChannels[0] = {{{0, 0}}, {{1, 0}}, {{1, 1}}, {{0, 1}}};
    mesh.uvChannels[3].assign(4, {.75f, .5f});
    library.meshes.push_back(std::move(mesh));
    assets::MaterialAsset material;
    material.id = 47001;
    material.name = "Paint";
    material.twoSided = true;
    material.baseColor[0] = material.baseColor[2] = 0;
    material.baseColor[1] = 1;
    material.roughness = .35f;
    library.materials.push_back(material);
    scene::World world;
    world.blackBackground = true;
    const auto firstActor = world.createActor("Textured quad", library.meshes.front().id, material.id);

    renderer::SceneSettings settings;
    settings.editorViewport = true;
    settings.viewportWidth = width; settings.viewportHeight = height;
    settings.debugView = 2;
    settings.cameraYaw = settings.cameraPitch = 0; settings.cameraDistance = 4;
    std::fill_n(settings.cameraTarget, 3, 0.0f);
    settings.shadowMethod = renderer::ShadowMethod::Disabled;
    std::string error;
    require(renderer.ensureSceneTargetSize(width, height, error), error);
    const auto revision = renderer.shaderRevision();
    const auto render = [&](const assets::MaterialAsset* draft) {
        FrameScope frame;
        require(renderer.render(settings, world, library, error, draft), error);
        std::uint32_t w{}, h{};
        Pixels pixels;
        require(renderer.readScenePixels(pixels, w, h, error), error);
        require(w == width && h == height, "Unexpected material graph readback dimensions.");
        require(renderer.present(false, error), error);
        return pixels;
    };
    auto& graph = material.graph;
    graph.nodes.resize(5);
    graph.nodes[0].op = Op::UV;
    graph.nodes[1].op = Op::TextureSample; graph.nodes[1].a = 0;
    graph.nodes[1].texture = "GraphSmoke/stripes.bmp";
    graph.nodes[2].op = Op::Scalar; graph.nodes[2].name = "Gain"; graph.nodes[2].value[0] = .5f;
    graph.nodes[3].op = Op::Multiply; graph.nodes[3].a = 1; graph.nodes[3].b = 2;
    graph.nodes[4].op = Op::Saturate; graph.nodes[4].a = 3;
    graph.baseColor = 4; graph.roughness = 2; graph.metallic = 2;
    std::array<Pixels, 2> rasterStripes;
    for (const auto path : {renderer::RenderPath::Forward, renderer::RenderPath::Deferred}) {
        settings.path = path;
        settings.debugView = 2;
        graph.nodes[0].uvSet = 0;
        graph.nodes[2].value[0] = .5f;
        const auto striped = render(&material);
        rasterStripes[path == renderer::RenderPath::Forward ? 0 : 1] = striped;
        unsigned redPixels = 0, bluePixels = 0;
        for (size_t i = 0; i < striped.size(); i += 4) {
            if (striped[i] > 160 && striped[i + 1] < 15 && striped[i + 2] < 15) ++redPixels;
            if (striped[i + 2] > 160 && striped[i + 1] < 15 && striped[i] < 15) ++bluePixels;
        }
        require(redPixels > 200 && bluePixels > 200, "UV0 did not sample both halves of the texture.");
        savePixels(outputDirectory / (path == renderer::RenderPath::Forward ?
            "graph-forward.bmp" : "graph-deferred.bmp"), striped);
        graph.nodes[0].uvSet = 3;
        const auto blue = center(render(&material));
        require(nearPixel(blue, {0,0,186}, 5), "UV3 / scalar multiplication returned unexpected albedo.");
        graph.nodes[2].value[0] = .25f;
        require(nearPixel(center(render(&material)), {0,0,136}, 5),
            "A live gain edit did not change the sampled material.");
        settings.debugView = 5;
        require(nearPixel(center(render(&material)), {64,64,64}, 3), "Graph roughness output was lost.");
        settings.debugView = 6;
        require(nearPixel(center(render(&material)), {64,64,64}, 3), "Graph metallic output was lost.");
        settings.debugView = 2;
        require(nearPixel(center(render(nullptr)), {0,255,0}, 5), "Discard did not restore the committed surface.");
    }
    auto packed = material;
    auto& packedGraph = packed.graph;
    auto& packedSample = packedGraph.nodes.emplace_back();
    packedSample.op = Op::TextureSample;
    packedSample.texture = "GraphSmoke/packed.bmp";
    packedSample.srgb = false;
    auto& greenChannel = packedGraph.nodes.emplace_back();
    greenChannel.op = Op::Channel;
    greenChannel.a = 5;
    greenChannel.channel = 1;
    packedGraph.roughness = 6;
    settings.debugView = 5;
    require(nearPixel(center(render(&packed)), {128,128,128}, 3), "Packed texture green channel lost linear roughness.");
    packedGraph.nodes[5].srgb = true;
    require(nearPixel(center(render(&packed)), {55,55,55}, 3), "sRGB colour samples were not decoded to linear.");
    const auto preview = [&](const assets::MaterialAsset& sample) {
        FrameScope frame;
        require(renderer.renderMaterialPreview(sample, 128, error), error);
        std::uint32_t w{}, h{};
        Pixels pixels;
        require(renderer.readMaterialPreviewPixels(pixels, w, h, error), error);
        require(renderer.present(false, error), error);
        return pixels;
    };
    graph.nodes[0].uvSet = 0;
    const auto authoredPreview = preview(material);
    require(changed(authoredPreview, preview(library.materials.front())) > 128,
        "The offscreen material ball ignored the graph.");
    auto custom = material;
    custom.graph.nodes[0].uvSet = 3;
    custom.graph.nodes[2].value[0] = .5f;
    auto& function = custom.graph.nodes.emplace_back();
    function.op = Op::CustomHlsl;
    function.a = 1; function.b = 2; function.c = 2;
    function.code = "float gain = saturate(B.x);\nreturn float4(A.b * gain, 0, 0, 1);";
    custom.graph.baseColor = 5;
    require(renderer.prepareMaterialGraph(custom.graph, error), error);
    settings.debugView = 2;
    require(nearPixel(center(render(&custom)), {186,0,0}, 5), "Custom HLSL did not consume the texture and gain inputs.");
    auto invalid = custom;
    invalid.graph.nodes[5].code = "return unknown_material_function(A);";
    require(!renderer.prepareMaterialGraph(invalid.graph, error) && error.find("unknown_material_function") != std::string::npos,
        "Invalid custom HLSL produced no actionable compiler diagnostic.");
    require(nearPixel(center(render(&custom)), {186,0,0}, 5), "A failed HLSL compile disturbed the previous material.");

    auto named = custom;
    auto& expression = named.graph.nodes.back();
    expression.inputs[0] = {"Tint", assets::MaterialInputType::Float3, {1, 0, 0, 1}};
    expression.inputs[1] = {"Strength", assets::MaterialInputType::Float, {.5f, 0, 0, 0}};
    expression.b = -1;
    expression.code = "float3 paint = Tint * Strength;\nreturn float4(paint, 1);";
    require(renderer.prepareMaterialGraph(named.graph, error), error);
    for (const auto path : {renderer::RenderPath::Forward, renderer::RenderPath::Deferred}) {
        settings.path = path;
        expression.a = 1;
        expression.inputs[1].value[0] = .5f;
        require(nearPixel(center(render(&named)), {0,0,186}, 5), "A connected named input must override its default.");
        expression.a = -1;
        expression.inputs[1].value[0] = .25f;
        require(nearPixel(center(render(&named)), {136,0,0}, 5), "Changing a disconnected named input did not update pixels.");
    }
    auto staleBinding = named.graph;
    staleBinding.nodes.back().inputs[1].name = "Gain";
    require(!renderer.prepareMaterialGraph(staleBinding, error) && error.find("Strength") != std::string::npos,
        "Changing only an input name reused the old compiled program.");
    require(nearPixel(center(render(&named)), {136,0,0}, 5), "A rejected declaration disturbed the valid material.");

    settings.hardwareRayTracing = true;
    (void)render(nullptr);
    const bool supportsDxr = renderer.hardwareRayTracingSupported();
    const auto trace = [&](const assets::MaterialAsset* draft) {
        const auto before = renderer.hardwareRayTracingDispatchCount();
        auto pixels = render(draft);
        require(renderer.hardwareRayTracingActive() && renderer.hardwareRayTracingDispatchCount() > before &&
                renderer.renderFeatures().isActive(renderer::RenderFeature::HardwareRayTracing),
            "Expected a hardware dispatch. " + renderer.hardwareRayTracingStatus());
        return pixels;
    };
    if (supportsDxr) {
        require(renderer.hardwareRayTracingActive(), renderer.hardwareRayTracingStatus());
        graph.nodes[2].value[0] = .5f;
        const auto striped = trace(&material);
        savePixels(outputDirectory / "graph-dxr.bmp", striped);
        for (const auto& reference : rasterStripes)
            require(changed(striped, reference, 4) < 20, "DXR UV0 graph differs from raster on the same quad.");
        graph.nodes[0].uvSet = 3;
        require(nearPixel(center(trace(&material)), {0,0,186}, 5), "DXR lost the UV3 lookup.");
        auto unassigned = material;
        unassigned.graph.nodes[1].texture.clear();
        require(nearPixel(center(trace(&unassigned)), {186,186,186}, 5), "An unassigned DXR sample must be white.");
        unassigned.graph.nodes[1].texture = "GraphSmoke/missing.bmp";
        require(nearPixel(center(trace(&unassigned)), {186,0,186}, 5), "Missing DXR texture did not match raster magenta.");
        settings.hardwareRayTracing = false;
        (void)render(&material);
        (void)renderer.collectGarbage(0);
        settings.hardwareRayTracing = true;
        require(nearPixel(center(trace(&material)), {0,0,186}, 5), "Re-enabling a graph after GC lost its texture.");
        graph.nodes[2].value[0] = .25f;
        require(nearPixel(center(trace(&material)), {0,0,136}, 5), "A live DXR graph input was stale.");
        settings.debugView = 6;
        require(nearPixel(center(trace(&material)), {64,64,64}, 3), "DXR lost the metallic output.");
        settings.debugView = 5;
        require(nearPixel(center(trace(&packed)), {55,55,55}, 3), "DXR lost sRGB decoding.");
        packedGraph.nodes[5].srgb = false;
        require(nearPixel(center(trace(&packed)), {128,128,128}, 3), "DXR lost the packed linear roughness.");
        settings.debugView = 2;
        require(nearPixel(center(trace(&custom)), {186,0,0}, 5), "DXR did not execute custom HLSL.");
        require(nearPixel(center(trace(&named)), {136,0,0}, 5), "DXR ignored the named defaults.");
        expression.a = 1;
        require(nearPixel(center(trace(&named)), {0,0,136}, 5), "DXR input connection did not override its default.");
        expression.a = -1;
        require(!renderer.prepareMaterialGraph(staleBinding, error), "An invalid named binding compiled.");
        require(nearPixel(center(trace(&named)), {136,0,0}, 5), "A rejected edit changed the active DXR program.");
        std::cout << "PASS: DXR texture, UV, linear/sRGB data, outputs, custom HLSL and named inputs.\n";

        auto& gi = settings.globalIllumination;
        settings.debugView = 0;
        gi.method = renderer::GlobalIlluminationMethod::PathTracing;
        gi.targetSamples = 8; gi.samplesPerFrame = 2; gi.maxBounces = 2;
        for (const auto mode : {renderer::GlobalIlluminationMode::Progressive, renderer::GlobalIlluminationMode::Realtime}) {
            gi.mode = mode;
            gi.denoiser = renderer::GlobalIlluminationDenoiser::TemporalSpatial;
            expression.inputs[0].value = {1,0,0,1};
            (void)trace(&named);
            const auto redFrame = trace(&named);
            const auto accumulated = renderer.globalIlluminationStatus();
            require(accumulated.accumulatedSamples == 4 && accumulated.effective == gi.method &&
                accumulated.effectiveMode == gi.mode, "Static graph interrupted GI accumulation.");
            expression.inputs[0].value = {0,0,1,1};
            const auto blueFrame = trace(&named);
            const auto edited = renderer.globalIlluminationStatus();
            require(edited.accumulatedSamples == 2 && edited.historyRevision > accumulated.historyRevision &&
                changed(redFrame, blueFrame, 10) > 300, "Editing a named default did not restart and recolour GI.");
            const std::string prefix = mode == renderer::GlobalIlluminationMode::Realtime ? "graph-realtime" : "graph-progressive";
            savePixels(outputDirectory / (prefix + "-red.bmp"), redFrame);
            savePixels(outputDirectory / (prefix + "-blue.bmp"), blueFrame);
        }
        gi.method = renderer::GlobalIlluminationMethod::ProbeGrid;
        gi.probeGridX = gi.probeGridY = gi.probeGridZ = 4;
        gi.probeRayCount = 4;
        (void)trace(&named);
        const auto probes = renderer.globalIlluminationStatus();
        require(probes.usesHardwareProbeTrace && probes.usesHardwareReflections,
            "A graph disabled hardware probes or independent hardware reflections.");
        auto fileEdit = material;
        const auto liveImage = directory / "live.bmp";
        std::filesystem::copy_file(directory / "stripes.bmp", liveImage, std::filesystem::copy_options::overwrite_existing);
        fileEdit.graph.nodes[1].texture = "GraphSmoke/live.bmp";
        gi.method = renderer::GlobalIlluminationMethod::PathTracing;
        gi.mode = renderer::GlobalIlluminationMode::Progressive;
        (void)trace(&fileEdit);
        const auto oldTexture = trace(&fileEdit);
        const auto oldHistory = renderer.globalIlluminationStatus();
        for (size_t i = 0; i < texture.size(); i += 4) {
            texture[i] = 255;
            texture[i + 1] = texture[i + 2] = 0;
        }
        const auto stamp = std::filesystem::last_write_time(liveImage);
        savePixels(liveImage, texture);
        std::filesystem::last_write_time(liveImage, stamp + std::chrono::seconds(2));
        std::this_thread::sleep_for(std::chrono::milliseconds(520)); // 500 ms image timestamp poll.
        const auto reloaded = trace(&fileEdit);
        const auto newHistory = renderer.globalIlluminationStatus();
        require(oldHistory.accumulatedSamples == 4 && newHistory.accumulatedSamples == 2 &&
                newHistory.historyRevision > oldHistory.historyRevision && changed(oldTexture, reloaded, 10) > 300,
            "Replacing an image in place did not invalidate accumulated radiance.");
        gi = {};
        settings.debugView = 2;
        auto pixelOnly = named;
        pixelOnly.graph.nodes.back().a = 1;
        pixelOnly.graph.nodes.back().code = "return float4(0.5 + ddx(A.b), 0, 0, 1);";
        require(renderer.prepareMaterialGraph(pixelOnly.graph, error), error);
        const auto before = renderer.hardwareRayTracingDispatchCount();
        require(nearPixel(center(render(&pixelOnly)), {186,0,0}, 5), "Pixel-only HLSL lost its raster output.");
        const auto& blocked = renderer.renderFeatures().at(renderer::RenderFeature::HardwareRayTracing);
        require(!renderer.hardwareRayTracingActive() && renderer.hardwareRayTracingDispatchCount() == before &&
                blocked.state == renderer::FeatureState::BlockedByDependency &&
                blocked.reason.find("DXR") != std::string::npos && blocked.reason.find("node") != std::string::npos,
            "Pixel-only graph failed to report the compute shader limitation. " + renderer.hardwareRayTracingStatus());
        require(nearPixel(center(trace(&named)), {0,0,136}, 5), "DXR did not resume the last valid graph.");
        require(nearPixel(center(trace(nullptr)), {0,255,0}, 5), "Discard did not restore the fixed DXR surface.");
        std::cout << "PASS: graph edits restarted progressive and realtime GI, probes and reflections dispatched, "
            "pixel-only HLSL fell back and DXR recovered.\n";
    } else {
        const auto before = renderer.hardwareRayTracingDispatchCount();
        require(nearPixel(center(render(&custom)), {186,0,0}, 5), "Requesting DXR lost the raster graph colour.");
        const auto& feature = renderer.renderFeatures().at(renderer::RenderFeature::HardwareRayTracing);
        require(!renderer.hardwareRayTracingActive() && renderer.hardwareRayTracingDispatchCount() == before &&
            feature.state != renderer::FeatureState::Off && !feature.reason.empty(),
            "The unsupported device dispatched DXR or discarded its request.");
        std::cout << "SKIP: material graph DXR dispatch. " << renderer.hardwareRayTracingStatus() << '\n';
    }
    settings.hardwareRayTracing = false;

    library.materials.front() = custom;
    require(!renderer.rayTracingSupported(world, library),
        "Analytic ray preview incorrectly reported support for a material graph.");
    auto second = custom;
    second.id += 1;
    second.graph.nodes[5].code = "return float4(0, C.x, 0, 1);";
    library.materials.push_back(second);
    const auto secondActor = world.createActor("Independent HLSL", library.meshes.front().id, second.id);
    for (const auto id : {firstActor, secondActor}) {
        auto& transform = world.findActor(id)->transform;
        std::fill_n(transform.scale, 3, .55f);
        transform.position[0] = id == firstActor ? -.65f : .65f;
    }
    const auto checkPrograms = [&](renderer::RenderPath path, bool afterReload) {
        settings.path = path;
        settings.debugView = 2;
        const auto sideBySide = render(nullptr);
        int red = 0, green = 0;
        for (size_t i = 0; i < sideBySide.size(); i += 4) {
            red += sideBySide[i] > 160 && sideBySide[i + 1] < 20;
            green += sideBySide[i + 1] > 160 && sideBySide[i] < 20;
        }
        require(red > 100 && green > 100, "Two HLSL materials did not keep independent pixel programs.");
        if (afterReload) {
            settings.debugView = 5;
            const auto roughness = render(nullptr);
            for (size_t i = 0; i < sideBySide.size(); i += 4) {
                if (sideBySide[i] <= 160 && sideBySide[i + 1] <= 160) continue;
                require(std::abs(int(roughness[i]) - 204) <= 3,
                    "A material retained its previous shared surface shader after a hot compile.");
            }
        } else {
            savePixels(outputDirectory / (path == renderer::RenderPath::Forward ?
                "custom-forward.bmp" : "custom-deferred.bmp"), sideBySide);
        }
    };
    for (const auto path : {renderer::RenderPath::Forward, renderer::RenderPath::Deferred}) {
        checkPrograms(path, false);
    }
    if (supportsDxr) {
        // Two instances of the same mesh. Their section overrides are swapped,
        // so indexing only by mesh or only by Actor cannot match both draws.
        auto& split = library.meshes.front();
        split.materialSlots = {{"Lower", "lower", custom.id}, {"Upper", "upper", second.id}};
        split.sections = {{0,3,0}, {3,3,1}};
        split.markGeometryModified();
        world.findActor(secondActor)->mesh.materialOverrides = {second.id, custom.id};
        const auto raster = render(nullptr);
        settings.hardwareRayTracing = true;
        const auto rays = trace(nullptr);
        savePixels(outputDirectory / "graph-dxr-slots.bmp", rays);
        // Pixels exactly on the shared diagonal follow different tie-breaking
        // rules. Require matching interiors and a visible change on remapping.
        require(changed(rays, raster, 4) < 120, "DXR lost the per-instance material sections.");
        world.findActor(secondActor)->mesh.materialOverrides.clear();
        const auto remapped = trace(nullptr);
        require(changed(remapped, rays, 32) > 200, "Changing an Actor slot did not affect DXR.");
        split.sections.clear();
        split.materialSlots.clear();
        split.markGeometryModified();
        savePixels(outputDirectory / "custom-dxr.bmp", trace(nullptr));
        settings.hardwareRayTracing = false;
    }
    require(renderer.shaderRevision() == revision, "Editing graph inputs recompiled the project shader.");
    for (auto& asset : library.materials) asset.graph.roughness = -1;
    const auto sharedSource = renderer.shaderSource();
    require(renderer.applyShaderSource(
        "Surface EvaluateMaterial(float3 p, float3 n, Surface m) { m.roughness = 0.8; return m; }", error), error);
    require(renderer.shaderRevision() == revision + 1, "Shared hot compile did not publish exactly one revision.");
    for (const auto path : {renderer::RenderPath::Forward, renderer::RenderPath::Deferred}) {
        checkPrograms(path, true);
    }
    if (supportsDxr) {
        settings.hardwareRayTracing = true;
        settings.debugView = 5;
        const auto roughness = trace(nullptr);
        require(std::count_if(roughness.begin(), roughness.end(), [](std::uint8_t v) {
            return std::abs(int(v) - 204) <= 3;
        }) > 1500, "DXR graph did not publish the new shared shader.");
    }
    require(renderer.applyShaderSource(sharedSource, error), error);
    if (supportsDxr) {
        // The donor is behind the camera. Its texture can reach the image only
        // via a secondary reflection hit on the front-facing metal receiver.
        world = {};
        world.blackBackground = true;
        auto mirror = library.materials.front();
        mirror.graph = {};
        std::fill_n(mirror.baseColor, 3, 1.0f);
        mirror.metallic = 1.0f;
        mirror.roughness = .045f;
        library.materials.front() = mirror;
        auto& donor = library.materials.back();
        donor.graph = graph;
        donor.graph.baseColor = 1;
        donor.graph.roughness = donor.graph.metallic = -1;
        donor.roughness = .85f;
        donor.metallic = 0;
        auto& quad = library.meshes.front();
        quad.uvChannels[1].assign(4, {.25f,.5f});
        quad.markGeometryModified();
        world.createActor("Mirror", quad.id, mirror.id);
        const auto reflected = world.createActor("Behind camera", quad.id, donor.id);
        auto& transform = world.findActor(reflected)->transform;
        transform.position[2] = 6.0f;
        std::fill_n(transform.scale, 3, 3.0f);
        const auto light = world.createLight("Illuminate reflected face", scene::LightType::Directional);
        world.findActor(light)->transform.rotation[1] = 180;
        world.findActor(light)->light->intensity = 2;
        settings.debugView = 0;
        settings.path = renderer::RenderPath::Deferred;
        using Method = renderer::GlobalIlluminationMethod;
        auto& gi = settings.globalIllumination;
        gi.maxBounces = 2;
        gi.samplesPerFrame = 4;
        gi.indirectDiffuse = false;
        for (const auto method : {Method::Disabled, Method::PathTracing, Method::ScreenSpace}) {
            gi.method = method;
            const std::string prefix = method == Method::Disabled ? "graph-mirror-dxr" :
                method == Method::PathTracing ? "graph-mirror-path" : "graph-mirror-ssgi";
            donor.graph.nodes[0].uvSet = 1;
            const auto redFrame = trace(nullptr);
            donor.graph.nodes[0].uvSet = 3;
            const auto blueFrame = trace(nullptr);
            savePixels(outputDirectory / (prefix + "-red.bmp"), redFrame);
            savePixels(outputDirectory / (prefix + "-blue.bmp"), blueFrame);
            const auto red = center(redFrame), blue = center(blueFrame);
            require(red[0] > red[2] + 60 && blue[2] > blue[0] + 60 &&
                    changed(redFrame, blueFrame, 32) > 300, "Offscreen graph was lost in " + prefix);
        }
        // Force the fallback projection of a UV-less cube face, including a
        // mirrored nonuniform transform, and compare it with the raster draw.
        gi = {};
        settings.debugView = 2;
        world.findActor(reflected)->visible = false;
        auto& face = world.actors.front();
        face.mesh.materialId = donor.id;
        face.transform.scale[0] = -.9f;
        face.transform.scale[1] = 1.2f;
        face.transform.position[0] = .35f;
        quad.uvChannels = {};
        quad.primitive = assets::MeshPrimitive::Cube;
        for (auto& vertex : quad.vertices) vertex.position[2] = 1.0f;
        quad.markGeometryModified();
        donor.graph.nodes[0].uvSet = 0;
        settings.hardwareRayTracing = false;
        const auto projected = render(nullptr);
        settings.hardwareRayTracing = true;
        const auto projectedRay = trace(nullptr);
        require(changed(projected, projectedRay, 4) < 20 &&
            changed(projectedRay, Pixels(projectedRay.size()), 32) > 300,
            "DXR lost the mirrored object's local projection.");
        std::cout << "PASS: hardware graph slots, shader reload and textured offscreen secondary hits.\n";
    }
    require(renderer.validationErrorCount() == 0, "GPU validation errors while drawing material graphs.");
    std::cout << "PASS: UV texture samples, packed channels, graph math, live inputs, surface outputs, discard, "
        "material preview, independent HLSL programs, shared shader hot compile and failed compile recovery on Forward/Deferred.\n";
}
