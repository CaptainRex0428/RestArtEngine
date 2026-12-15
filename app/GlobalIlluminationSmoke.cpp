#include "GlobalIlluminationSmoke.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <RestArtEngine/Renderer/SceneRenderer.h>
#include <RestArtEngine/Assets/AssetFile.h>
#include <RestArtEngine/Assets/AssetLibrary.h>
#include <RestArtEngine/Scene/World.h>
#include <RestArtEngine/Core/TraceProfiler.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <chrono>
#include <map>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using Json = nlohmann::json;
using Pixels = std::vector<std::uint8_t>;
using Mask = std::vector<std::uint8_t>;
using Colour = std::array<double, 3>;

void require(bool value, const std::string& message) {
    if (!value) throw std::runtime_error("GI: " + message);
}
void write(const std::filesystem::path& path, const std::string& value) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(value.data(), static_cast<std::streamsize>(value.size()));
    stream.close();
    require(stream.good(), "Cannot write validation output.");
}
Pixels readScene(rae::renderer::SceneRenderer& renderer,
                 std::uint32_t* actualWidth = nullptr, std::uint32_t* actualHeight = nullptr) {
    auto* view = static_cast<ID3D11ShaderResourceView*>(renderer.sceneTexture());
    require(view != nullptr, "Scene image is unavailable.");
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture, staging;
    require(SUCCEEDED(resource.As(&texture)), "Scene image is not a texture.");
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    require(desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM, "Unexpected scene format.");
    if (actualWidth) *actualWidth = desc.Width;
    if (actualHeight) *actualHeight = desc.Height;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    require(SUCCEEDED(renderer.device()->CreateTexture2D(&desc, nullptr, &staging)), "Cannot allocate readback.");
    Pixels pixels(static_cast<std::size_t>(desc.Width) * desc.Height * 4);
    renderer.context()->CopyResource(staging.Get(), texture.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    require(SUCCEEDED(renderer.context()->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "Cannot map scene readback.");
    for (UINT row = 0; row < desc.Height; ++row)
        std::memcpy(pixels.data() + static_cast<std::size_t>(row) * desc.Width * 4,
            static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(row) * mapped.RowPitch,
            static_cast<std::size_t>(desc.Width) * 4);
    renderer.context()->Unmap(staging.Get(), 0);
    return pixels;
}
Pixels readSceneRegion(rae::renderer::SceneRenderer& renderer, std::uint32_t x, std::uint32_t y,
                       std::uint32_t width, std::uint32_t height) {
    std::uint32_t textureWidth = 0, textureHeight = 0;
    const auto image = readScene(renderer, &textureWidth, &textureHeight);
    require(x <= textureWidth && y <= textureHeight && width <= textureWidth - x && height <= textureHeight - y,
        "Requested viewport region is outside the actual scene texture.");
    Pixels region(static_cast<std::size_t>(width) * height * 4);
    for (std::uint32_t row = 0; row < height; ++row)
        std::memcpy(region.data() + static_cast<std::size_t>(row) * width * 4,
            image.data() + (static_cast<std::size_t>(y + row) * textureWidth + x) * 4,
            static_cast<std::size_t>(width) * 4);
    return region;
}
void savePixels(const std::filesystem::path& path, const Pixels& rgba,
                std::uint32_t width, std::uint32_t height) {
    require(rgba.size() == static_cast<std::size_t>(width) * height * 4, "Invalid screenshot dimensions.");
    auto bgra = rgba;
    for (std::size_t pixel = 0; pixel < bgra.size(); pixel += 4) std::swap(bgra[pixel], bgra[pixel + 2]);
    BITMAPFILEHEADER file{};
    BITMAPINFOHEADER info{};
    file.bfType = 0x4d42;
    file.bfOffBits = sizeof(file) + sizeof(info);
    file.bfSize = file.bfOffBits + static_cast<DWORD>(bgra.size());
    info.biSize = sizeof(info);
    info.biWidth = static_cast<LONG>(width);
    info.biHeight = -static_cast<LONG>(height);
    info.biPlanes = 1;
    info.biBitCount = 32;
    info.biCompression = BI_RGB;
    info.biSizeImage = static_cast<DWORD>(bgra.size());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(&file), sizeof(file));
    stream.write(reinterpret_cast<const char*>(&info), sizeof(info));
    stream.write(reinterpret_cast<const char*>(bgra.data()), static_cast<std::streamsize>(bgra.size()));
    stream.close();
    require(stream.good(), "Cannot save GPU image.");
}

Mask floorMask(const Pixels& albedo, const Pixels& normals, std::uint32_t width, std::uint32_t height) {
    require(albedo.size() == normals.size() && albedo.size() == static_cast<std::size_t>(width) * height * 4,
        "Debug mask images differ in size.");
    Mask mask(static_cast<std::size_t>(width) * height);
    // Neutral .65 floor, encoded by the Albedo debug view. The white sphere is
    // brighter and its curved normals do not survive the 3x3 erosion below.
    for (std::size_t pixel = 0; pixel < mask.size(); ++pixel) {
        const auto at = pixel * 4;
        const int red = albedo[at], green = albedo[at + 1], blue = albedo[at + 2];
        const bool neutral = red >= 205 && red <= 215 && std::abs(red - green) <= 1 && std::abs(red - blue) <= 1;
        const bool up = std::abs(static_cast<int>(normals[at]) - 128) <= 1 && normals[at + 1] >= 254 &&
            std::abs(static_cast<int>(normals[at + 2]) - 128) <= 1;
        mask[pixel] = neutral && up ? 1 : 0;
    }
    Mask eroded(mask.size());
    for (std::uint32_t y = 1; y + 1 < height; ++y)
        for (std::uint32_t x = 1; x + 1 < width; ++x) {
            bool inside = true;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                    inside &= mask[static_cast<std::size_t>(static_cast<int>(y) + dy) * width +
                        static_cast<std::uint32_t>(static_cast<int>(x) + dx)] != 0;
            eroded[static_cast<std::size_t>(y) * width + x] = inside ? 1 : 0;
        }
    return eroded;
}
std::size_t maskCount(const Mask& mask) {
    return static_cast<std::size_t>(std::count(mask.begin(), mask.end(), std::uint8_t{1}));
}
Colour meanColour(const Pixels& image, const Mask& mask) {
    require(image.size() == mask.size() * 4 && maskCount(mask) != 0, "Empty or invalid floor mask.");
    Colour mean{};
    for (std::size_t pixel = 0; pixel < mask.size(); ++pixel)
        if (mask[pixel]) for (unsigned channel = 0; channel < 3; ++channel) mean[channel] += image[pixel * 4 + channel];
    for (auto& value : mean) value /= static_cast<double>(maskCount(mask)) * 255.0;
    return mean;
}
double meanError(const Pixels& first, const Pixels& second, const Mask& mask) {
    require(first.size() == second.size() && first.size() == mask.size() * 4 && maskCount(mask) != 0,
        "Invalid image comparison/mask.");
    double difference = 0;
    for (std::size_t pixel = 0; pixel < mask.size(); ++pixel)
        if (mask[pixel]) for (unsigned channel = 0; channel < 3; ++channel)
            difference += std::abs(static_cast<int>(first[pixel * 4 + channel]) - static_cast<int>(second[pixel * 4 + channel]));
    return difference / (static_cast<double>(maskCount(mask)) * 3.0 * 255.0);
}
// Reconstruct exposed radiance from unsaturated display pixels only for an
// approximate gain-linearity check. This is not a raw HDR readback: quantized
// ACES/gamma inversion has an explicit tolerance and clipped pixels are rejected.
double reconstructedRadianceMean(const Pixels& image, const Mask& mask) {
    double total = 0.0;
    std::size_t count = 0;
    for (std::size_t pixel = 0; pixel < mask.size(); ++pixel) {
        if (!mask[pixel]) continue;
        for (unsigned channel = 0; channel < 3; ++channel) {
            const auto value = image[pixel * 4 + channel];
            require(value < 250, "Gain-linearity fixture contains near-clipped display pixels.");
            const double mapped = std::pow(static_cast<double>(value) / 255.0, 2.2);
            const double a = 2.51 - 2.43 * mapped;
            const double b = 0.03 - 0.59 * mapped;
            total += (-b + std::sqrt(b * b + 0.56 * a * mapped)) / (2.0 * a);
            ++count;
        }
    }
    require(count != 0, "Empty gain-linearity receiver mask.");
    return total / static_cast<double>(count);
}
std::size_t changedPixels(const Pixels& first, const Pixels& second, int tolerance = 2) {
    require(first.size() == second.size(), "Image sizes differ.");
    std::size_t result = 0;
    for (std::size_t pixel = 0; pixel < first.size(); pixel += 4) {
        bool changed = false;
        for (unsigned channel = 0; channel < 3; ++channel)
            changed |= std::abs(static_cast<int>(first[pixel + channel]) - static_cast<int>(second[pixel + channel])) > tolerance;
        if (changed) ++result;
    }
    return result;
}
std::size_t visiblePixels(const Pixels& image, int threshold = 3) {
    std::size_t result = 0;
    for (std::size_t pixel = 0; pixel < image.size(); pixel += 4)
        if (std::max({static_cast<int>(image[pixel]), static_cast<int>(image[pixel + 1]),
                      static_cast<int>(image[pixel + 2])}) > threshold) ++result;
    return result;
}

// Sample the interior of the Cornell ceiling at the smoke test's 1281x721 framing.
// The existing scene readback is common to all backends; retain only this ROI
// between frames. Individual pixels catch grain; 8x8 means catch broad pulses.
template<typename RenderFrame>
Json cornellCeilingStability(RenderFrame&& frame, const Pixels& baseline, unsigned imageWidth,
                            const std::vector<unsigned>& tiles, float tileLimit) {
    constexpr unsigned side = 8, frameCount = 16;
    const auto luma = [](const Pixels& image, std::size_t index) {
        return (image[index]*0.2126f + image[index+1]*0.7152f + image[index+2]*0.0722f);
    };
    const auto p95 = [](std::vector<float>& samples) {
        const auto index = samples.size() - samples.size()/20 - 1;
        std::nth_element(samples.begin(), samples.begin()+index, samples.end());
        return samples[index];
    };
    for (unsigned i = 0; i < 32; ++i) frame(false);
    std::vector<float> low(tiles.size(), 255.0f), high(tiles.size(), 0.0f);
    std::vector<float> previous(tiles.size()*side*side), differences;
    differences.reserve((frameCount-1)*previous.size());
    double total = 0.0, totalAboveOff = 0.0;
    for (unsigned f = 0; f < frameCount; ++f) {
        const auto pixels = frame(true);
        std::size_t sample = 0;
        for (std::size_t t = 0; t < tiles.size(); ++t) {
            float sum = 0.0f;
            for (unsigned y = 0; y < side; ++y) for (unsigned x = 0; x < side; ++x, ++sample) {
                const auto index = (tiles[t] + y*imageWidth + x)*4;
                const auto value = luma(pixels, index);
                sum += value;
                totalAboveOff += value - luma(baseline, index);
                if (f) differences.push_back(std::abs(value-previous[sample]));
                previous[sample] = value;
            }
            total += sum;
            const auto average = sum / (side*side);
            low[t] = std::min(low[t], average);
            high[t] = std::max(high[t], average);
        }
    }
    for (std::size_t t = 0; t < tiles.size(); ++t) high[t] -= low[t];
    const auto tileRange = p95(high), pixelDelta = p95(differences);
    const auto mean = total / (previous.size()*frameCount);
    const auto aboveOff = totalAboveOff / (previous.size()*frameCount);
    return {{"frames",frameCount}, {"warmup",32}, {"ceilingPixels",previous.size()},
        {"gain",3.61f}, {"meanY",mean}, {"meanAboveGiOffY",aboveOff}, {"adjacentPixelP95",pixelDelta},
        {"tileRangeP95",tileRange}, {"tileRangeLimit",tileLimit}, {"adjacentPixelLimit",3.0f},
        {"passed",aboveOff > 1.0 && tileRange <= tileLimit && pixelDelta <= 3.0f}};
}

struct TraceFrame {
    TraceFrame() { rae::diagnostics::beginFrame(); }
    ~TraceFrame() { rae::diagnostics::endFrame(); }
};

Mask erodeMask(const Mask& mask, std::uint32_t width, std::uint32_t height, int radius) {
    require(mask.size() == static_cast<std::size_t>(width) * height && radius >= 0,
        "Invalid receiver mask dimensions.");
    Mask result(mask.size());
    for (int y = radius; y < static_cast<int>(height) - radius; ++y)
        for (int x = radius; x < static_cast<int>(width) - radius; ++x) {
            bool inside = true;
            for (int dy = -radius; dy <= radius; ++dy)
                for (int dx = -radius; dx <= radius; ++dx)
                    inside &= mask[static_cast<std::size_t>(y + dy) * width + static_cast<std::size_t>(x + dx)] != 0;
            result[static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)] = inside ? 1 : 0;
        }
    return result;
}

struct NeighbourMasks { Mask redSphere, blueCube; };
NeighbourMasks neighbourReceiverMasks(const Pixels& albedo, const Pixels& normals,
                                      std::uint32_t width, std::uint32_t height) {
    require(albedo.size() == normals.size() && albedo.size() == static_cast<std::size_t>(width) * height * 4,
        "Invalid neighbour receiver debug images.");
    NeighbourMasks masks{Mask(albedo.size() / 4), Mask(albedo.size() / 4)};
    for (std::size_t pixel = 0; pixel < masks.redSphere.size(); ++pixel) {
        const auto p = pixel * 4;
        const int r = albedo[p], g = albedo[p + 1], b = albedo[p + 2];
        const bool red = r > 180 && r > g + 70 && r > b + 70;
        const bool blue = b > 180 && b > r + 70 && b > g + 50;
        // +X-facing, camera-visible part of the sphere looks toward the cube.
        // The cube's -X face looks toward the sphere. These are GPU normals,
        // not screen rectangles that might also include a donor or the floor.
        masks.redSphere[pixel] = red && normals[p] >= 160 && normals[p + 1] >= 60 &&
            normals[p + 1] <= 195 && normals[p + 2] >= 150 ? 1 : 0;
        masks.blueCube[pixel] = blue && normals[p] <= 1 &&
            std::abs(static_cast<int>(normals[p + 1]) - 128) <= 1 &&
            std::abs(static_cast<int>(normals[p + 2]) - 128) <= 1 ? 1 : 0;
    }
    masks.redSphere = erodeMask(masks.redSphere, width, height, 2);
    masks.blueCube = erodeMask(masks.blueCube, width, height, 2);
    require(maskCount(masks.redSphere) >= 40 && maskCount(masks.blueCube) >= 40,
        "GPU albedo/normal masks do not contain enough inner coloured receiver pixels (" +
        std::to_string(maskCount(masks.redSphere)) + "/" + std::to_string(maskCount(masks.blueCube)) + ").");
    return masks;
}

double channelDifference(const Pixels& high, const Pixels& low, const Mask& mask, unsigned channel) {
    return meanColour(high, mask)[channel] - meanColour(low, mask)[channel];
}
std::size_t increasedChannelPixels(const Pixels& high, const Pixels& low, const Mask& mask, unsigned channel) {
    require(high.size() == low.size() && high.size() == mask.size() * 4 && channel < 3,
        "Invalid coloured-receiver comparison.");
    std::size_t result = 0;
    for (std::size_t pixel = 0; pixel < mask.size(); ++pixel)
        if (mask[pixel] && high[pixel * 4 + channel] > low[pixel * 4 + channel]) ++result;
    return result;
}

// Fixed receivers and fixed geometry isolate changes caused by their neighbour's
// reflectance. The donor's target channel changes; the receiving material does
// not. A neutral-floor-only test cannot establish this coloured-surface contract.
void runNeighbourColourTransport(rae::renderer::SceneRenderer& renderer,
                                const std::filesystem::path& output, Json& report) {
    using namespace rae;
    using Method = renderer::GlobalIlluminationMethod;
    using Mode = renderer::GlobalIlluminationMode;
    constexpr std::uint32_t width = 320, height = 240;
    const auto previousWidth = renderer.sceneTextureWidth(), previousHeight = renderer.sceneTextureHeight();
    struct RestoreSize {
        renderer::SceneRenderer& renderer;
        std::uint32_t width, height;
        ~RestoreSize() {
            try { std::string ignored; renderer.resize(width, height, ignored); renderer.resetGlobalIllumination(); }
            catch (...) {}
        }
    } restore{renderer, previousWidth, previousHeight};
    std::string error;
    require(renderer.resize(width, height, error), error);
    assets::AssetLibrary assets;
    assets.createDefaults();
    assets.materials.clear();
    constexpr assets::AssetId redId = 201, blueId = 202, floorId = 203;
    const std::array<float, 3> redPaint{.75f, .04f, .04f}, bluePaint{.04f, .1f, .75f};
    const std::array<float, 3> redLow{.04f, .04f, .04f}, blueLow{.04f, .1f, .04f};
    const auto material = [&](assets::AssetId id, const char* name, const std::array<float, 3>& colour, float roughness) {
        assets::MaterialAsset value;
        value.id = id; value.name = name; value.metallic = 0; value.roughness = roughness; value.grid = false;
        std::copy(colour.begin(), colour.end(), value.baseColor);
        assets.materials.push_back(value);
    };
    material(redId, "Painted red sphere", redPaint, .4f);
    material(blueId, "Painted blue cube", bluePaint, .4f);
    material(floorId, "Neutral neighbour floor", {.4f, .4f, .4f}, .85f);
    const auto setColour = [&](assets::AssetId id, const std::array<float, 3>& colour) {
        std::copy(colour.begin(), colour.end(), assets.findMaterial(id)->baseColor);
    };
    const auto painted = [&] {
        setColour(redId, redPaint); setColour(blueId, bluePaint);
        for (const auto id : {redId, blueId}) {
            assets.findMaterial(id)->metallic = 0;
            assets.findMaterial(id)->roughness = .4f;
        }
    };
    scene::World world;
    world.blackBackground = true;
    const auto sphere = world.createActor("Coloured receiver sphere", 1, redId);
    world.findActor(sphere)->transform.position[0] = -.8f;
    world.findActor(sphere)->transform.position[1] = .75f;
    for (auto& scale : world.findActor(sphere)->transform.scale) scale = .75f;
    const auto cube = world.createActor("Coloured receiver cube", 3, blueId);
    world.findActor(cube)->transform.position[0] = .8f;
    world.findActor(cube)->transform.position[1] = .75f;
    world.findActor(cube)->transform.scale[0] = .7f;
    world.findActor(cube)->transform.scale[1] = .75f;
    world.findActor(cube)->transform.scale[2] = .7f;
    const auto floor = world.createActor("Coloured receiver neutral floor", 2, floorId);
    for (auto& scale : world.findActor(floor)->transform.scale) scale = .25f;
    renderer::SceneSettings settings;
    settings.editorViewport = true;
    settings.viewportWidth = width; settings.viewportHeight = height;
    settings.cameraYaw = -.35f; settings.cameraPitch = .18f; settings.cameraDistance = 5.5f;
    settings.cameraTarget[1] = .75f;
    settings.hardwareRayTracing = true;
    settings.hardwareRayTracingReflections = false;
    settings.hardwareRayTracingShadows = true;
    settings.globalIllumination.method = Method::PathTracing;
    settings.globalIllumination.mode = Mode::Progressive;
    settings.globalIllumination.indirectDiffuse = true;
    settings.globalIllumination.indirectSpecular = false;
    settings.globalIllumination.samplesPerFrame = 16;
    settings.globalIllumination.targetSamples = 512;
    settings.globalIllumination.maxBounces = 4;
    const auto render = [&] {
        TraceFrame frame;
        std::string renderError;
        require(renderer.render(settings, world, assets, renderError), renderError);
        return readScene(renderer);
    };
    const auto masksForCurrentMaterials = [&] {
        settings.debugView = 2;
        const auto albedo = render();
        settings.debugView = 3;
        const auto normals = render();
        settings.debugView = 0;
        return neighbourReceiverMasks(albedo, normals, width, height);
    };
    const auto capture = [&](const char* name, std::uint32_t samples) {
        settings.globalIllumination.targetSamples = samples;
        renderer.resetGlobalIllumination();
        Pixels image;
        for (std::uint32_t frame = 0; frame <= samples; ++frame) {
            image = render();
            const auto status = renderer.globalIlluminationStatus();
            require(status.effective == Method::PathTracing && status.effectiveMode == settings.globalIllumination.mode,
                "Neighbour transport became unavailable: " + status.reason);
            if (status.accumulatedSamples >= samples) break;
        }
        require(renderer.globalIlluminationStatus().accumulatedSamples == samples,
            "Neighbour transport did not reach the requested sample count.");
        savePixels(output / (std::string(name) + ".bmp"), image, width, height);
        return image;
    };
    auto& metrics = report["metrics"]["colouredReceivers"];
    const auto receiverMasks = masksForCurrentMaterials();
    metrics["paintedRedSpherePixels"] = maskCount(receiverMasks.redSphere);
    metrics["paintedBlueCubePixels"] = maskCount(receiverMasks.blueCube);
    Pixels maskImage(static_cast<std::size_t>(width) * height * 4, 0);
    for (std::size_t pixel = 0; pixel < receiverMasks.redSphere.size(); ++pixel) {
        maskImage[pixel * 4] = receiverMasks.redSphere[pixel] ? 255 : 0;
        maskImage[pixel * 4 + 2] = receiverMasks.blueCube[pixel] ? 255 : 0;
        maskImage[pixel * 4 + 3] = 255;
    }
    savePixels(output / "neighbours-receiver-masks.bmp", maskImage, width, height);

    settings.globalIllumination.indirectDiffuse = false;
    const auto directBothHigh = capture("neighbours-direct-only", 64);
    setColour(blueId, blueLow);
    const auto directBlueLow = capture("neighbours-direct-blue-donor-low", 64);
    setColour(blueId, bluePaint); setColour(redId, redLow);
    const auto directRedLow = capture("neighbours-direct-red-donor-low", 64);
    metrics["directOnlyRedReceiverMae"] = meanError(directBothHigh, directBlueLow, receiverMasks.redSphere);
    metrics["directOnlyBlueReceiverMae"] = meanError(directBothHigh, directRedLow, receiverMasks.blueCube);
    require(metrics["directOnlyRedReceiverMae"].get<double>() == 0 &&
        metrics["directOnlyBlueReceiverMae"].get<double>() == 0,
        "Changing a neighbour's colour affected the fixed receiver without indirect contributions.");

    painted();
    settings.globalIllumination.indirectDiffuse = true;
    const auto paintedBothHigh = capture("neighbours-painted-indirect", 512);
    setColour(blueId, blueLow);
    const auto paintedBlueLow = capture("neighbours-painted-blue-donor-low", 512);
    setColour(blueId, bluePaint); setColour(redId, redLow);
    const auto paintedRedLow = capture("neighbours-painted-red-donor-low", 512);
    const auto blueToRed = channelDifference(paintedBothHigh, paintedBlueLow, receiverMasks.redSphere, 2);
    const auto redToBlue = channelDifference(paintedBothHigh, paintedRedLow, receiverMasks.blueCube, 0);
    metrics["progressiveBlueToRedReceiverBlueDelta"] = blueToRed;
    metrics["progressiveRedToBlueReceiverRedDelta"] = redToBlue;
    metrics["paintedRedReceiverMeanRgb"] = meanColour(paintedBothHigh, receiverMasks.redSphere);
    metrics["paintedBlueReceiverMeanRgb"] = meanColour(paintedBothHigh, receiverMasks.blueCube);
    require(blueToRed > .0002 && redToBlue > .0002,
        "Progressive GI did not produce the correct bidirectional colour change on fixed coloured receivers (" +
        std::to_string(blueToRed) + "/" + std::to_string(redToBlue) + ").");
    report["checks"].push_back("progressive bidirectional donor-colour transfer changes fixed painted receivers; direct-only receiver controls stay exact");
    std::cout << "PASS: GI coloured receiver progressive transfer (blue->red=" << blueToRed << ", red->blue=" << redToBlue << ").\n";

    painted(); setColour(redId, {.75f, 0, 0});
    const auto pureRedMask = masksForCurrentMaterials().redSphere;
    const auto saturatedRedHigh = capture("neighbours-saturated-red-blue-donor-high", 256);
    setColour(blueId, blueLow);
    const auto saturatedRedLow = capture("neighbours-saturated-red-blue-donor-low", 256);
    const auto redForeignIncreases = increasedChannelPixels(saturatedRedHigh, saturatedRedLow, pureRedMask, 2);
    metrics["saturatedRedForeignBlueIncreasedPixels"] = redForeignIncreases;
    metrics["saturatedRedForeignBlueMeanDelta"] = channelDifference(saturatedRedHigh, saturatedRedLow, pureRedMask, 2);
    require(redForeignIncreases == 0 && metrics["saturatedRedForeignBlueMeanDelta"].get<double>() == 0,
        "A zero-blue diffuse red receiver reflected additional blue instead of absorbing it.");
    painted(); setColour(blueId, {0, 0, .75f});
    const auto pureBlueMask = masksForCurrentMaterials().blueCube;
    const auto saturatedBlueHigh = capture("neighbours-saturated-blue-red-donor-high", 256);
    setColour(redId, redLow);
    const auto saturatedBlueLow = capture("neighbours-saturated-blue-red-donor-low", 256);
    const auto blueForeignIncreases = increasedChannelPixels(saturatedBlueHigh, saturatedBlueLow, pureBlueMask, 0);
    metrics["saturatedBlueForeignRedIncreasedPixels"] = blueForeignIncreases;
    metrics["saturatedBlueForeignRedMeanDelta"] = channelDifference(saturatedBlueHigh, saturatedBlueLow, pureBlueMask, 0);
    require(blueForeignIncreases == 0 && metrics["saturatedBlueForeignRedMeanDelta"].get<double>() == 0,
        "A zero-red diffuse blue receiver reflected additional red instead of absorbing it.");
    report["checks"].push_back("pure saturated diffuse receivers absorb their zero-reflectance foreign channels exactly instead of receiving an artificial colour boost");
    std::cout << "PASS: GI pure saturated receiver absorption; increased foreign-channel pixels=0/0.\n";

    painted();
    settings.globalIllumination.mode = Mode::Realtime;
    settings.globalIllumination.indirectDiffuse = false;
    const auto realtimeDirectHigh = capture("neighbours-realtime-direct-only", 64);
    setColour(blueId, blueLow);
    const auto realtimeDirectBlueLow = capture("neighbours-realtime-direct-blue-donor-low", 64);
    setColour(blueId, bluePaint); setColour(redId, redLow);
    const auto realtimeDirectRedLow = capture("neighbours-realtime-direct-red-donor-low", 64);
    metrics["realtimeDirectOnlyRedReceiverMae"] = meanError(realtimeDirectHigh, realtimeDirectBlueLow, receiverMasks.redSphere);
    metrics["realtimeDirectOnlyBlueReceiverMae"] = meanError(realtimeDirectHigh, realtimeDirectRedLow, receiverMasks.blueCube);
    require(metrics["realtimeDirectOnlyRedReceiverMae"].get<double>() == 0 &&
        metrics["realtimeDirectOnlyBlueReceiverMae"].get<double>() == 0,
        "Realtime donor colour changed a fixed receiver without indirect contributions.");
    painted();
    settings.globalIllumination.indirectDiffuse = true;
    const auto realtimeBothHigh = capture("neighbours-realtime-painted-indirect", 256);
    setColour(blueId, blueLow);
    const auto realtimeBlueLow = capture("neighbours-realtime-blue-donor-low", 256);
    setColour(blueId, bluePaint); setColour(redId, redLow);
    const auto realtimeRedLow = capture("neighbours-realtime-red-donor-low", 256);
    const auto realtimeBlueToRed = channelDifference(realtimeBothHigh, realtimeBlueLow, receiverMasks.redSphere, 2);
    const auto realtimeRedToBlue = channelDifference(realtimeBothHigh, realtimeRedLow, receiverMasks.blueCube, 0);
    metrics["realtimeBlueToRedReceiverBlueDelta"] = realtimeBlueToRed;
    metrics["realtimeRedToBlueReceiverRedDelta"] = realtimeRedToBlue;
    require(realtimeBlueToRed > .0002 && realtimeRedToBlue > .0002,
        "Realtime GI did not transfer neighbour colour in both fixed coloured receiver masks (" +
        std::to_string(realtimeBlueToRed) + "/" + std::to_string(realtimeRedToBlue) + ").");
    report["checks"].push_back("realtime painted-neighbour transport is causal in both eroded inner receiver masks");
    std::cout << "PASS: GI coloured receiver realtime transfer (blue->red=" << realtimeBlueToRed << ", red->blue=" << realtimeRedToBlue << ").\n";

    // These are the reported material values, not modified user assets. Pure
    // foreign diffuse reflectance is zero; high metallic further reduces the
    // diffuse lobe. Record the measured strength rather than demanding a boost.
    const std::array<float, 3> userRed{.9812f, 0, 0}, userBlue{0, .1294f, 1};
    setColour(redId, userRed); setColour(blueId, userBlue);
    assets.findMaterial(redId)->metallic = .313f; assets.findMaterial(redId)->roughness = .638f;
    assets.findMaterial(blueId)->metallic = .867f; assets.findMaterial(blueId)->roughness = .744f;
    settings.globalIllumination.mode = Mode::Progressive;
    const auto userMasks = masksForCurrentMaterials();
    settings.globalIllumination.indirectDiffuse = false;
    settings.globalIllumination.indirectSpecular = false;
    const auto userDirect = capture("neighbours-reported-materials-direct-only", 64);
    settings.globalIllumination.indirectDiffuse = true;
    settings.globalIllumination.indirectSpecular = true;
    const auto userBothHigh = capture("neighbours-reported-materials-indirect", 512);
    setColour(blueId, {0, .1294f, 0});
    const auto userBlueLow = capture("neighbours-reported-materials-blue-donor-low", 512);
    setColour(blueId, userBlue); setColour(redId, {0, 0, 0});
    const auto userRedLow = capture("neighbours-reported-materials-red-donor-low", 512);
    metrics["reportedBlueToRedReceiverBlueDelta"] = channelDifference(userBothHigh, userBlueLow, userMasks.redSphere, 2);
    metrics["reportedRedToBlueReceiverRedDelta"] = channelDifference(userBothHigh, userRedLow, userMasks.blueCube, 0);
    metrics["reportedRedReceiverMeanRgb"] = meanColour(userBothHigh, userMasks.redSphere);
    metrics["reportedBlueReceiverMeanRgb"] = meanColour(userBothHigh, userMasks.blueCube);
    metrics["reportedRedReceiverDirectMeanRgb"] = meanColour(userDirect, userMasks.redSphere);
    metrics["reportedBlueReceiverDirectMeanRgb"] = meanColour(userDirect, userMasks.blueCube);
    metrics["reportedMaterialValues"] = {{"red", {{"baseColor", userRed}, {"metallic", .313}, {"roughness", .638}}},
        {"blue", {{"baseColor", userBlue}, {"metallic", .867}, {"roughness", .744}}}};
    metrics["reportedForeignDiffuseReflectance"] = {{"redReceiverBlue", 0}, {"blueReceiverRed", 0}};
    metrics["reportedNormalIncidenceForeignSpecularF0"] = {{"redReceiverBlue", .04 * (1 - .313)},
        {"blueReceiverRed", .04 * (1 - .867)}};
    report["checks"].push_back("reported high-metal pure-colour materials are measured separately without requiring exaggerated foreign-colour transfer");
    std::cout << "PASS: GI reported material reference images/metrics recorded without changing user assets or lighting gain.\n";
}
void runAreaLightTransport(rae::renderer::SceneRenderer& renderer,
    const std::filesystem::path& output, Json& report) {
    using namespace rae;
    constexpr std::uint32_t width = 160, height = 120;
    std::string error;
    require(renderer.resize(width, height, error), error);
    scene::World world;
    world.blackBackground = true;
    world.environment.overrideLighting = true;
    world.environment.directionalIntensity = world.environment.environmentIntensity = 0;
    auto& light = world.environment.areaLight;
    light.enabled = true;
    light.center[1] = 3;
    light.halfAxisU[0] = light.halfAxisV[2] = .7f;
    std::fill(std::begin(light.radiance), std::end(light.radiance), 10.0f);
    assets::AssetLibrary assets;
    assets.createDefaults();
    assets.materials.clear();
    assets::MaterialAsset diffuse;
    diffuse.id = 901; diffuse.name = "Area light neutral receiver";
    diffuse.metallic = 0; diffuse.roughness = .8f; diffuse.grid = false;
    std::fill(std::begin(diffuse.baseColor), std::end(diffuse.baseColor), .65f);
    assets.materials.push_back(diffuse);
    auto mirror = diffuse;
    mirror.id = 902; mirror.name = "Area light mirror";
    mirror.metallic = 1; mirror.roughness = .04f;
    std::fill(std::begin(mirror.baseColor), std::end(mirror.baseColor), .95f);
    assets.materials.push_back(mirror);
    renderer::SceneSettings settings;
    settings.editorViewport = true;
    settings.viewportWidth = width; settings.viewportHeight = height;
    settings.hardwareRayTracing = true;
    settings.cameraYaw = 0; settings.cameraPitch = .1f; settings.cameraDistance = 6;
    settings.cameraTarget[1] = 1.3f;
    settings.globalIllumination.method = renderer::GlobalIlluminationMethod::PathTracing;
    settings.globalIllumination.mode = renderer::GlobalIlluminationMode::Progressive;
    settings.globalIllumination.samplesPerFrame = 16;
    settings.globalIllumination.targetSamples = 128;
    settings.globalIllumination.maxBounces = 1;
    const auto render = [&] {
        TraceFrame frame;
        require(renderer.render(settings, world, assets, error), error);
        return readScene(renderer);
    };
    const auto capture = [&](const char* name) {
        Pixels pixels;
        for (unsigned frame = 0; frame < 10; ++frame) {
            pixels = render();
            const auto status = renderer.globalIlluminationStatus();
            require(status.effective == renderer::GlobalIlluminationMethod::PathTracing,
                "Rectangle test needs active progressive DXR: " + status.reason);
            if (status.accumulatedSamples >= settings.globalIllumination.targetSamples) {
                savePixels(output / (std::string(name) + ".bmp"), pixels, width, height);
                return pixels;
            }
        }
        throw std::runtime_error("Rectangle test did not reach its sample budget.");
    };
    const auto front = capture("area-emitter-front");
    require(visiblePixels(front, 180) > 30, "Rectangle emitter is not visible to primary rays.");
    light.halfAxisV[2] *= -1;
    const auto back = capture("area-emitter-back");
    require(visiblePixels(back) == 0, "Rectangle emitter radiates from its back face.");
    light.halfAxisV[2] *= -1;
    const auto blocker = world.createActor("Primary occluder", 3, diffuse.id);
    auto& blockTransform = world.findActor(blocker)->transform;
    blockTransform.position[1] = 2; blockTransform.position[2] = 2;
    blockTransform.scale[0] = blockTransform.scale[1] = 3;
    blockTransform.scale[2] = .1f;
    const auto blocked = capture("area-emitter-occluded");
    require(visiblePixels(blocked) == 0, "Rectangle emitter shines through opaque foreground geometry.");
    world.removeActor(blocker);
    const auto floor = world.createActor("Diffuse floor", 2, diffuse.id);
    std::fill(std::begin(world.findActor(floor)->transform.scale), std::end(world.findActor(floor)->transform.scale), .3f);
    settings.debugView = 2; const auto floorAlbedo = render();
    settings.debugView = 3; const auto floorNormals = render();
    const auto receiver = floorMask(floorAlbedo, floorNormals, width, height);
    require(maskCount(receiver) > 100, "Rectangle test did not identify its floor receiver.");
    settings.debugView = 0;
    const auto lit = capture("area-floor-lit");
    const auto litMean = meanColour(lit, receiver);
    require(litMean[0] > .12, "Rectangle light does not illuminate diffuse surfaces.");
    const auto ceiling = world.createActor("Geometry behind emitter", 3, diffuse.id);
    auto& ceilingTransform = world.findActor(ceiling)->transform;
    ceilingTransform.position[1] = 3.2f;
    ceilingTransform.scale[0] = ceilingTransform.scale[2] = 3;
    ceilingTransform.scale[1] = .05f;
    const auto behind = capture("area-floor-light-backstop");
    require(meanError(lit, behind, receiver) < .001,
        "Geometry beyond the sampled rectangle incorrectly shadows its finite light segment.");
    world.findActor(ceiling)->transform.position[1] = 1.5f;
    const auto shadowed = capture("area-floor-shadowed");
    settings.debugView = 2; const auto shadowAlbedo = render();
    settings.debugView = 3; const auto shadowNormals = render();
    const auto shadowReceiver = floorMask(shadowAlbedo, shadowNormals, width, height);
    settings.debugView = 0;
    require(maskCount(shadowReceiver) > 30 && meanColour(shadowed, shadowReceiver)[0] < litMean[0] * .5,
        "Opaque geometry did not shadow the floor from the rectangle.");
    settings.hardwareRayTracingShadows = false;
    const auto noShadows = capture("area-floor-shadows-disabled");
    require(meanColour(noShadows, shadowReceiver)[0] > meanColour(shadowed, shadowReceiver)[0] + .1,
        "Progressive hardware shadow switch did not disable rectangle shadows.");
    settings.hardwareRayTracingShadows = true;
    world.removeActor(ceiling);
    world.removeActor(floor);
    const auto sphere = world.createActor("Mirror sphere", 1, mirror.id);
    world.findActor(sphere)->transform.position[1] = 1.1f;
    settings.debugView = 2;
    const auto sphereAlbedo = render();
    settings.debugView = 0;
    const auto specular = capture("area-mirror-highlight");
    std::size_t highlightedSpherePixels = 0;
    for (std::size_t pixel = 0; pixel < specular.size(); pixel += 4)
        if (sphereAlbedo[pixel] > 240 && sphereAlbedo[pixel + 1] > 240 && sphereAlbedo[pixel + 2] > 240 &&
            specular[pixel] > 60 && specular[pixel + 1] > 60 && specular[pixel + 2] > 60)
            ++highlightedSpherePixels;
    require(highlightedSpherePixels > 3, "Near-mirror sphere has no actual reflected rectangle highlight.");
    const auto revision = renderer.globalIlluminationStatus().historyRevision;
    std::fill(std::begin(light.radiance), std::end(light.radiance), 2.0f);
    (void)render();
    require(renderer.globalIlluminationStatus().historyRevision > revision &&
        renderer.globalIlluminationStatus().accumulatedSamples == 16,
        "Rectangle radiance edit did not restart accumulation immediately.");
    light.enabled = false;
    const auto disabled = capture("area-disabled");
    require(visiblePixels(disabled) == 0, "Disabled rectangle or zero environment still lights the scene.");
    settings.globalIllumination.mode = renderer::GlobalIlluminationMode::Realtime;
    light.enabled = true;
    const auto realtimeDispatch = renderer.hardwareRayTracingDispatchCount();
    const auto realtimeLit = capture("area-realtime-lit");
    require(renderer.globalIlluminationStatus().effective == renderer::GlobalIlluminationMethod::PathTracing &&
        renderer.globalIlluminationStatus().effectiveMode == renderer::GlobalIlluminationMode::Realtime &&
        renderer.hardwareRayTracingDispatchCount() > realtimeDispatch && visiblePixels(realtimeLit) > 3,
        "Realtime rectangle lighting did not execute GI and illuminate the scene.");
    light.enabled = false;
    const auto realtimeDark = capture("area-realtime-disabled");
    require(visiblePixels(realtimeDark) == 0,
        "Disabled realtime rectangle retained direct or historical indirect lighting.");
    report["metrics"]["areaLightFloorMean"] = litMean;
    report["metrics"]["areaLightPrimaryPixels"] = visiblePixels(front, 180);
    report["metrics"]["areaLightMirrorHighlightPixels"] = highlightedSpherePixels;
    report["checks"].push_back("single-sided rectangle primary visibility, occlusion, finite shadow segment, diffuse/mirror transport, radiance reset and realtime lighting");
    std::cout << "PASS: GI rectangle emitter, diffuse/mirror MIS, finite shadows, live history reset and realtime lighting.\n";
}
} // namespace

void runGlobalIlluminationSmoke(rae::renderer::SceneRenderer& renderer,
    const std::filesystem::path& outputDirectory) {
    using namespace rae;
    using Method = renderer::GlobalIlluminationMethod;
    using Mode = renderer::GlobalIlluminationMode;
    const auto output = std::filesystem::absolute(outputDirectory);
    std::filesystem::create_directories(output);
    const auto oldSource = renderer.shaderSource();
    const auto oldWidth = renderer.sceneTextureWidth(), oldHeight = renderer.sceneTextureHeight();
    struct Restore {
        renderer::SceneRenderer& renderer;
        const std::string& source;
        std::uint32_t width, height;
        bool done = false;
        void restore() {
            std::string error;
            const bool applied = renderer.applyShaderSource(source, error);
            require(applied, "Cannot restore shader source: " + error);
            const bool resized = renderer.resize(width, height, error);
            require(resized, "Cannot restore render dimensions: " + error);
            renderer.resetGlobalIllumination();
            done = true;
        }
        ~Restore() { if (!done) try { restore(); } catch (...) {} }
    } restore{renderer, oldSource, oldWidth, oldHeight};
    Json report{{"format", "RestArtEngine.GlobalIlluminationSmoke"}, {"version", 1},
        {"adapter", renderer.adapterName()}, {"checks", Json::array()}, {"metrics", Json::object()}, {"passed", false}};
    const auto saveReport = [&] { write(output / "gi-report.json", report.dump(2) + '\n'); };
    const auto pass = [&](const char* message) {
        report["checks"].push_back(message);
        std::cout << "PASS: GI " << message << '\n';
    };

    try {
        std::string error;
        constexpr std::uint32_t width = 160, height = 120;
        require(renderer.resize(width, height, error), error);
        assets::AssetLibrary assets;
        assets.createDefaults();
        assets.materials.clear();
        const auto addMaterial = [&](assets::AssetId id, const char* name, float r, float g, float b) {
            assets::MaterialAsset material;
            material.id = id; material.name = name;
            material.baseColor[0] = r; material.baseColor[1] = g; material.baseColor[2] = b;
            material.metallic = 0; material.roughness = 0.9f; material.grid = false;
            material.twoSided = false;
            assets.materials.push_back(material);
        };
        constexpr assets::AssetId floorMaterial = 101, leftMaterial = 102, rightMaterial = 103,
            backMaterial = 104, sphereMaterial = 105;
        addMaterial(floorMaterial, "Neutral diffuse floor", .65f, .65f, .65f);
        addMaterial(leftMaterial, "Red diffuse wall", .75f, .03f, .02f);
        addMaterial(rightMaterial, "Blue diffuse wall", .02f, .03f, .75f);
        addMaterial(backMaterial, "Neutral back wall", .72f, .72f, .72f);
        addMaterial(sphereMaterial, "White sphere", .82f, .82f, .82f);
        scene::World world;
        world.blackBackground = true;
        const auto floor = world.createActor("Neutral floor", 2, floorMaterial);
        for (float& scale : world.findActor(floor)->transform.scale) scale = .25f;
        const auto leftWall = world.createActor("Red left wall", 3, leftMaterial);
        world.findActor(leftWall)->transform.position[0] = -2.0f;
        world.findActor(leftWall)->transform.position[1] = 1.0f;
        world.findActor(leftWall)->transform.scale[0] = .08f;
        world.findActor(leftWall)->transform.scale[1] = 1.0f;
        world.findActor(leftWall)->transform.scale[2] = 2.0f;
        const auto rightWall = world.createActor("Blue right wall", 3, rightMaterial);
        world.findActor(rightWall)->transform.position[0] = 2.0f;
        world.findActor(rightWall)->transform.position[1] = 1.0f;
        world.findActor(rightWall)->transform.scale[0] = .08f;
        world.findActor(rightWall)->transform.scale[1] = 1.0f;
        world.findActor(rightWall)->transform.scale[2] = 2.0f;
        const auto backWall = world.createActor("Neutral back wall", 3, backMaterial);
        world.findActor(backWall)->transform.position[1] = 1.0f;
        world.findActor(backWall)->transform.position[2] = -2.0f;
        world.findActor(backWall)->transform.scale[0] = 2.0f;
        world.findActor(backWall)->transform.scale[1] = 1.0f;
        world.findActor(backWall)->transform.scale[2] = .08f;
        const auto sphere = world.createActor("Neutral sphere", 1, sphereMaterial);
        world.findActor(sphere)->transform.position[1] = .65f;
        for (float& scale : world.findActor(sphere)->transform.scale) scale = .65f;
        renderer::SceneSettings settings;
        settings.editorViewport = true;
        settings.viewportWidth = width; settings.viewportHeight = height;
        settings.cameraYaw = .35f; settings.cameraPitch = .3f; settings.cameraDistance = 7.0f;
        settings.cameraTarget[1] = 1.0f;
        settings.hardwareRayTracing = true;
        settings.hardwareRayTracingReflections = false; // Independent preview-only reflection option.
        settings.hardwareRayTracingShadows = true;
        settings.globalIllumination.method = Method::PathTracing;
        settings.globalIllumination.mode = Mode::Progressive;
        settings.globalIllumination.indirectDiffuse = true;
        settings.globalIllumination.indirectSpecular = false; // Isolate diffuse interreflection.
        settings.globalIllumination.samplesPerFrame = 1;
        settings.globalIllumination.targetSamples = 256;
        settings.globalIllumination.maxBounces = 4;
        const auto render = [&](const assets::MaterialAsset* preview = nullptr) {
            TraceFrame frame;
            std::string renderError;
            require(renderer.render(settings, world, assets, renderError, preview), renderError);
            return readScene(renderer);
        };
        const auto dispatchStart = renderer.hardwareRayTracingDispatchCount();
        (void)render();
        if (!renderer.hardwareRayTracingSupported()) {
            const auto status = renderer.globalIlluminationStatus();
            require(status.requested == Method::PathTracing && status.effective == Method::Disabled &&
                status.accumulatedSamples == 0 && !status.reason.empty() &&
                renderer.hardwareRayTracingDispatchCount() == dispatchStart,
                "Unsupported hardware did not preserve the request and explain the skipped GI execution.");
            report["hardwareExecutionSkipped"] = status.reason;
            report["validationErrors"] = renderer.validationErrorCount();
            require(renderer.validationErrorCount() == 0, "Fallback produced graphics validation errors.");
            restore.restore();
            report["passed"] = true;
            saveReport();
            std::cout << "SKIP: GI hardware execution: " << status.reason << '\n';
            return;
        }
        require(renderer.hardwareRayTracingActive() && renderer.globalIlluminationStatus().effective == Method::PathTracing &&
            renderer.globalIlluminationStatus().requestedMode == Mode::Progressive &&
            renderer.globalIlluminationStatus().effectiveMode == Mode::Progressive &&
            renderer.hardwareRayTracingDispatchCount() > dispatchStart,
            "Actual path tracing did not activate: " + renderer.globalIlluminationStatus().reason);

        settings.debugView = 2;
        const auto albedo = render();
        settings.debugView = 3;
        const auto normals = render();
        const auto mask = floorMask(albedo, normals, width, height);
        report["metrics"]["floorPixels"] = maskCount(mask);
        require(maskCount(mask) >= 100, "GPU albedo/normal mask did not identify enough neutral floor pixels.");
        Pixels maskImage(mask.size() * 4, 255);
        for (std::size_t pixel = 0; pixel < mask.size(); ++pixel)
            for (unsigned channel = 0; channel != 3; ++channel) maskImage[pixel * 4 + channel] = mask[pixel] ? 255 : 0;
        savePixels(output / "neutral-floor-mask.bmp", maskImage, width, height);
        settings.debugView = 0;
        renderer.resetGlobalIllumination();
        const auto sample1 = render();
        require(renderer.globalIlluminationStatus().accumulatedSamples == 1, "First progressive frame did not contain one sample.");
        savePixels(output / "path-001.bmp", sample1, width, height);
        settings.globalIllumination.samplesPerFrame = 15;
        const auto sample16 = render();
        require(renderer.globalIlluminationStatus().accumulatedSamples == 16, "Progressive sample accounting is incorrect.");
        savePixels(output / "path-016.bmp", sample16, width, height);
        settings.globalIllumination.samplesPerFrame = 16;
        const auto advanceTo = [&](std::uint32_t target, const assets::MaterialAsset* preview = nullptr) {
            Pixels image;
            for (std::uint32_t frame = 0; frame <= target + 1; ++frame) {
                image = render(preview);
                const auto status = renderer.globalIlluminationStatus();
                require(status.effective == Method::PathTracing, "GI became unavailable: " + status.reason);
                if (status.accumulatedSamples >= target) {
                    require(status.accumulatedSamples == target, "Progressive render exceeded its expected sample count.");
                    return image;
                }
            }
            throw std::runtime_error("GI: Progressive renderer did not reach its target.");
        };
        const auto sample64 = advanceTo(64);
        const auto redMulti = advanceTo(256);
        savePixels(output / "path-256.bmp", redMulti, width, height);
        const auto error1 = meanError(sample1, redMulti, mask);
        const auto error16 = meanError(sample16, redMulti, mask);
        const auto error64 = meanError(sample64, redMulti, mask);
        report["metrics"]["floorMae1To256"] = error1;
        report["metrics"]["floorMae16To256"] = error16;
        report["metrics"]["floorMae64To256"] = error64;
        require(error1 > .0001 && error64 < error1 * .9,
            "The neutral floor image did not converge toward its 256-sample reference.");
        const auto cappedHistory = renderer.globalIlluminationStatus().historyRevision;
        for (int frame = 0; frame < 3; ++frame)
            require(changedPixels(redMulti, render(), 0) == 0 &&
                renderer.globalIlluminationStatus().accumulatedSamples == 256 &&
                renderer.globalIlluminationStatus().historyRevision == cappedHistory,
                "Reaching the sample cap did not freeze accumulated radiance.");
        pass("real DXR progressive samples converge on a GPU-selected neutral floor and stop at the sample cap");

        settings.globalIllumination.maxBounces = 1;
        const auto redDirect = advanceTo(256);
        const std::array<float, 3> red{.75f, .03f, .02f}, blue{.02f, .03f, .75f};
        std::copy(blue.begin(), blue.end(), assets.findMaterial(leftMaterial)->baseColor);
        const auto blueDirect = advanceTo(256);
        const auto directError = meanError(redDirect, blueDirect, mask);
        report["metrics"]["directOnlyWallChangeFloorMae"] = directError;
        require(directError < .0005, "Changing a wall colour unexpectedly changes direct-only neutral-floor lighting.");
        settings.globalIllumination.maxBounces = 4;
        const auto blueMulti = advanceTo(256);
        const auto redMean = meanColour(redMulti, mask), blueMean = meanColour(blueMulti, mask);
        const auto transfer = (redMean[0] - redMean[2]) - (blueMean[0] - blueMean[2]);
        report["metrics"]["redWallFloorMeanRgb"] = redMean;
        report["metrics"]["blueWallFloorMeanRgb"] = blueMean;
        report["metrics"]["diffuseRedBlueTransfer"] = transfer;
        report["metrics"]["indirectSpecularEnabled"] = false;
        savePixels(output / "red-wall-direct.bmp", redDirect, width, height);
        savePixels(output / "blue-wall-direct.bmp", blueDirect, width, height);
        savePixels(output / "blue-wall-indirect.bmp", blueMulti, width, height);
        require(transfer > .003,
            "Multi-bounce lighting did not transfer the wall's red/blue colour onto the neutral floor.");
        pass("wall colour affects neutral-floor diffuse indirect lighting while direct-only lighting stays unchanged");

        // Three shaded surfaces include secondary interreflection but stop
        // before Russian roulette. With only the first diffuse lobe enabled,
        // all three gains follow identical paths: a gain must be applied once,
        // not compounded at secondary surfaces. Lower exposure avoids clipping.
        const float gainOriginalExposure = settings.exposure;
        settings.exposure = .2f;
        settings.globalIllumination.maxBounces = 3;
        settings.globalIllumination.indirectDiffuseIntensity = 1.0f;
        const auto gainOne = advanceTo(256);
        const auto gainOneHistory = renderer.globalIlluminationStatus().historyRevision;
        settings.globalIllumination.indirectDiffuseIntensity = 3.0f;
        const auto gainLiveFirst = render();
        require(renderer.globalIlluminationStatus().historyRevision > gainOneHistory &&
            renderer.globalIlluminationStatus().accumulatedSamples == 16,
            "Progressive diffuse gain did not immediately reset accumulated history.");
        renderer.resetGlobalIllumination();
        require(changedPixels(gainLiveFirst, render(), 0) == 0,
            "Progressive gain change mixed old samples instead of producing a fresh image.");
        const auto gainThree = advanceTo(256);
        settings.globalIllumination.indirectDiffuseIntensity = 0.0f;
        const auto gainZero = advanceTo(256);
        settings.globalIllumination.indirectDiffuse = false;
        settings.globalIllumination.indirectDiffuseIntensity = 3.0f;
        const auto gainDisabled = advanceTo(256);
        require(changedPixels(gainZero, gainDisabled, 0) == 0,
            "Zero diffuse intensity differs from disabled indirect diffuse.");
        settings.globalIllumination.indirectDiffuseIntensity = 8.0f;
        require(changedPixels(gainDisabled, advanceTo(256), 0) == 0 &&
            settings.globalIllumination.indirectDiffuseIntensity == 8.0f,
            "Disabled diffuse gain changed direct lighting or lost the requested value.");
        const auto zeroRadiance = reconstructedRadianceMean(gainZero, mask);
        const auto oneRadiance = reconstructedRadianceMean(gainOne, mask);
        const auto threeRadiance = reconstructedRadianceMean(gainThree, mask);
        require(oneRadiance - zeroRadiance > .0005,
            "Diffuse gain fixture has no measurable indirect contribution.");
        const auto gainRatio = (threeRadiance - zeroRadiance) / (oneRadiance - zeroRadiance);
        require(gainRatio > 2.7 && gainRatio < 3.3,
            "Indirect diffuse gain is not approximately linear; it may affect direct light or compound per bounce.");
        report["metrics"]["diffuseGainApproxExposedRadianceRatio3To1"] = gainRatio;
        report["metrics"]["diffuseGainMeasurement"] =
            "Inverted unsaturated RGBA8 ACES/gamma, not raw HDR; tolerance accounts for quantization.";
        report["metrics"]["diffuseGainFloorMean1"] = meanColour(gainOne, mask);
        report["metrics"]["diffuseGainFloorMean3"] = meanColour(gainThree, mask);
        savePixels(output / "diffuse-gain-progressive-1.bmp", gainOne, width, height);
        savePixels(output / "diffuse-gain-progressive-3.bmp", gainThree, width, height);
        settings.globalIllumination.indirectDiffuse = true;
        settings.globalIllumination.indirectDiffuseIntensity = 1.0f;
        require(changedPixels(gainOne, advanceTo(256), 0) == 0,
            "Restoring diffuse intensity 1 did not restore the physical-reference image.");
        settings.exposure = gainOriginalExposure;
        settings.globalIllumination.maxBounces = 4;
        pass("progressive diffuse gain scales indirect light once, preserves direct light, resets live history and restores at one");

        // Separate GGX evidence uses a closer camera and a larger image so a
        // reviewer can inspect reflected wall edges and highlight spread. A
        // pixel difference alone cannot establish physically plausible blur.
        const auto diffuseSphere = *assets.findMaterial(sphereMaterial);
        require(renderer.resize(320, 240, error), error);
        settings.viewportWidth = 320; settings.viewportHeight = 240;
        settings.cameraDistance = 4.8f; settings.cameraTarget[1] = .7f; settings.cameraPitch = .22f;
        settings.hardwareRayTracingReflections = true;
        settings.globalIllumination.indirectSpecular = true;
        std::copy(red.begin(), red.end(), assets.findMaterial(leftMaterial)->baseColor);
        auto* metal = assets.findMaterial(sphereMaterial);
        metal->baseColor[0] = metal->baseColor[1] = metal->baseColor[2] = .88f;
        metal->metallic = 1;
        metal->roughness = .08f;
        const auto polished = advanceTo(256);
        savePixels(output / "ggx-metal-roughness-008.bmp", polished, 320, 240);
        settings.debugView = 2;
        const auto metalAlbedo = render();
        Mask metalGainMask(metalAlbedo.size() / 4);
        for (std::size_t pixel = 0; pixel < metalGainMask.size(); ++pixel) {
            const auto at = pixel * 4;
            metalGainMask[pixel] = metalAlbedo[at] >= 239 && metalAlbedo[at] <= 242 &&
                metalAlbedo[at] == metalAlbedo[at + 1] && metalAlbedo[at] == metalAlbedo[at + 2] ? 1 : 0;
        }
        metalGainMask = erodeMask(metalGainMask, 320, 240, 2);
        require(maskCount(metalGainMask) > 100, "Pure-metal gain isolation mask is empty.");
        settings.debugView = 0;
        settings.globalIllumination.indirectDiffuseIntensity = 3.0f;
        const auto polishedGainThree = advanceTo(256);
        require(meanError(polished, polishedGainThree, metalGainMask) == 0.0,
            "Diffuse gain changed pure-metal indirect specular reflections, including reflected diffuse surfaces.");
        report["metrics"]["diffuseGainMetalReceiverMae"] = meanError(polished, polishedGainThree, metalGainMask);
        settings.globalIllumination.indirectDiffuseIntensity = 1.0f;
        (void)advanceTo(256);
        const auto polishedHistory = renderer.globalIlluminationStatus().historyRevision;
        metal->roughness = .55f;
        const auto roughMetal = advanceTo(256);
        savePixels(output / "ggx-metal-roughness-055.bmp", roughMetal, 320, 240);
        const auto roughPixels = changedPixels(polished, roughMetal);
        report["metrics"]["roughGgxChangedPixels"] = roughPixels;
        require(roughPixels > 100 && renderer.globalIlluminationStatus().historyRevision > polishedHistory,
            "Metal roughness failed to reset history and change actual GGX transport.");
        metal->roughness = .08f;
        require(changedPixels(polished, advanceTo(256), 0) == 0,
            "Restoring metal roughness did not restore the converged GPU image.");
        *assets.findMaterial(sphereMaterial) = diffuseSphere;
        std::copy(blue.begin(), blue.end(), assets.findMaterial(leftMaterial)->baseColor);
        settings.hardwareRayTracingReflections = false;
        settings.globalIllumination.indirectSpecular = false;
        settings.cameraDistance = 7; settings.cameraTarget[1] = 1; settings.cameraPitch = .3f;
        require(renderer.resize(width, height, error), error);
        settings.viewportWidth = width; settings.viewportHeight = height;
        require(changedPixels(blueMulti, advanceTo(256), 0) == 0,
            "Restoring the diffuse fixture did not restore its converged image.");
        report["visualReview"] = {"ggx-metal-roughness-008.bmp", "ggx-metal-roughness-055.bmp"};
        pass("GGX metal roughness changes converged GPU pixels and restores; reflection-spread images saved for visual review");

        // Exposure only resolves the accumulated HDR history; it must not cause
        // another stochastic lighting estimate or lose a converged image.
        const auto exposureHistory = renderer.globalIlluminationStatus();
        settings.exposure = .5f;
        const auto darker = render();
        require(renderer.globalIlluminationStatus().historyRevision == exposureHistory.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == exposureHistory.accumulatedSamples &&
            changedPixels(blueMulti, darker) > 100, "Exposure changed history or failed to update the actual output.");
        settings.exposure = 1;
        require(changedPixels(blueMulti, render(), 0) == 0, "Restoring exposure did not restore the converged image.");
        settings.globalIllumination.targetSamples = 320;
        (void)render();
        require(renderer.globalIlluminationStatus().historyRevision == exposureHistory.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == 272,
            "Increasing target samples discarded converged history.");
        settings.globalIllumination.samplesPerFrame = 8;
        (void)render();
        require(renderer.globalIlluminationStatus().historyRevision == exposureHistory.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == 280,
            "Changing samples per frame discarded existing history.");
        settings.globalIllumination.targetSamples = 16;
        (void)render();
        require(renderer.globalIlluminationStatus().historyRevision > exposureHistory.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == 8,
            "Lowering the target below accumulated samples did not start a bounded new history.");
        pass("exposure preserves radiance, increased sample budgets continue history, lower caps restart safely");

        std::copy(red.begin(), red.end(), assets.findMaterial(leftMaterial)->baseColor);
        settings.globalIllumination.targetSamples = 8;
        settings.globalIllumination.samplesPerFrame = 1;
        (void)advanceTo(8);
        const auto expectReset = [&](const char* label, auto change, const assets::MaterialAsset* preview = nullptr) {
            const auto before = renderer.globalIlluminationStatus().historyRevision;
            change();
            const auto image = render(preview);
            const auto status = renderer.globalIlluminationStatus();
            require(status.historyRevision > before && status.accumulatedSamples == 1,
                std::string(label) + " failed to invalidate stale radiance.");
            report["metrics"]["historyReset"][label] = status.historyRevision;
            return image;
        };
        const auto originalYaw = settings.cameraYaw;
        (void)expectReset("camera", [&] { settings.cameraYaw += .12f; });
        (void)expectReset("camera restore", [&] { settings.cameraYaw = originalYaw; });
        (void)expectReset("light", [&] { settings.lightIntensity *= .7f; });
        (void)expectReset("light restore", [&] { settings.lightIntensity = 5; });
        (void)expectReset("transform", [&] { world.findActor(sphere)->transform.position[0] = .3f; });
        (void)expectReset("transform restore", [&] { world.findActor(sphere)->transform.position[0] = 0; });
        const auto committed = *assets.findMaterial(floorMaterial);
        const auto committedImage = advanceTo(8);
        auto preview = committed;
        preview.baseColor[0] = .2f; preview.baseColor[1] = .75f; preview.baseColor[2] = .3f;
        (void)expectReset("material draft", [] {}, &preview);
        require(assets.findMaterial(floorMaterial)->baseColor[0] == committed.baseColor[0] &&
            assets.findMaterial(floorMaterial)->baseColor[1] == committed.baseColor[1], "GI preview mutated the committed material.");
        (void)expectReset("discard material draft", [] {});
        require(changedPixels(committedImage, advanceTo(8), 0) == 0,
            "Discarding the preview did not recover the same sampled GPU image.");
        (void)expectReset("visibility", [&] { world.findActor(sphere)->visible = false; });
        (void)expectReset("visibility restore", [&] { world.findActor(sphere)->visible = true; });
        const auto beforePreview = renderer.globalIlluminationStatus();
        require(renderer.renderMaterialPreview(committed, 64, error), error);
        const auto afterPreview = renderer.globalIlluminationStatus();
        require(afterPreview.accumulatedSamples == beforePreview.accumulatedSamples &&
            afterPreview.historyRevision == beforePreview.historyRevision && afterPreview.effective == beforePreview.effective,
            "Tool preview consumed or replaced main-scene GI history.");
        (void)render();
        require(renderer.globalIlluminationStatus().historyRevision == beforePreview.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == beforePreview.accumulatedSamples + 1,
            "Main scene did not continue its history after a tool preview.");
        pass("camera, light, geometry, material draft/discard and visibility reset; offscreen previews preserve main history");

        settings.globalIllumination.samplesPerFrame = 16;
        settings.globalIllumination.targetSamples = 16;
        settings.path = renderer::RenderPath::Forward;
        renderer.resetGlobalIllumination();
        const auto forward = advanceTo(16);
        settings.path = renderer::RenderPath::Deferred;
        renderer.resetGlobalIllumination();
        const auto deferred = advanceTo(16);
        require(changedPixels(forward, deferred, 0) == 0, "Forward/Deferred changed the same-seed path tracing result.");
        settings.globalIllumination.method = Method::Disabled;
        (void)render();
        require(renderer.globalIlluminationStatus().effective == Method::Disabled &&
            renderer.globalIlluminationStatus().accumulatedSamples == 0 && renderer.hardwareRayTracingActive(),
            "Disabling GI did not return to the hardware preview.");
        settings.globalIllumination.method = Method::PathTracing;
        settings.hardwareRayTracing = false;
        const auto pausedDispatches = renderer.hardwareRayTracingDispatchCount();
        (void)render();
        require(renderer.globalIlluminationStatus().requested == Method::PathTracing &&
            renderer.globalIlluminationStatus().effective == Method::Disabled &&
            !renderer.globalIlluminationStatus().reason.empty() &&
            renderer.hardwareRayTracingDispatchCount() == pausedDispatches,
            "Disabled hardware did not retain the GI request and explain its inactive state.");
        settings.hardwareRayTracing = true;
        settings.globalIllumination.samplesPerFrame = 1;
        (void)render();
        require(renderer.globalIlluminationStatus().effective == Method::PathTracing &&
            renderer.globalIlluminationStatus().accumulatedSamples == 1 &&
            renderer.hardwareRayTracingDispatchCount() > pausedDispatches,
            "Re-enabling hardware did not start actual path tracing from fresh history.");
        const auto beforeResize = renderer.globalIlluminationStatus().historyRevision;
        require(renderer.resize(192, 128, error), error);
        settings.viewportWidth = 192; settings.viewportHeight = 128;
        (void)render();
        require(renderer.globalIlluminationStatus().historyRevision > beforeResize &&
            renderer.globalIlluminationStatus().accumulatedSamples == 1, "Resize retained incompatible GI history.");
        pass("Forward/Deferred agree; GI/hardware switches and resize retain requests and restart compatible history");

        settings.globalIllumination.targetSamples = 16;
        settings.globalIllumination.samplesPerFrame = 16;
        renderer.resetGlobalIllumination();
        const auto beforeShader = advanceTo(16);
        const auto shaderHistory = renderer.globalIlluminationStatus().historyRevision;
        auto changedSource = oldSource;
        const auto insertion = changedSource.rfind("return material;");
        require(insertion != std::string::npos, "Test material source has no return contract.");
        changedSource.insert(insertion, "material.albedo *= float3(0.3, 0.8, 0.95);\n    ");
        const auto shaderRevision = renderer.shaderRevision();
        require(renderer.applyShaderSource(changedSource, error), error);
        const auto changed = advanceTo(16);
        require(renderer.shaderRevision() == shaderRevision + 1 &&
            renderer.globalIlluminationStatus().historyRevision > shaderHistory &&
            changedPixels(beforeShader, changed) > 100, "Successful shader update failed to reset history and change the GPU output.");
        const auto workingHistory = renderer.globalIlluminationStatus();
        const auto workingShaderRevision = renderer.shaderRevision();
        const bool invalidApplied = renderer.applyShaderSource(changedSource +
            "\n#ifdef RAE_HARDWARE_RAYTRACING\n#error Intentional GI candidate failure\n#endif\n", error);
        require(!invalidApplied && !error.empty(), "Invalid GI candidate was accepted.");
        require(renderer.shaderRevision() == workingShaderRevision && renderer.shaderSource() == changedSource &&
            changedPixels(changed, render(), 0) == 0 &&
            renderer.globalIlluminationStatus().historyRevision == workingHistory.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == workingHistory.accumulatedSamples,
            "Failed shader candidate changed source, converged image or history.");
        require(renderer.applyShaderSource(oldSource, error), error);
        require(changedPixels(beforeShader, advanceTo(16), 0) == 0,
            "Repairing the shader did not restore the same-seed converged image.");
        pass("valid shader changes reset progressive lighting; invalid hardware candidates preserve source, history and pixels");

        // Realtime is a separate consumer contract: an indirect-light buffer is
        // combined with the selected raster path's direct light. It keeps
        // sampling after its bounded history fills, rather than freezing a
        // complete progressive camera image.
        require(renderer.resize(width, height, error), error);
        settings.viewportWidth = width; settings.viewportHeight = height;
        settings.cameraYaw = .35f; settings.cameraPitch = .3f; settings.cameraDistance = 7;
        settings.cameraTarget[1] = 1;
        settings.exposure = 1; settings.lightIntensity = 5;
        settings.path = renderer::RenderPath::Deferred;
        settings.hardwareRayTracingReflections = false;
        settings.globalIllumination.mode = Mode::Realtime;
        settings.globalIllumination.method = Method::PathTracing;
        settings.globalIllumination.indirectDiffuse = true;
        settings.globalIllumination.indirectSpecular = false;
        settings.globalIllumination.samplesPerFrame = 16;
        settings.globalIllumination.targetSamples = 256;
        settings.globalIllumination.maxBounces = 4;
        std::copy(red.begin(), red.end(), assets.findMaterial(leftMaterial)->baseColor);
        const auto realtimeFrames = [&](std::uint32_t frames, bool reset = false,
                                         const assets::MaterialAsset* draft = nullptr) {
            require(frames > 0, "Realtime fixture requires at least one rendered frame.");
            if (reset) renderer.resetGlobalIllumination();
            Pixels image;
            for (std::uint32_t frame = 0; frame < frames; ++frame) image = render(draft);
            if (settings.globalIllumination.indirectDiffuse || settings.globalIllumination.indirectSpecular)
                require(renderer.globalIlluminationStatus().effective == Method::PathTracing &&
                    renderer.globalIlluminationStatus().requestedMode == Mode::Realtime &&
                    renderer.globalIlluminationStatus().effectiveMode == Mode::Realtime,
                    "Realtime transport became unavailable: " + renderer.globalIlluminationStatus().reason);
            return image;
        };
        const auto realtimeRed = realtimeFrames(16, true);
        std::copy(blue.begin(), blue.end(), assets.findMaterial(leftMaterial)->baseColor);
        const auto realtimeBlue = realtimeFrames(16, true);
        const auto realtimeRedMean = meanColour(realtimeRed, mask);
        const auto realtimeBlueMean = meanColour(realtimeBlue, mask);
        const auto realtimeTransfer = (realtimeRedMean[0] - realtimeRedMean[2]) -
            (realtimeBlueMean[0] - realtimeBlueMean[2]);
        report["metrics"]["realtimeRedWallFloorMeanRgb"] = realtimeRedMean;
        report["metrics"]["realtimeBlueWallFloorMeanRgb"] = realtimeBlueMean;
        report["metrics"]["realtimeDiffuseRedBlueTransfer"] = realtimeTransfer;
        savePixels(output / "realtime-red-wall.bmp", realtimeRed, width, height);
        savePixels(output / "realtime-blue-wall.bmp", realtimeBlue, width, height);
        require(realtimeTransfer > .002,
            "Realtime diffuse transport did not transfer wall colour to the GPU-selected neutral floor.");

        const auto realtimeGainHistory = renderer.globalIlluminationStatus().historyRevision;
        settings.globalIllumination.indirectDiffuseIntensity = 3.0f;
        const auto realtimeGainFirst = render();
        require(renderer.globalIlluminationStatus().historyRevision > realtimeGainHistory &&
            renderer.globalIlluminationStatus().accumulatedSamples == 16,
            "Realtime diffuse gain did not invalidate its previous indirect-light history immediately.");
        renderer.resetGlobalIllumination();
        require(changedPixels(realtimeGainFirst, render(), 0) == 0,
            "Realtime gain change blended the old gain into the fresh first frame.");
        const auto realtimeGainThree = realtimeFrames(15);
        const auto realtimeGainEffect = meanError(realtimeBlue, realtimeGainThree, mask);
        const auto realtimeGainMean = meanColour(realtimeGainThree, mask);
        require(realtimeGainEffect > .005 && realtimeGainMean[2] > realtimeBlueMean[2] + .005,
            "Realtime diffuse gain failed to strengthen the blue donor's indirect contribution on the neutral floor.");
        savePixels(output / "diffuse-gain-realtime-1.bmp", realtimeBlue, width, height);
        savePixels(output / "diffuse-gain-realtime-3.bmp", realtimeGainThree, width, height);
        report["metrics"]["realtimeDiffuseGainFloorMae"] = realtimeGainEffect;
        report["metrics"]["realtimeDiffuseGainFloorMean3"] = realtimeGainMean;
        settings.globalIllumination.indirectDiffuseIntensity = 0.0f;
        const auto realtimeGainZero = realtimeFrames(16, true);
        settings.globalIllumination.indirectDiffuse = false;
        settings.globalIllumination.indirectDiffuseIntensity = 3.0f;
        require(changedPixels(realtimeGainZero, realtimeFrames(16, true), 0) == 0,
            "Realtime zero diffuse gain does not match the disabled contribution.");
        settings.globalIllumination.indirectDiffuseIntensity = 8.0f;
        require(changedPixels(realtimeGainZero, realtimeFrames(16, true), 0) == 0 &&
            settings.globalIllumination.indirectDiffuseIntensity == 8.0f,
            "Realtime disabled diffuse gain affects direct lighting or loses its authored setting.");
        settings.globalIllumination.indirectDiffuse = true;
        settings.globalIllumination.indirectDiffuseIntensity = 1.0f;
        require(changedPixels(realtimeBlue, realtimeFrames(16, true), 0) == 0,
            "Realtime diffuse gain did not restore its same-seed reference at one.");
        pass("realtime diffuse gain updates visible transport, starts fresh history, matches disabled at zero and restores at one");

        settings.globalIllumination.indirectDiffuse = false;
        const auto realtimeBlueDirect = realtimeFrames(16, true);
        std::copy(red.begin(), red.end(), assets.findMaterial(leftMaterial)->baseColor);
        const auto realtimeRedDirect = realtimeFrames(16, true);
        const auto realtimeDirectError = meanError(realtimeBlueDirect, realtimeRedDirect, mask);
        const auto realtimeDiffuseEffect = meanError(realtimeBlue, realtimeBlueDirect, mask);
        report["metrics"]["realtimeDirectWallChangeFloorMae"] = realtimeDirectError;
        report["metrics"]["realtimeDiffuseContributionFloorMae"] = realtimeDiffuseEffect;
        require(realtimeDirectError < .0005 && realtimeDiffuseEffect > .001,
            "Realtime diffuse contribution switch failed to isolate wall-colour transport from direct light.");
        require(visiblePixels(realtimeRedDirect) > 100,
            "Disabling both indirect contributions removed the raster path's direct lighting.");
        settings.lightIntensity = 0;
        const auto realtimeNoLight = realtimeFrames(1);
        report["metrics"]["realtimeBothContributionsOffNoLightVisiblePixels"] = visiblePixels(realtimeNoLight);
        require(visiblePixels(realtimeNoLight) == 0,
            "Disabling both GI contributions fell back to local ambient/environment lighting.");
        settings.lightIntensity = 5;
        settings.globalIllumination.indirectDiffuse = true;
        (void)realtimeFrames(16, true);
        pass("realtime neutral-floor colour transfer follows indirect diffuse; both contributions off preserve direct light without ambient fallback");

        // Continue from a full 256-sample window. New estimates must still
        // arrive while the history count stays bounded and the camera is still.
        const auto fullRealtimeStatus = renderer.globalIlluminationStatus();
        const auto fullRealtimeImage = readScene(renderer);
        const auto realtimeDispatches = renderer.hardwareRayTracingDispatchCount();
        const auto rollingRealtime = realtimeFrames(4);
        const auto rollingStatus = renderer.globalIlluminationStatus();
        const auto rollingPixels = changedPixels(fullRealtimeImage, rollingRealtime, 0);
        report["metrics"]["realtimeRollingChangedPixels"] = rollingPixels;
        require(fullRealtimeStatus.accumulatedSamples == 256 && rollingStatus.accumulatedSamples == 256 &&
            rollingStatus.historyRevision == fullRealtimeStatus.historyRevision &&
            renderer.hardwareRayTracingDispatchCount() >= realtimeDispatches + 4 && rollingPixels > 8,
            "Realtime GI stopped producing new samples/images after filling its history window.");
        savePixels(output / "realtime-rolling-history.bmp", rollingRealtime, width, height);
        pass("realtime continues real dispatches and GPU image updates after its bounded history reaches the cap");
        settings.exposure = .5f;
        const auto realtimeDarker = render();
        require(renderer.globalIlluminationStatus().historyRevision == rollingStatus.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == 256 &&
            changedPixels(rollingRealtime, realtimeDarker) > 100,
            "Realtime exposure editing reset radiance history or failed to change the GPU output.");
        settings.exposure = 1;
        (void)render();
        require(renderer.globalIlluminationStatus().historyRevision == rollingStatus.historyRevision,
            "Restoring realtime exposure invalidated indirect history.");
        pass("realtime exposure updates the final image while continuing the existing indirect history");

        // A primary metal surface has no diffuse lobe. Its indirect-specular
        // switch can therefore be checked without confusing diffuse colour
        // transfer with reflections or the legacy hardware preview checkbox.
        const auto realtimeDiffuseSphere = *assets.findMaterial(sphereMaterial);
        require(renderer.resize(320, 240, error), error);
        settings.viewportWidth = 320; settings.viewportHeight = 240;
        settings.cameraDistance = 4.8f; settings.cameraTarget[1] = .7f; settings.cameraPitch = .22f;
        auto* realtimeMetal = assets.findMaterial(sphereMaterial);
        realtimeMetal->metallic = 1; realtimeMetal->roughness = .12f;
        realtimeMetal->baseColor[0] = realtimeMetal->baseColor[1] = realtimeMetal->baseColor[2] = .88f;
        settings.globalIllumination.indirectDiffuse = false;
        settings.globalIllumination.indirectSpecular = true;
        settings.hardwareRayTracingReflections = false;
        const auto realtimeSpecular = realtimeFrames(16, true);
        savePixels(output / "realtime-indirect-specular-on.bmp", realtimeSpecular, 320, 240);
        settings.hardwareRayTracingReflections = true;
        const auto realtimeLegacySwitch = realtimeFrames(16, true);
        require(changedPixels(realtimeSpecular, realtimeLegacySwitch, 0) == 0,
            "Legacy preview reflection setting unexpectedly controls realtime GI specular transport.");
        settings.globalIllumination.indirectSpecular = false;
        const auto realtimeSpecularOff = realtimeFrames(16, true);
        const auto realtimeSpecularPixels = changedPixels(realtimeSpecular, realtimeSpecularOff);
        report["metrics"]["realtimeIndirectSpecularChangedPixels"] = realtimeSpecularPixels;
        require(realtimeSpecularPixels > 100,
            "Disabling GI indirect specular did not remove indirect reflections from the metal fixture.");
        savePixels(output / "realtime-indirect-specular-off.bmp", realtimeSpecularOff, 320, 240);
        settings.globalIllumination.indirectSpecular = true;
        require(changedPixels(realtimeSpecular, realtimeFrames(16, true), 0) == 0,
            "Restoring indirect specular did not restore its same-seed realtime image.");
        *assets.findMaterial(sphereMaterial) = realtimeDiffuseSphere;
        settings.hardwareRayTracingReflections = false;
        settings.globalIllumination.indirectDiffuse = true;
        settings.globalIllumination.indirectSpecular = false;
        settings.cameraDistance = 7; settings.cameraTarget[1] = 1; settings.cameraPitch = .3f;
        require(renderer.resize(width, height, error), error);
        settings.viewportWidth = width; settings.viewportHeight = height;
        pass("realtime GI indirect specular controls metal transport independently of diffuse and the legacy reflection switch");

        settings.globalIllumination.samplesPerFrame = 2;
        settings.globalIllumination.targetSamples = 16;
        (void)realtimeFrames(8, true);
        const auto realtimeFreshAfter = [&](const char* name, auto change,
                                             const assets::MaterialAsset* draft = nullptr) {
            const auto before = renderer.globalIlluminationStatus().historyRevision;
            change();
            const auto moved = render(draft);
            const auto automatic = renderer.globalIlluminationStatus();
            require(automatic.historyRevision > before && automatic.accumulatedSamples == 2,
                std::string("Realtime ") + name + " did not clear obsolete samples on its first frame.");
            renderer.resetGlobalIllumination();
            const auto clean = render(draft);
            require(changedPixels(moved, clean, 0) == 0,
                std::string("Realtime ") + name + " blended old history into the changed scene.");
            report["metrics"]["realtimeFreshHistory"][name] = automatic.historyRevision;
            return moved;
        };
        Pixels movingCamera;
        for (int step = 1; step <= 3; ++step)
            movingCamera = realtimeFreshAfter(("camera step " + std::to_string(step)).c_str(), [&] {
                settings.cameraYaw = .35f + .06f * static_cast<float>(step);
            });
        savePixels(output / "realtime-camera-moving-first-frame.bmp", movingCamera, width, height);
        const auto stoppedCamera = renderer.globalIlluminationStatus();
        (void)render();
        require(renderer.globalIlluminationStatus().historyRevision == stoppedCamera.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == 4,
            "Realtime camera history failed to continue when motion stopped.");
        (void)realtimeFreshAfter("camera restore", [&] { settings.cameraYaw = .35f; });
        Pixels movingObject;
        for (int step = 1; step <= 3; ++step)
            movingObject = realtimeFreshAfter(("object step " + std::to_string(step)).c_str(), [&] {
                world.findActor(sphere)->transform.position[0] = .15f * static_cast<float>(step);
            });
        savePixels(output / "realtime-object-moving-first-frame.bmp", movingObject, width, height);
        (void)realtimeFreshAfter("object restore", [&] { world.findActor(sphere)->transform.position[0] = 0; });
        const auto normalLighting = realtimeFrames(8, true);
        const auto dimLighting = realtimeFreshAfter("light change", [&] { settings.lightIntensity = 1.5f; });
        require(changedPixels(normalLighting, dimLighting) > 100, "Realtime light editing failed to update actual scene pixels.");
        (void)realtimeFreshAfter("light restore", [&] { settings.lightIntensity = 5; });
        const auto realtimeCommitted = *assets.findMaterial(floorMaterial);
        auto realtimeDraft = realtimeCommitted;
        realtimeDraft.baseColor[0] = .12f; realtimeDraft.baseColor[1] = .8f; realtimeDraft.baseColor[2] = .2f;
        const auto beforeRealtimeDraft = realtimeFrames(8, true);
        const auto realtimeDraftImage = realtimeFreshAfter("material draft", [] {}, &realtimeDraft);
        require(changedPixels(beforeRealtimeDraft, realtimeDraftImage) > 100 &&
            assets.findMaterial(floorMaterial)->baseColor[0] == realtimeCommitted.baseColor[0],
            "Realtime material preview did not update GPU pixels or modified the committed asset.");
        (void)realtimeFreshAfter("discard material draft", [] {});
        (void)realtimeFreshAfter("hide object", [&] { world.findActor(sphere)->visible = false; });
        (void)realtimeFreshAfter("show object", [&] { world.findActor(sphere)->visible = true; });
        (void)realtimeFreshAfter("indirect specular enabled", [&] { settings.globalIllumination.indirectSpecular = true; });
        (void)realtimeFreshAfter("indirect diffuse disabled", [&] { settings.globalIllumination.indirectDiffuse = false; });
        (void)realtimeFreshAfter("indirect diffuse restored", [&] { settings.globalIllumination.indirectDiffuse = true; });
        (void)realtimeFreshAfter("indirect specular disabled", [&] { settings.globalIllumination.indirectSpecular = false; });
        (void)realtimeFreshAfter("bounce depth", [&] { settings.globalIllumination.maxBounces = 1; });
        (void)realtimeFreshAfter("bounce depth restore", [&] { settings.globalIllumination.maxBounces = 4; });
        pass("realtime camera/object motion, stopped motion, lighting, material preview/discard and visibility produce fresh first-frame images without old history");

        // Debug data and tool previews are separate consumers. Neither is a
        // radiance sample, and neither may corrupt the main camera's history.
        (void)realtimeFrames(3, true);
        const auto beforeRealtimeDebug = renderer.globalIlluminationStatus();
        settings.debugView = 3;
        const auto realtimeNormals = render();
        require(renderer.globalIlluminationStatus().accumulatedSamples == beforeRealtimeDebug.accumulatedSamples &&
            renderer.globalIlluminationStatus().historyRevision == beforeRealtimeDebug.historyRevision,
            "Realtime debug output consumed or replaced radiance history.");
        settings.debugView = 0;
        (void)render();
        require(renderer.globalIlluminationStatus().accumulatedSamples == beforeRealtimeDebug.accumulatedSamples + 2 &&
            renderer.globalIlluminationStatus().historyRevision == beforeRealtimeDebug.historyRevision,
            "Returning from realtime debug did not resume the main history.");
        const auto beforeRealtimeTool = renderer.globalIlluminationStatus();
        require(renderer.renderMaterialPreview(realtimeCommitted, 64, error), error);
        require(renderer.globalIlluminationStatus().accumulatedSamples == beforeRealtimeTool.accumulatedSamples &&
            renderer.globalIlluminationStatus().historyRevision == beforeRealtimeTool.historyRevision,
            "Tool preview changed realtime main-scene samples.");
        (void)render();
        require(renderer.globalIlluminationStatus().accumulatedSamples == beforeRealtimeTool.accumulatedSamples + 2 &&
            renderer.globalIlluminationStatus().historyRevision == beforeRealtimeTool.historyRevision,
            "Realtime history failed to continue after the tool preview.");
        settings.debugView = 3;
        settings.globalIllumination.indirectDiffuse = false;
        require(changedPixels(realtimeNormals, render(), 0) == 0,
            "GI contribution toggles contaminated the world-normal debug image.");
        settings.debugView = 0;
        settings.globalIllumination.indirectDiffuse = true;
        pass("realtime debug images and offscreen previews remain isolated from radiance history and lighting contributions");

        settings.globalIllumination.samplesPerFrame = 16;
        settings.globalIllumination.targetSamples = 64;
        for (const auto path : {renderer::RenderPath::Forward, renderer::RenderPath::Deferred}) {
            settings.path = path;
            settings.globalIllumination.indirectDiffuse = true;
            const auto withIndirect = realtimeFrames(4, true);
            settings.globalIllumination.indirectDiffuse = false;
            const auto directOnly = realtimeFrames(4, true);
            const auto pathError = meanError(withIndirect, directOnly, mask);
            const auto pathName = path == renderer::RenderPath::Forward ? "forward" : "deferred";
            report["metrics"][std::string("realtimeRasterConsumerFloorMae_") + pathName] = pathError;
            require(pathError > .001, std::string("The ") + pathName + " path did not consume actual realtime indirect lighting.");
            savePixels(output / (std::string("realtime-") + pathName + "-gi.bmp"), withIndirect, width, height);
            savePixels(output / (std::string("realtime-") + pathName + "-direct.bmp"), directOnly, width, height);
        }
        settings.path = renderer::RenderPath::Deferred;
        settings.globalIllumination.indirectDiffuse = true;
        settings.globalIllumination.samplesPerFrame = 2;
        settings.globalIllumination.targetSamples = 16;
        (void)realtimeFrames(8, true);
        const auto beforeModeChange = renderer.globalIlluminationStatus().historyRevision;
        settings.globalIllumination.mode = Mode::Progressive;
        (void)render();
        require(renderer.globalIlluminationStatus().historyRevision > beforeModeChange &&
            renderer.globalIlluminationStatus().accumulatedSamples == 2,
            "Changing realtime to progressive mode reused incompatible history.");
        const auto progressiveRoundtrip = advanceTo(16);
        require(changedPixels(progressiveRoundtrip, render(), 0) == 0,
            "Progressive mode did not stop at its sample cap after a realtime roundtrip.");
        const auto beforeRealtimeReturn = renderer.globalIlluminationStatus().historyRevision;
        settings.globalIllumination.mode = Mode::Realtime;
        const auto realtimeRoundtrip = render();
        require(renderer.globalIlluminationStatus().historyRevision > beforeRealtimeReturn &&
            renderer.globalIlluminationStatus().accumulatedSamples == 2,
            "Returning to realtime mode reused a progressive camera image as indirect history.");
        renderer.resetGlobalIllumination();
        require(changedPixels(realtimeRoundtrip, render(), 0) == 0,
            "Realtime mode roundtrip produced a stale first-frame image.");
        pass("Forward and Deferred each consume realtime indirect light; realtime/progressive roundtrips reset incompatible histories");

        const auto beforeRealtimeResize = renderer.globalIlluminationStatus().historyRevision;
        require(renderer.resize(192, 128, error), error);
        settings.viewportWidth = 192; settings.viewportHeight = 128;
        const auto resizedRealtime = render();
        require(renderer.globalIlluminationStatus().historyRevision > beforeRealtimeResize &&
            renderer.globalIlluminationStatus().accumulatedSamples == 2,
            "Realtime resize retained an incompatible indirect-light image.");
        renderer.resetGlobalIllumination();
        require(changedPixels(resizedRealtime, render(), 0) == 0,
            "Resized realtime output contains radiance from the old image dimensions.");
        const auto realtimeBeforeShader = realtimeFrames(8, true);
        const auto realtimeShaderHistory = renderer.globalIlluminationStatus().historyRevision;
        require(renderer.applyShaderSource(changedSource, error), error);
        const auto realtimeChangedShader = render();
        require(renderer.globalIlluminationStatus().historyRevision > realtimeShaderHistory &&
            renderer.globalIlluminationStatus().accumulatedSamples == 2 &&
            changedPixels(realtimeBeforeShader, realtimeChangedShader) > 100,
            "Realtime shader update failed to discard stale indirect lighting and update actual pixels.");
        renderer.resetGlobalIllumination();
        require(changedPixels(realtimeChangedShader, render(), 0) == 0,
            "Realtime shader replacement blended the old shader's indirect-light history.");
        const auto realtimeWorkingHistory = renderer.globalIlluminationStatus();
        const auto realtimeWorkingRevision = renderer.shaderRevision();
        const bool invalidRealtimeApplied = renderer.applyShaderSource(changedSource +
            "\n#ifdef RAE_HARDWARE_RAYTRACING\n#error Intentional realtime GI candidate failure\n#endif\n", error);
        require(!invalidRealtimeApplied && !error.empty() && renderer.shaderRevision() == realtimeWorkingRevision &&
            renderer.shaderSource() == changedSource &&
            renderer.globalIlluminationStatus().historyRevision == realtimeWorkingHistory.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == realtimeWorkingHistory.accumulatedSamples,
            "Invalid realtime shader candidate changed active source or history.");
        (void)render();
        require(renderer.globalIlluminationStatus().historyRevision == realtimeWorkingHistory.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == 4,
            "Realtime history did not continue after a rejected shader candidate.");
        require(renderer.applyShaderSource(oldSource, error), error);
        (void)render();
        require(renderer.globalIlluminationStatus().historyRevision > realtimeWorkingHistory.historyRevision &&
            renderer.globalIlluminationStatus().accumulatedSamples == 2,
            "Repairing the realtime shader did not start compatible indirect history.");
        pass("realtime resize and valid shader updates start clean GPU history; failed candidates leave the active shader and history running");

        const auto boundarySettings = settings;
        const auto boundaryWidth = renderer.sceneTextureWidth(), boundaryHeight = renderer.sceneTextureHeight();
        require(renderer.resize(width, height, error), error);
        settings.viewportX = settings.viewportY = 0;
        settings.viewportWidth = width; settings.viewportHeight = height;
        settings.globalIllumination.samplesPerFrame = 16;
        settings.globalIllumination.targetSamples = 1;
        renderer.resetGlobalIllumination();
        const auto oneSampleDispatches = renderer.hardwareRayTracingDispatchCount();
        std::array<Pixels, 3> requestedBatch16;
        std::uint64_t oneSampleHistory = 0;
        for (std::size_t frame = 0; frame < requestedBatch16.size(); ++frame) {
            requestedBatch16[frame] = render();
            const auto status = renderer.globalIlluminationStatus();
            require(status.effective == Method::PathTracing && status.effectiveMode == Mode::Realtime &&
                status.accumulatedSamples == 1 && (frame == 0 || status.historyRevision == oneSampleHistory),
                "Realtime SPF=16/target=1 failed to maintain a bounded one-sample history.");
            oneSampleHistory = status.historyRevision;
        }
        const auto oneSampleChanged = changedPixels(requestedBatch16.front(), requestedBatch16.back(), 0);
        report["metrics"]["realtimeOneSampleWindowChangedPixels"] = oneSampleChanged;
        require(renderer.hardwareRayTracingDispatchCount() >= oneSampleDispatches + requestedBatch16.size() && oneSampleChanged > 8,
            "Realtime one-sample history stopped dispatching or updating its image.");
        // With a one-sample window a requested batch of sixteen must behave
        // exactly like a batch of one, including its deterministic sequence.
        settings.globalIllumination.samplesPerFrame = 1;
        renderer.resetGlobalIllumination();
        for (std::size_t frame = 0; frame < requestedBatch16.size(); ++frame)
            require(changedPixels(requestedBatch16[frame], render(), 0) == 0 &&
                renderer.globalIlluminationStatus().accumulatedSamples == 1,
                "A batch larger than the realtime history window changed its sample weighting or sequence.");
        settings.globalIllumination.samplesPerFrame = 16;
        const auto beforeOneSampleMotion = renderer.globalIlluminationStatus().historyRevision;
        const auto boundaryYaw = settings.cameraYaw;
        settings.cameraYaw += .08f;
        const auto oneSampleMotion = render();
        require(renderer.globalIlluminationStatus().historyRevision > beforeOneSampleMotion &&
            renderer.globalIlluminationStatus().accumulatedSamples == 1,
            "Motion did not reset a realtime one-sample history with a larger requested batch.");
        renderer.resetGlobalIllumination();
        require(changedPixels(oneSampleMotion, render(), 0) == 0,
            "Realtime one-sample motion blended old history instead of producing its fresh same-seed image.");
        settings.cameraYaw = boundaryYaw;
        savePixels(output / "realtime-one-sample-window.bmp", requestedBatch16.back(), width, height);
        pass("realtime SPF larger than a one-sample target stays bounded, continues new samples and resets motion without invalid weights");

        // Compare actual scene readbacks, cropped using the texture's queried
        // dimensions rather than assuming that the viewport owns the texture.
        // Keeping Grid disabled removes resolution-dependent material footprints
        // from this test; geometry, direct light and GI must otherwise align.
        require(std::all_of(assets.materials.begin(), assets.materials.end(), [](const auto& material) { return !material.grid; }),
            "Viewport alignment fixture must not contain pixel-footprint grid shading.");
        constexpr std::uint32_t largerWidth = 257, largerHeight = 193, offsetX = 37, offsetY = 29;
        settings.globalIllumination.samplesPerFrame = 16;
        settings.globalIllumination.targetSamples = 64;
        for (const auto path : {renderer::RenderPath::Forward, renderer::RenderPath::Deferred}) {
            const auto pathName = path == renderer::RenderPath::Forward ? "forward" : "deferred";
            settings.path = path;
            settings.viewportX = settings.viewportY = 0;
            settings.viewportWidth = width; settings.viewportHeight = height;
            require(renderer.resize(width, height, error), error);
            (void)realtimeFrames(4, true);
            const auto origin = readSceneRegion(renderer, 0, 0, width, height);
            require(renderer.resize(largerWidth, largerHeight, error), error);
            (void)realtimeFrames(4, true);
            const auto largerOrigin = readSceneRegion(renderer, 0, 0, width, height);
            settings.viewportX = offsetX; settings.viewportY = offsetY;
            (void)realtimeFrames(4, true);
            const auto offset = readSceneRegion(renderer, offsetX, offsetY, width, height);
            const auto largerOriginChanges = changedPixels(origin, largerOrigin, 0);
            const auto offsetChanges = changedPixels(largerOrigin, offset, 0);
            report["metrics"][std::string("realtimeLargerTargetOriginChangedPixels_") + pathName] = largerOriginChanges;
            report["metrics"][std::string("realtimeViewportOffsetChangedPixels_") + pathName] = offsetChanges;
            savePixels(output / (std::string("realtime-viewport-origin-") + pathName + ".bmp"), origin, width, height);
            savePixels(output / (std::string("realtime-viewport-larger-origin-") + pathName + ".bmp"), largerOrigin, width, height);
            savePixels(output / (std::string("realtime-viewport-offset-") + pathName + ".bmp"), offset, width, height);
            std::uint32_t actualWidth = 0, actualHeight = 0;
            const auto offsetFull = readScene(renderer, &actualWidth, &actualHeight);
            require(actualWidth == largerWidth && actualHeight == largerHeight,
                "Readback did not use the actual larger render-target dimensions.");
            savePixels(output / (std::string("realtime-viewport-full-") + pathName + ".bmp"), offsetFull, actualWidth, actualHeight);
            require(largerOriginChanges == 0 && offsetChanges == 0,
                std::string("Realtime ") + pathName + " GI is misaligned after target resize or nonzero viewport origin (" +
                std::to_string(largerOriginChanges) + "/" + std::to_string(offsetChanges) + " changed pixels).");
        }
        require(renderer.resize(boundaryWidth, boundaryHeight, error), error);
        settings = boundarySettings;
        (void)render();
        pass("realtime Forward/Deferred viewport crops match their zero-origin image exactly inside larger render targets");

        runNeighbourColourTransport(renderer, output, report);
        runAreaLightTransport(renderer, output, report);

        report["dispatches"] = renderer.hardwareRayTracingDispatchCount() - dispatchStart;
        report["historyRevision"] = renderer.globalIlluminationStatus().historyRevision;
        report["validationErrors"] = renderer.validationErrorCount();
        require(renderer.validationErrorCount() == 0, "Graphics validation reported errors.");
        restore.restore();
        report["passed"] = true;
        saveReport();
        std::cout << "PASS: GI suite; adapter=" << renderer.adapterName() << ", dispatches=" << report["dispatches"]
            << ", graphics errors=0.\n";
    } catch (const std::exception& failure) {
        report["failure"] = failure.what();
        report["validationErrors"] = renderer.validationErrorCount();
        report["status"] = renderer.globalIlluminationStatus().reason;
        try { saveReport(); } catch (...) {}
        throw;
    }
}

void runWorldGiSmoke(rae::renderer::SceneRenderer& renderer, rae::renderer::SceneSettings settings,
    const rae::scene::World& world, const rae::assets::AssetLibrary& assets,
    const std::filesystem::path& output) {
    using namespace rae::renderer;
    constexpr unsigned width = 320, height = 192;
    std::filesystem::create_directories(output);
    Json report{{"adapter", renderer.adapterName()}, {"width", width}, {"height", height}, {"passed", false}};
    report["backend"] = mainRenderBackendKey(renderer.mainBackendSelection().effective);
    const auto publish = [&] { write(output / "world-gi.json", report.dump(2)); };
    try {
        std::string error;
        require(renderer.ensureSceneTargetSize(width, height, error), error);
        const bool testDxr = settings.hardwareRayTracing && renderer.hardwareRayTracingSupported();
        const auto initialErrors = renderer.validationErrorCount();
        const auto initialDispatches = renderer.hardwareRayTracingDispatchCount();
        settings.editorViewport = settings.viewportVisible = true;
        settings.offscreenTarget = false;
        settings.viewportX = settings.viewportY = 0;
        settings.viewportWidth = width;
        settings.viewportHeight = height;
        settings.path = RenderPath::Deferred;
        settings.rayTracing = settings.hardwareRayTracing = settings.hardwareRayTracingReflections = false;
        settings.hardwareRayTracingShadows = true;
        settings.shadowMethod = ShadowMethod::ShadowMapPCF16;
        settings.antiAliasing.method = AntiAliasingMethod::Disabled;
        settings.cameraPose.reset();
        settings.cameraYaw = 0;
        settings.cameraPitch = .08f;
        settings.cameraDistance = 6;
        settings.cameraTarget[0] = settings.cameraTarget[2] = 0;
        settings.cameraTarget[1] = .65f;
        settings.cameraLens.verticalFovDegrees = 17;
        settings.exposure = 1;
        auto& gi = settings.globalIllumination;
        gi.method = GlobalIlluminationMethod::Disabled;
        gi.indirectDiffuse = gi.probeAutoFit = true;
        gi.indirectSpecular = false;
        gi.indirectDiffuseIntensity = 1;
        gi.probeQuality = GlobalIlluminationQuality::High;
        gi.probeHysteresis = .9f;
        auto fixture = world;
        auto fixtureAssets = assets;
        const auto find = [&](const char* name) {
            const auto it = std::find_if(fixture.actors.begin(), fixture.actors.end(),
                [&](const auto& actor) { return actor.name == name && actor.visible; });
            require(it != fixture.actors.end(), std::string("World GI Cornell fixture requires ") + name);
            return *it;
        };
        const auto wall = find("Red wall");
        const auto floor = find("Floor");
        const auto sphereId = find("Satin sphere").id;
        auto* sphereActor = fixture.findActor(sphereId);
        const auto greyId = fixtureAssets.createMaterial("World GI grey receiver");
        auto* grey = fixtureAssets.findMaterial(greyId);
        std::fill_n(grey->baseColor, 3, .32f);
        grey->metallic = 0;
        grey->roughness = .95f;
        sphereActor->mesh.materialId = greyId;
        sphereActor->mesh.materialOverrides.clear();
        sphereActor->transform.position[0] = .55f;
        sphereActor->transform.position[1] = .48f;
        sphereActor->transform.position[2] = 0;
        std::fill_n(sphereActor->transform.scale, 3, .48f);
        const auto* material = assets.findMaterial(wall.mesh.materialId);
        require(material != nullptr, "Cornell donor material missing.");
        auto donor = *material;
        donor.metallic = 0;
        donor.roughness = .9f;
        const auto setBlue = [&](bool blue) {
            donor.baseColor[0] = blue ? .03f : .8f;
            donor.baseColor[1] = .03f;
            donor.baseColor[2] = blue ? .8f : .03f;
        };
        // Duplicate the authored zero-thickness wall. Keep both geometries in
        // the scene throughout and vary only the visibility of this blocker.
        const auto blockerId = fixture.duplicateActor(wall.id);
        auto* blocker = fixture.findActor(blockerId);
        require(blocker != nullptr, "Cannot construct thin partition.");
        blocker->mesh.materialId = floor.mesh.materialId;
        blocker->mesh.materialOverrides.clear();
        blocker->transform.position[0] += .5f;
        blocker->visible = false;
        auto& light = fixture.environment.areaLight;
        require(light.enabled, "Cornell fixture requires the authored rectangular light.");
        fixture.environment.overrideLighting = true;
        fixture.environment.directionalIntensity = fixture.environment.environmentIntensity = 0;
        light.center[0] = -1.35f;
        const auto capture = [&](unsigned frames) {
            Pixels pixels;
            for (unsigned i = 0; i < frames; ++i) {
                TraceFrame trace;
                require(renderer.render(settings, fixture, fixtureAssets, error, &donor), error);
                if (i + 1 == frames) {
                    unsigned w = 0, h = 0;
                    require(renderer.readScenePixels(pixels, w, h, error), error);
                    require(w == width && h == height, "World GI capture dimensions changed.");
                }
                require(renderer.present(false, error), error);
            }
            return pixels;
        };
        settings.debugView = 2;
        setBlue(false);
        const auto albedo = capture(1);
        setBlue(true);
        const auto blueAlbedo = capture(1);
        report["visibleDonorPixels"] = changedPixels(albedo, blueAlbedo, 0);
        require(report["visibleDonorPixels"] == 0, "The coloured donor is visible in the G-buffer.");
        settings.debugView = 3;
        const auto normals = capture(1);
        savePixels(output / "receiver-albedo.bmp", albedo, width, height);
        savePixels(output / "receiver-normals.bmp", normals, width, height);
        Mask receiver(width * height);
        for (unsigned y = 2; y + 2 < height; ++y)
            for (unsigned x = width / 8; x < width / 2; ++x) {
                const auto p = y * width + x, i = p * 4;
                receiver[p] = normals[i + 1] >= 254 && std::abs(int(normals[i]) - 128) < 3 &&
                    std::abs(int(normals[i + 2]) - 128) < 3 && albedo[i] > 100 &&
                    std::abs(int(albedo[i]) - albedo[i + 1]) < 8 && std::abs(int(albedo[i]) - albedo[i + 2]) < 8;
            }
        report["neutralFloorPixels"] = maskCount(receiver);
        require(maskCount(receiver) > 200, "No neutral floor receiver in offscreen donor fixture.");
        // The test material's three equal linear .32 channels are the sphere's
        // unique albedo ID. Retain the curved hemisphere facing the offscreen wall.
        Mask sphere(width * height);
        const int greyByte = int(std::lround(std::pow(.32, 1.0 / 2.2) * 255));
        for (std::size_t p = 0; p < sphere.size(); ++p) {
            const auto i = 4 * p;
            sphere[p] = std::abs(int(albedo[i]) - greyByte) <= 2 && albedo[i] == albedo[i + 1] &&
                albedo[i] == albedo[i + 2] && normals[i] < 110 && normals[i + 2] > 140;
        }
        sphere = erodeMask(sphere, width, height, 1);
        report["greySpherePixels"] = maskCount(sphere);
        require(maskCount(sphere) > 200, "The facing hemisphere of the grey test sphere is missing.");

        const auto transfer = [&](const char* label, unsigned frames) {
            const auto measure = [&](bool blue) {
                setBlue(blue);
                const auto image = capture(frames);
                savePixels(output / (std::string(label) + (blue ? "-blue.bmp" : "-red.bmp")), image, width, height);
                return std::array{meanColour(image, receiver), meanColour(image, sphere)};
            };
            const auto red = measure(false);
            const auto blue = measure(true);
            std::array<double, 2> scores;
            for (unsigned i = 0; i < scores.size(); ++i) {
                scores[i] = red[i][0] - blue[i][0] + blue[i][2] - red[i][2];
                report[i == 0 ? "receiver" : "greySphere"][label] =
                    {{"red", red[i]}, {"blue", blue[i]}, {"redBlueTransfer", scores[i]}};
            }
            return scores;
        };
        const auto checkTransport = [&](GlobalIlluminationMethod method, const std::string& prefix) {
            const bool reference = method == GlobalIlluminationMethod::PathTracing;
            gi.method = method;
            if (reference) {
                settings.hardwareRayTracing = true;
                gi.mode = GlobalIlluminationMode::Progressive;
                gi.samplesPerFrame = 16;
                gi.targetSamples = 256;
                gi.maxBounces = 4;
                settings.debugView = 0;
            } else {
                settings.debugView = 11;
                settings.giDebugExposureEv = 0;
            }
            const unsigned frames = reference ? 16 : 32;
            blocker->visible = false;
            light.center[0] = -1.35f;
            const auto nearTint = transfer((prefix + "-near").c_str(), frames);
            light.center[0] = 1.35f;
            const auto farTint = transfer((prefix + "-far").c_str(), frames);
            light.center[0] = -1.35f;
            blocker->visible = true;
            const auto blocked = transfer((prefix + "-partition").c_str(), frames);
            const auto status = renderer.globalIlluminationStatus();
            if (reference)
                require(status.effective == gi.method && status.accumulatedSamples == gi.targetSamples &&
                    renderer.hardwareRayTracingDispatchCount() > initialDispatches, "DXR reference did not converge.");
            else if (method == GlobalIlluminationMethod::Hybrid)
                require(status.effective == method && status.usesHybridDiffuse && !status.usesWorldSpaceProbes &&
                    !status.usesHardwareProbeTrace && !status.updatedSurfaceLighting &&
                    renderer.hardwareRayTracingDispatchCount() == initialDispatches,
                    "Hybrid GI did not reuse the surface lighting cache independently of probes and DXR.");
            else
                require(status.effective == gi.method && status.usesWorldSpaceProbes && !status.usesScreenSpaceProbes &&
                    !status.usesHardwareProbeTrace && renderer.hardwareRayTracingDispatchCount() == initialDispatches,
                    "Software world probe transport did not execute independently.");
            for (unsigned i = 0; i < nearTint.size(); ++i) {
                const std::string name = prefix + (i == 0 ? " floor" : " grey sphere");
                require(nearTint[i] > .001, "Offscreen colour transfer missing on " + name);
                require(nearTint[i] > farTint[i] + .0003, "Moving the light did not reduce colour transfer onto " + name);
                require(std::abs(blocked[i]) < nearTint[i] * .5, "Thin partition did not attenuate transfer onto " + name);
            }
        };
        checkTransport(GlobalIlluminationMethod::SoftwareWorld, "world");
        const auto originalGi = gi;
        gi.screenSpaceQuality = GlobalIlluminationQuality::High;
        gi.screenSpaceRadius = 6.0f;
        checkTransport(GlobalIlluminationMethod::Hybrid, "hybrid");
        blocker->visible = false;
        setBlue(false);
        (void)capture(1);
        require(renderer.globalIlluminationStatus().updatedSurfaceLighting,
            "Removing an occluder did not refresh hybrid surface lighting.");
        // Compare the same world-space floor patch as the donor moves into
        // the viewport. A small radius isolates the world-space reference.
        const auto testFloor = erodeMask(receiver, width, height, 3);
        double previousMean = 0, maxJump = 0, maxGain = 0, maxScreenDifference = 0;
        for (const auto fov : {17, 21, 26, 32, 40, 48}) {
            settings.cameraLens.verticalFovDegrees = static_cast<float>(fov);
            Mask visible(width * height);
            constexpr double radians = 3.141592653589793 / 360.0;
            const auto inverseScale = std::tan(fov * radians) / std::tan(17 * radians);
            for (unsigned y = 0; y < height; ++y)
                for (unsigned x = 0; x < width; ++x) {
                    const auto sourceX = static_cast<int>(std::floor((x + .5 - width * .5) * inverseScale + width * .5));
                    const auto sourceY = static_cast<int>(std::floor((y + .5 - height * .5) * inverseScale + height * .5));
                    if (sourceX >= 0 && sourceY >= 0 && sourceX < int(width) && sourceY < int(height))
                        visible[y * width + x] = testFloor[sourceY * width + sourceX];
                }
            gi.screenSpaceRadius = .05f;
            const auto cacheOnly = capture(24);
            gi.screenSpaceRadius = 6.0f;
            (void)capture(1);
            require(!renderer.globalIlluminationStatus().updatedSurfaceLighting,
                "Changing the screen trace radius invalidated view-independent surface lighting.");
            const auto blended = capture(24);
            savePixels(output / ("hybrid-fov-" + std::to_string(fov) + ".bmp"), blended, width, height);
            const auto red = meanColour(blended, visible)[0];
            const auto worldRed = meanColour(cacheOnly, visible)[0];
            const auto gain = reconstructedRadianceMean(blended, visible) /
                std::max(1e-6, reconstructedRadianceMean(cacheOnly, visible));
            const auto difference = meanError(cacheOnly, blended, visible);
            report["hybridSweep"].push_back({{"fov", fov}, {"floorPixels", maskCount(visible)},
                {"red", red}, {"shortRangeRed", worldRed}, {"radianceRatio", gain}, {"screenChange", difference}});
            require(maskCount(visible) > 50 && worldRed > .02 && red > .02, "Hybrid donor sweep lost floor energy.");
            if (previousMean > 0) maxJump = std::max(maxJump, std::abs(red / previousMean - 1.0));
            previousMean = red;
            maxGain = std::max(maxGain, gain);
            maxScreenDifference = std::max(maxScreenDifference, difference);
        }
        report["hybridMaxRelativeStep"] = maxJump;
        report["hybridMaxRelativeGain"] = maxGain;
        require(maxJump < .10 && maxGain < 1.15 && maxScreenDifference > .0001,
            "Hybrid transition lost its near-field contribution or gained energy at the viewport edge.");
        settings.debugView = 2;
        const auto wideRed = capture(1);
        setBlue(true);
        const auto wideBlue = capture(1);
        report["hybridWideDonorPixels"] = changedPixels(wideRed, wideBlue, 0);
        require(report["hybridWideDonorPixels"] > 100, "Hybrid sweep did not bring the donor on screen.");
        settings.cameraLens.verticalFovDegrees = 17;
        gi = originalGi;
        report["dxrReference"] = testDxr;
        if (testDxr) checkTransport(GlobalIlluminationMethod::PathTracing, "dxr");
        // Trace the right-hand mirror with the ordinary project SSR budget.
        // The wall lies beyond that budget and extends out of the viewport.
        fixture = world;
        const auto mirror = find("Mirror sphere");
        const auto rightWall = find("Green wall");
        const auto mirrorDonor = donor;
        donor.id = rightWall.mesh.materialId;
        std::copy_n(mirror.transform.position, 3, settings.cameraTarget);
        settings.cameraDistance = 1.75f;
        settings.cameraLens.verticalFovDegrees = 50;
        settings.cameraYaw = settings.cameraPitch = 0;
        settings.exposure = .38f;
        settings.hardwareRayTracing = false;
        gi.method = GlobalIlluminationMethod::SoftwareWorld;
        gi.screenSpaceRadius = 2;
        gi.screenSpaceSteps = 8;
        gi.indirectDiffuse = false;
        gi.indirectSpecular = true;
        settings.debugView = 3;
        const auto mirrorNormals = capture(1);
        fixture.findActor(mirror.id)->visible = false;
        const auto mirrorBackground = capture(1);
        fixture.findActor(mirror.id)->visible = true;
        settings.debugView = 11;
        setBlue(false);
        const auto mirrorRed = capture(2);
        setBlue(true);
        const auto mirrorBlue = capture(2);
        const auto mirrorStatus = renderer.globalIlluminationStatus();
        require(mirrorStatus.usesScreenSpaceReflections && !mirrorStatus.usesWorldSpaceProbes &&
            !mirrorStatus.usesHardwareReflections, "Mirror fixture must render with only software reflections.");
        savePixels(output / "near-mirror-red.bmp", mirrorRed, width, height);
        savePixels(output / "near-mirror-blue.bmp", mirrorBlue, width, height);
        const auto neighbour = find("Satin sphere");
        donor.id = neighbour.mesh.materialId;
        const auto originalEnvironment = fixture.environment;
        // A neutral sky keeps the diagnostic donor distinguishable in shade.
        fixture.environment.overrideLighting = true;
        fixture.environment.environmentIntensity = 1;
        setBlue(false);
        const auto neighbourRed = capture(2);
        setBlue(true);
        const auto neighbourBlue = capture(2);
        savePixels(output / "near-mirror-neighbour-red.bmp", neighbourRed, width, height);
        savePixels(output / "near-mirror-neighbour-blue.bmp", neighbourBlue, width, height);
        fixture.environment = originalEnvironment;
        donor.id = {};
        settings.debugView = 0;
        savePixels(output / "near-mirror-lit.bmp", capture(2), width, height);
        const float wallX = rightWall.transform.position[0];
        const float backZ = find("Back wall").transform.position[2];
        const float lowerY = floor.transform.position[1], upperY = find("Ceiling").transform.position[1];
        // 0 excludes ambiguous silhouette pixels; 1 expects a hit; 2 expects a miss.
        Mask wallOracle(width * height), neighbourOracle(width * height);
        for (unsigned p = 0; p < width * height; ++p) {
            const auto i = 4 * p;
            if (mirrorNormals[i + 2] < 150 ||
                std::equal(mirrorNormals.begin() + i, mirrorNormals.begin() + i + 3, mirrorBackground.begin() + i)) continue;
            std::array<double, 3> normal, point, incident;
            double normalLength = 0, cosine = 0;
            for (unsigned k = 0; k < 3; ++k) {
                normal[k] = mirrorNormals[i + k] / 127.5 - 1;
                normalLength += normal[k] * normal[k];
            }
            for (unsigned k = 0; k < 3; ++k) {
                normal[k] /= std::sqrt(normalLength);
                point[k] = mirror.transform.position[k] + mirror.transform.scale[k] * normal[k];
                incident[k] = point[k] - settings.cameraTarget[k] - (k == 2 ? settings.cameraDistance : 0);
                cosine += incident[k] * normal[k];
            }
            const double dx = incident[0] - 2 * cosine * normal[0];
            double margin = -1;
            if (dx > .01) {
                const double t = (wallX - point[0]) / dx;
                const double y = point[1] + t * (incident[1] - 2 * cosine * normal[1]);
                const double z = point[2] + t * (incident[2] - 2 * cosine * normal[2]);
                margin = std::min({y - lowerY, upperY - y, z - backZ, -backZ - z});
            }
            // Exclude rays at the wall silhouette, where the geometric-normal
            // readback and the voxel surface each have finite precision.
            if (margin > .16) wallOracle[p] = 1;
            if (margin < -.16) wallOracle[p] = 2;
            double along = 0, offsetSquared = 0, directionSquared = 0;
            for (unsigned k = 0; k < 3; ++k) {
                const double offset = neighbour.transform.position[k] - point[k];
                const double direction = incident[k] - 2 * cosine * normal[k];
                along += offset * direction;
                offsetSquared += offset * offset;
                directionSquared += direction * direction;
            }
            const double separation = std::sqrt(std::max(0.0, offsetSquared -
                (along > 0 ? along * along / directionSquared : 0.0))) - neighbour.transform.scale[0];
            // Exclude the subpixel edge band of the quantized normal readback.
            if (separation < -.025) neighbourOracle[p] = 1;
            if (separation > .025) neighbourOracle[p] = 2;
        }
        const auto checkSilhouette = [&](Json& row, const Mask& oracle, const Pixels& red, const Pixels& blue,
                                         double minMatched, double maxFalse, const std::string& label) {
            unsigned expectedHits = 0, matched = 0, expectedMisses = 0, falseHits = 0;
            for (std::size_t p = 0; p < oracle.size(); ++p) {
                const auto i = p * 4;
                const bool tinted = int(red[i]) > int(blue[i]) + 3 && int(blue[i + 2]) > int(red[i + 2]) + 3;
                if (oracle[p] == 1) { ++expectedHits; matched += tinted; }
                if (oracle[p] == 2) { ++expectedMisses; falseHits += tinted; }
            }
            row = {{"expectedHits", expectedHits}, {"matchedHits", matched},
                {"expectedMisses", expectedMisses}, {"falseHits", falseHits}};
            require(expectedHits > 100 && expectedMisses > 1000 && matched >= minMatched * expectedHits &&
                falseHits < maxFalse * expectedMisses, label + " reflection disagrees with the analytic silhouette.");
        };
        require(maskCount(wallOracle) > 1000, "Mirror wall oracle lacks positive coverage.");
        checkSilhouette(report["nearMirror"], wallOracle, mirrorRed, mirrorBlue, .75, .05, "Software World wall");
        checkSilhouette(report["reflectedNeighbour"], neighbourOracle, neighbourRed, neighbourBlue,
            .99, .0005, "Software World neighbour");
        const auto savedMirrorSettings = settings;
        for (auto method : {GlobalIlluminationMethod::ScreenSpace, GlobalIlluminationMethod::ProbeGrid}) {
            const bool ddgi = method == GlobalIlluminationMethod::ProbeGrid;
            const std::string name = ddgi ? "ddgi" : "ssgi";
            auto& row = report["sharedReflections"][name];
            settings.hardwareRayTracing = testDxr;
            settings.hardwareRayTracingReflections = false;
            gi.method = method;
            gi.indirectDiffuse = gi.indirectSpecular = true;
            settings.debugView = 11;
            const auto compareDonor = [&](const auto& actor, const Mask& oracle, const char* label,
                                          double minMatched, double maxFalse) {
                donor.id = actor.mesh.materialId;
                setBlue(false);
                const auto red = capture(2);
                setBlue(true);
                const auto blue = capture(2);
                checkSilhouette(row[label], oracle, red, blue, minMatched, maxFalse, name + " " + label);
            };
            compareDonor(rightWall, wallOracle, "wall", .75, .05);
            fixture.environment.overrideLighting = true;
            fixture.environment.environmentIntensity = 1;
            compareDonor(neighbour, neighbourOracle, "neighbour", .99, .0005);
            const auto status = renderer.globalIlluminationStatus();
            row["hardwareProbes"] = status.usesHardwareProbeTrace;
            row["hardwareReflections"] = status.usesHardwareReflections;
            require(status.effective == method && !status.usesHardwareReflections &&
                status.softwareReflectionGeometry == SoftwareReflectionGeometry::Primitives &&
                status.usesHardwareProbeTrace == (ddgi && testDxr) && (!ddgi || status.usesScreenSpaceProbes == !testDxr),
                name + " rendered the mirror with unexpected GI contributions: " + status.reason);
            fixture.environment = originalEnvironment;
            donor.id = {};
            settings.debugView = 0;
            savePixels(output / (name + "-near-mirror-lit.bmp"), capture(2), width, height);
            gi.indirectSpecular = false;
            settings.debugView = 11;
            const auto diffuseOnly = capture(2);
            // The wall hit mask selects single-surface pixels on the pure-metal receiver.
            Mask metal = wallOracle;
            std::replace(metal.begin(), metal.end(), std::uint8_t{2}, std::uint8_t{0});
            const auto disabled = meanColour(diffuseOnly, metal);
            row["metalDiffuseOnly"] = disabled;
            const auto inactive = renderer.globalIlluminationStatus();
            require(*std::max_element(disabled.begin(), disabled.end()) < .001 &&
                inactive.usesHardwareProbeTrace == (ddgi && testDxr) &&
                inactive.softwareReflectionGeometry == SoftwareReflectionGeometry::None,
                name + " disabling indirect specular left a metal reflection or interrupted diffuse transport.");
            if (testDxr) {
                gi.indirectSpecular = true;
                settings.hardwareRayTracingReflections = true;
                (void)capture(1);
                const auto dxr = renderer.globalIlluminationStatus();
                require(dxr.effective == method && dxr.usesHardwareReflections && !dxr.usesScreenSpaceReflections &&
                    dxr.softwareReflectionGeometry == SoftwareReflectionGeometry::None &&
                    dxr.usesHardwareProbeTrace == ddgi, name + " failed to switch exclusively to DXR reflections.");
            }
        }
        settings = savedMirrorSettings;
        // Replace the wall with the same transformed geometry split into two
        // imported material sections. Only the second slot changes colour.
        auto sectionWall = *assets.findMesh(rightWall.mesh.meshId);
        require(sectionWall.indices.size() == 6, "Expected a two-triangle Cornell wall.");
        sectionWall.id = rae::assets::generateAssetId();
        sectionWall.primitive = rae::assets::MeshPrimitive::Imported;
        sectionWall.materialSlots = {{"Unchanged", "0", rightWall.mesh.materialId}, {"Tinted", "1", greyId}};
        sectionWall.sections = {{0, 3, 0}, {3, 3, 1}};
        fixture.findActor(rightWall.id)->mesh.meshId = sectionWall.id;
        fixture.findActor(rightWall.id)->mesh.materialOverrides.clear();
        fixtureAssets.meshes.push_back(std::move(sectionWall));
        donor.id = greyId;
        settings.debugView = 11;
        for (auto method : {GlobalIlluminationMethod::SoftwareWorld, GlobalIlluminationMethod::ScreenSpace,
                            GlobalIlluminationMethod::ProbeGrid}) {
            gi.method = method;
            setBlue(false);
            const auto sectionRed = capture(2);
            setBlue(true);
            const auto sectionBlue = capture(2);
            unsigned sectionChanged = 0, sectionUnchanged = 0;
            for (unsigned i = 0; i < 4 * width * height; i += 4) {
                // Restrict to mirror pixels that reflected this wall in the all-primitive fixture.
                if (std::equal(mirrorNormals.begin() + i, mirrorNormals.begin() + i + 3, mirrorBackground.begin() + i) ||
                    int(mirrorRed[i]) <= int(mirrorBlue[i]) + 3 || int(mirrorBlue[i + 2]) <= int(mirrorRed[i + 2]) + 3) continue;
                if (int(sectionRed[i]) > int(sectionBlue[i]) + 3 && int(sectionBlue[i + 2]) > int(sectionRed[i + 2]) + 3)
                    ++sectionChanged;
                else if (std::equal(sectionRed.begin() + i, sectionRed.begin() + i + 3, sectionBlue.begin() + i))
                    ++sectionUnchanged;
            }
            auto& metrics = method == GlobalIlluminationMethod::SoftwareWorld ? report["importedWall"] :
                report["sharedReflections"][method == GlobalIlluminationMethod::ScreenSpace ? "ssgi" : "ddgi"]["importedWall"];
            metrics = {{"changedReflectionPixels", sectionChanged}, {"unchangedReflectionPixels", sectionUnchanged}};
            require(renderer.globalIlluminationStatus().softwareReflectionGeometry == SoftwareReflectionGeometry::Voxels &&
                sectionChanged > 150 && sectionUnchanged > 150, "Imported wall reflection did not preserve both material slots.");
        }
        donor = mirrorDonor;
        gi.indirectDiffuse = true;
        gi.indirectSpecular = false;
        // The dense 30^3 probe grid intersects the curved receiver near the
        // red wall. Recreate that configuration with its original room lighting.
        fixture = world;
        const auto left = find("Silver sphere");
        auto* leftSphere = fixture.findActor(left.id);
        leftSphere->mesh.materialId = floor.mesh.materialId;
        leftSphere->mesh.materialOverrides.clear();
        std::copy_n(left.transform.position, 3, settings.cameraTarget);
        settings.cameraDistance = 1.75f;
        settings.cameraLens.verticalFovDegrees = 50;
        settings.cameraYaw = settings.cameraPitch = 0;
        settings.exposure = .38f;
        settings.hardwareRayTracing = false;
        gi.method = GlobalIlluminationMethod::SoftwareWorld;
        gi.probeQuality = GlobalIlluminationQuality::Custom;
        gi.probeGridX = gi.probeGridY = gi.probeGridZ = 30;
        gi.probeShOrder = 1;
        gi.probeRayCount = 32;
        gi.probeHysteresis = .89f;
        gi.indirectDiffuseIntensity = 3.61f;
        setBlue(false);
        // Recover the receiver silhouette by changing only its visibility in
        // the world-normal pass, then remove its grazing-angle outer edge.
        settings.debugView = 3;
        const auto closeNormals = capture(1);
        leftSphere->visible = false;
        const auto backgroundNormals = capture(1);
        leftSphere->visible = true;
        Mask closeMask(width * height);
        for (std::size_t p = 0; p < closeMask.size(); ++p) {
            const auto i = 4 * p;
            closeMask[p] = closeNormals[i + 2] > 165 &&
                !std::equal(closeNormals.begin() + i, closeNormals.begin() + i + 3, backgroundNormals.begin() + i);
        }
        closeMask = erodeMask(closeMask, width, height, 2);
        const auto closePixels = maskCount(closeMask);
        require(closePixels > 6000, "Near-wall sphere interior is missing from the close-up.");
        settings.debugView = 11;
        renderer.setDiagnosticsEnabled(true);
        (void)capture(48);
        const auto& refining = renderer.activePipeline().passes;
        require(std::any_of(refining.begin(), refining.end(), [](const auto& pass) {
            return pass.kind == RenderPassKind::ProbeUpdate;
        }), "High-hysteresis world probes froze before the temporal sample window settled.");
        const auto indirect = capture(230);
        std::vector<double> totals;
        std::map<std::string, std::vector<double>> passTimes;
        std::uint64_t lastGpuFrame = 0;
        for (unsigned i = 0; i < 24; ++i) {
            TraceFrame frame;
            require(renderer.render(settings, fixture, fixtureAssets, error, &donor), error);
            const auto& timing = renderer.diagnosticsFrame();
            if (i >= 4 && timing.gpuStatus == GpuTimingStatus::Ready && timing.gpuFrameId > lastGpuFrame) {
                lastGpuFrame = timing.gpuFrameId;
                totals.push_back(timing.gpuTotalMs);
                for (const auto& pass : timing.gpuPasses) passTimes[pass.name].push_back(pass.gpuMs);
            }
            require(renderer.present(false, error), error);
        }
        require(!totals.empty(), "World probe steady-state timing did not receive GPU timestamps.");
        const auto median = [](std::vector<double>& values) {
            std::sort(values.begin(), values.end());
            return values[values.size() / 2];
        };
        report["steadyWorldTiming"] = {{"measuredFrames", totals.size()}, {"medianGpuFrameMs", median(totals)}};
        for (auto& [name, values] : passTimes)
            report["steadyWorldTiming"]["medianGpuPassMs"][name] = median(values);
        savePixels(output / "near-wall-sphere-indirect.bmp", indirect, width, height);
        savePixels(output / "near-wall-sphere-normals.bmp", closeNormals, width, height);
        std::vector<double> localContrast;
        // An enclosed dark spot has brighter pixels around it. Taking the
        // median of eight neighbours avoids classifying a smooth gradient or
        // a single bright neighbour as a hole. Work in display-byte units.
        const auto brightness = [&](std::size_t p) {
            const auto i = p * 4;
            return (indirect[i] + indirect[i + 1] + indirect[i + 2]) / 3.0;
        };
        for (unsigned y = 12; y + 12 < height; ++y)
            for (unsigned x = 12; x + 12 < width; ++x) {
                const auto p = y * width + x;
                if (!closeMask[p]) continue;
                const std::array<unsigned, 8> ring = {p - 12, p + 12, p - 12 * width, p + 12 * width,
                    p - 8 * width - 8, p - 8 * width + 8, p + 8 * width - 8, p + 8 * width + 8};
                if (!std::all_of(ring.begin(), ring.end(), [&](auto q) { return closeMask[q] != 0; })) continue;
                std::array<double, 8> samples;
                std::transform(ring.begin(), ring.end(), samples.begin(), brightness);
                std::sort(samples.begin(), samples.end());
                localContrast.push_back((samples[3] + samples[4]) * .5 - brightness(p));
            }
        require(localContrast.size() > 2000, "Near-wall sphere lacks interior contrast samples.");
        std::sort(localContrast.begin(), localContrast.end());
        const auto average = meanColour(indirect, closeMask);
        const auto contrast99 = localContrast[(localContrast.size() - 1) * 99 / 100];
        report["nearWallSphere"] = {{"pixels", closePixels}, {"interiorRingPixels", localContrast.size()},
            {"ringDeficitP99Bytes", contrast99}, {"meanRgb", average}};
        require(average[0] > .14 && average[0] > average[2] + .05 &&
            (average[0] + average[1] + average[2]) / 3 > .09,
            "Near-wall sphere lost its indirect energy or red-wall contribution.");
        require(contrast99 <= 2.5, "Near-wall sphere contains localized dark patches.");
        const auto ran = [&](RenderPassKind kind) {
            const auto& passes = renderer.activePipeline().passes;
            return std::any_of(passes.begin(), passes.end(), [&](const auto& pass) { return pass.kind == kind; });
        };
        const auto hasAtlas = [&] { return renderer.globalIlluminationStatus().usesWorldSpaceProbes; };
        require(hasAtlas() && !ran(RenderPassKind::ProbeRayTrace) && !ran(RenderPassKind::ProbeUpdate),
            "Static world did not reuse its diffuse probe atlas.");
        require(capture(1) == indirect, "Reusing a static world atlas changed its displayed output.");
        settings.cameraYaw += .005f;
        (void)capture(1);
        require(hasAtlas() && !ran(RenderPassKind::ProbeRayTrace), "Camera rotation retraced camera-independent world probes.");
        settings.cameraYaw -= .005f;
        gi.indirectDiffuseIntensity = 0.5f;
        const auto attenuated = capture(1);
        require(hasAtlas() && !ran(RenderPassKind::ProbeRayTrace) && changedPixels(indirect, attenuated, 2) > 500,
            "Live diffuse intensity must scale the visible cached result without retracing.");
        gi.indirectDiffuseIntensity = 3.61f;
        settings.debugView = 12;
        (void)capture(1);
        require(hasAtlas() && ran(RenderPassKind::GiDebugOverlay) && !ran(RenderPassKind::ProbeRayTrace),
            "World probe debug view did not use the retained atlas.");
        settings.debugView = 11;
        std::fill_n(fixture.environment.areaLight.radiance, 3, 0.0f);
        const auto lightOff = capture(1);
        require(ran(RenderPassKind::WorldProbeLighting) && ran(RenderPassKind::ProbeRayTrace) &&
            ran(RenderPassKind::ProbeUpdate) && changedPixels(indirect, lightOff, 2) > 500,
            "Turning off the emitter must replace stale world radiance on the first frame.");
        const auto lightOffSettled = capture(40);
        report["coldEdit"] = {{"firstFrameMean", meanColour(lightOff, closeMask)},
            {"settledMean", meanColour(lightOffSettled, closeMask)}};
        require(changedPixels(lightOff, lightOffSettled, 2) < width * height / 50,
            "First edited frame retained energy from the old light.");
        renderer.resetGlobalIllumination();
        (void)capture(1);
        require(ran(RenderPassKind::ProbeRayTrace) && ran(RenderPassKind::ProbeUpdate),
            "Explicit GI reset must restart static world sampling.");
        // Inspect broad indirectly lit planes at the Cornell editor viewpoint.
        // The near-wall sphere test above deliberately looks away from these surfaces.
        fixture = world;
        donor.id = {};
        settings.cameraDistance = 6;
        settings.cameraTarget[0] = settings.cameraTarget[2] = 0;
        settings.cameraTarget[1] = 2;
        settings.debugView = 3;
        const auto roomNormals = capture(1);
        Mask ceiling(width * height), backWall(width * height);
        for (std::size_t p = 0; p < ceiling.size(); ++p) {
            const auto i = p * 4;
            const auto neutral = [](int channel) { return std::abs(channel - 128) <= 2; };
            ceiling[p] = neutral(roomNormals[i]) && roomNormals[i + 1] < 3 && neutral(roomNormals[i + 2]);
            backWall[p] = neutral(roomNormals[i]) && neutral(roomNormals[i + 1]) && roomNormals[i + 2] > 252;
        }
        // A four-pixel ring spans roughly a probe on the rear wall at 320x192.
        // Erode by the full radius so no sample can cross a wall or sphere edge.
        constexpr int radius = 4;
        ceiling = erodeMask(ceiling, width, height, radius);
        backWall = erodeMask(backWall, width, height, radius);
        const auto measurePlane = [&](const Pixels& image, const Mask& mask, Json& row, double maxRms,
                                      double minMean, double maxMean, const std::string& label) {
            const auto count = maskCount(mask);
            require(count > 250, "World GI plane interior is missing from the room view.");
            const auto luminance = [&](std::size_t p) {
                return .2126 * image[4*p] + .7152 * image[4*p + 1] + .0722 * image[4*p + 2];
            };
            double squared = 0;
            for (std::size_t p = 0; p < mask.size(); ++p) {
                if (!mask[p]) continue;
                const double neighbours = (luminance(p - radius) + luminance(p + radius) +
                    luminance(p - radius * width) + luminance(p + radius * width)) * .25;
                const double residual = luminance(p) - neighbours;
                squared += residual * residual;
            }
            const auto meanRgb = meanColour(image, mask);
            const double meanY = .2126 * meanRgb[0] + .7152 * meanRgb[1] + .0722 * meanRgb[2];
            const double rms = std::sqrt(squared / count);
            row = {{"pixels", count}, {"meanRgb", meanRgb}, {"residualRmsBytes", rms}, {"rmsLimit", maxRms}};
            require(rms <= maxRms && meanY >= minMean && meanY <= maxMean,
                label + " world-probe blotch or irradiance regression: " + row.dump());
        };
        settings.debugView = 11;
        settings.giDebugExposureEv = 0;
        renderer.resetGlobalIllumination();
        unsigned previousRoomFrame = 0;
        Pixels settledRoom;
        for (const unsigned frame : {1u, 8u, 280u}) {
            auto room = capture(frame - previousRoomFrame);
            previousRoomFrame = frame;
            const auto label = "room-indirect-" + std::to_string(frame);
            savePixels(output / (label + ".bmp"), room, width, height);
            auto& measured = report["roomPlanes"][std::to_string(frame)];
            measurePlane(room, ceiling, measured["ceiling"], frame == 1 ? 2.65 : 1.05, .20, .34, label + " ceiling");
            measurePlane(room, backWall, measured["backWall"], frame == 1 ? 1.30 : .55, .14, .24, label + " back wall");
            if (frame == 280) settledRoom = std::move(room);
        }
        require(!ran(RenderPassKind::ProbeRayTrace), "Room did not reach the cached probe state.");
        // A swap-chain resize rebuilds scene targets independently of the
        // editor's ensureSceneTargetSize call. Keep the same viewport and
        // exercise that path directly, starting from a fully converged atlas.
        require(renderer.resize(width + 32, height + 16, error), error);
        for (unsigned i = 0; i < 2; ++i) {
            TraceFrame trace;
            require(renderer.render(settings, fixture, fixtureAssets, error, &donor), error);
            require(ran(RenderPassKind::ProbeRayTrace) && ran(RenderPassKind::ProbeUpdate),
                "Recreated world-probe atlas froze before its second update.");
            require(renderer.present(false, error), error);
        }
        require(renderer.resize(width, height, error), error);
        const auto restoredRoom = capture(280);
        require(!ran(RenderPassKind::ProbeRayTrace) && restoredRoom == settledRoom,
            "Restoring the original viewport did not recover the converged world GI image.");
        report["roomResizeRecovered"] = true;
        report["validationErrors"] = renderer.validationErrorCount() - initialErrors;
        require(report["validationErrors"] == 0, "World GI GPU validation error.");
        report["passed"] = true;
        publish();
    } catch (const std::exception& failure) {
        report["failure"] = failure.what();
        publish();
        throw;
    }
}

void runRasterGiSmoke(rae::renderer::SceneRenderer& renderer, rae::renderer::SceneSettings settings,
    const rae::scene::World& world, const rae::assets::AssetLibrary& assets,
    const std::filesystem::path& output) {
    using namespace rae::renderer;
    constexpr unsigned width = 1281, height = 721;
    std::filesystem::create_directories(output);
    std::string error;
    require(renderer.ensureSceneTargetSize(width, height, error), error);
    renderer.setDiagnosticsEnabled(true);
    const auto initialErrors = renderer.validationErrorCount();
    const bool testHardware = settings.hardwareRayTracing && renderer.hardwareRayTracingSupported();
    settings.editorViewport = settings.viewportVisible = true;
    settings.offscreenTarget = false;
    settings.viewportX = settings.viewportY = 0;
    settings.viewportWidth = width;
    settings.viewportHeight = height;
    settings.path = RenderPath::Deferred;
    settings.rayTracing = false;
    settings.hardwareRayTracing = false;
    settings.antiAliasing.method = AntiAliasingMethod::Disabled;
    settings.debugView = 0;
    auto& gi = settings.globalIllumination;
    gi.indirectDiffuse = true;
    gi.indirectSpecular = false;
    gi.indirectDiffuseIntensity = 1;
    gi.method = GlobalIlluminationMethod::Disabled;
    Json report{{"adapter", renderer.adapterName()}, {"width", width}, {"height", height}, {"runs", Json::array()}};
    const rae::assets::MaterialAsset* draft = nullptr;
    auto frame = [&](bool read) {
        TraceFrame trace;
        require(renderer.render(settings, world, assets, error, draft), error);
        Pixels pixels;
        if (read) {
            unsigned w = 0, h = 0;
            require(renderer.readScenePixels(pixels, w, h, error) && w == width && h == height, error);
        }
        require(renderer.present(false, error), error);
        return pixels;
    };
    const auto declaresPass = [&](RenderPassKind kind) {
        const auto& passes = renderer.activePipeline().passes;
        return std::any_of(passes.begin(), passes.end(),
            [kind](const auto& pass) { return pass.kind == kind; });
    };
    const auto off = frame(true);
    require(visiblePixels(off) > width * height / 20, "Raster GI fixture needs visible, lit geometry.");
    savePixels(output / "off.bmp", off, width, height);
    const auto wall = std::find_if(world.actors.begin(), world.actors.end(),
        [](const auto& actor) { return actor.name == "Red wall"; });
    std::vector<unsigned> ceilingTiles;
    Pixels offFxaa;
    if (wall != world.actors.end() && std::any_of(world.actors.begin(), world.actors.end(),
        [](const auto& actor) { return actor.name == "Ceiling" && actor.visible; })) {
        settings.debugView = 3;
        const auto normals = frame(true);
        for (unsigned top = 32; top < 128; top += 8) for (unsigned left = 512; left < 768; left += 8) {
            bool ceiling = true;
            for (unsigned y = top; y < top+8 && ceiling; ++y) for (unsigned x = left; x < left+8; ++x) {
                const auto i = (y*width+x)*4;
                ceiling &= std::abs(int(normals[i])-128) < 3 && normals[i+1] < 3 &&
                    std::abs(int(normals[i+2])-128) < 3;
            }
            if (ceiling) ceilingTiles.push_back(top*width + left);
        }
        settings.debugView = 0;
        if (ceilingTiles.size() >= 64) {
            settings.antiAliasing.method = AntiAliasingMethod::FXAA;
            offFxaa = frame(true);
            settings.antiAliasing.method = AntiAliasingMethod::Disabled;
        } else {
            report["ceilingTemporalSkip"] = "Fixed camera does not show sufficient down-facing ceiling in the ROI.";
        }
    }
    auto test = [&](GlobalIlluminationMethod method, bool hardware, GlobalIlluminationQuality quality) {
        const bool screens = isScreenTraceGi(method);
        const bool hybrid = method == GlobalIlluminationMethod::Hybrid;
        gi.method = method;
        gi.screenSpaceQuality = gi.probeQuality = quality;
        settings.hardwareRayTracing = hardware;
        settings.hardwareRayTracingReflections = hardware && screens;
        gi.indirectSpecular = screens && hardware;
        gi.indirectDiffuse = true;
        settings.debugView = 0;
        auto first = frame(true);
        const auto label = std::string(hybrid ? "hybrid-" : screens ? "ssgi-" : "ddgi-") +
            (hardware ? "dxr-" : "screen-") + giQualityKey(quality);
        require(changedPixels(first, off) > 100, label + " first frame has no indirect light.");
        const auto status = renderer.globalIlluminationStatus();
        require(status.effective == method && status.effectiveQuality == quality && status.usesHybridDiffuse == hybrid &&
            status.usesHardwareProbeTrace == (hardware && !screens) &&
            status.usesHardwareReflections == (hardware && screens), label + " did not execute the requested path: " + status.reason);
        require(renderer.renderFeatures().isActive(RenderFeature::HardwareRayTracing) == hardware &&
            renderer.renderFeatures().isActive(RenderFeature::HardwareReflections) == (screens && hardware),
            label + " feature matrix disagrees with the executed DXR passes.");
        // Drop startup frames and deduplicate delayed timestamp results from the same GPU frame.
        std::vector<double> durations;
        std::map<std::string, std::vector<double>> passTimes;
        std::vector<double> dxrDispatchTimes;
        std::uint64_t dxrFrameId = 0;
        std::chrono::steady_clock::time_point start;
        std::uint64_t lastId = 0;
        Pixels lit;
        for (unsigned i = 0; i < 24; ++i) {
            if (i == 8) start = std::chrono::steady_clock::now();
            lit = frame(i == 7 || i == 23);
            const auto& measurements = renderer.diagnosticsFrame();
            const auto dxr = renderer.hardwareTransportTiming();
            if (hardware && i >= 8 && dxr.frameId && dxr.frameId != dxrFrameId &&
                dxr.probeUpdate == !screens && dxr.reflectionOnly == screens) {
                dxrDispatchTimes.push_back(dxr.gpuMs);
                dxrFrameId = dxr.frameId;
            }
            if (i < 8 || measurements.gpuStatus != GpuTimingStatus::Ready || measurements.gpuFrameId == lastId) continue;
            lastId = measurements.gpuFrameId;
            durations.push_back(measurements.gpuTotalMs);
            for (const auto& pass : measurements.gpuPasses) passTimes[pass.name].push_back(pass.gpuMs);
        }
        const double wallMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-start).count() / 16;
        std::sort(durations.begin(), durations.end());
        require(changedPixels(lit, off) > 100, label + " lit image matches the baseline.");
        savePixels(output / (label + "-lit.bmp"), lit, width, height);
        settings.debugView = 11;
        auto indirect = frame(true);
        const auto count = visiblePixels(indirect);
        require(count > 100, label + " indirect debug is empty.");
        savePixels(output / (label + "-indirect.bmp"), indirect, width, height);
        settings.giDebugExposureEv = 3;
        const auto boosted = frame(true);
        require(changedPixels(indirect, boosted) > 100, label + " diagnostic EV did not change the indirect display.");
        if (quality == GlobalIlluminationQuality::Medium) savePixels(output / (label + "-indirect-ev3.bmp"), boosted, width, height);
        // Separate probe-cell artifacts from temporal sampling noise at the same
        // camera and exposure. Keep readbacks outside the GPU timing window.
        if (hardware && !screens && quality == GlobalIlluminationQuality::Medium) {
            savePixels(output / (label + "-indirect-ev3-next.bmp"), frame(true), width, height);
            for (unsigned i = 0; i < 95; ++i) frame(false);
            savePixels(output / (label + "-indirect-ev3-settled.bmp"), frame(true), width, height);
        }
        settings.giDebugExposureEv = 0;
        gi.indirectDiffuseIntensity = 0;
        gi.indirectSpecular = false;
        require(visiblePixels(frame(true), 1) == 0, label + " zero gain leaves indirect contribution in debug.");
        settings.debugView = 0;
        require(changedPixels(frame(true), off, 2) < width * height / 100, label + " changed raster lighting at zero gain.");
        gi.indirectDiffuseIntensity = 1;
        if (!offFxaa.empty() && quality == GlobalIlluminationQuality::Medium) {
            gi.indirectDiffuseIntensity = 3.61f;
            gi.indirectSpecular = screens && hardware;
            settings.antiAliasing.method = AntiAliasingMethod::FXAA;
            const auto temporal = cornellCeilingStability(frame, offFxaa, width, ceilingTiles,
                screens ? 6.0f : 8.0f);
            report["ceilingTemporal"][label] = temporal;
            write(output / "raster-gi.json", report.dump(2));
            require(temporal.at("passed").get<bool>(), label + " static ceiling flicker: " + temporal.dump());
            if (!screens) {
                // Editing the blend weight should retain a warm probe volume.
                // Use an explicit reset at the same weight as the cold reference.
                const auto warm = frame(true);
                const float originalHysteresis = gi.probeHysteresis;
                const float editedHysteresis = originalHysteresis > 0.75f ? 0.70f : 0.90f;
                gi.probeHysteresis = editedHysteresis;
                const auto edited = frame(true);
                // At zero hysteresis only one update survives. Raising the weight
                // to one must average fresh samples starting with that single update.
                gi.probeHysteresis = 0.0f;
                const auto single = frame(true);
                gi.probeHysteresis = 1.0f;
                for (unsigned i = 0; i < 15; ++i) frame(false);
                const auto recovered = frame(true);
                const Mask fullFrame(width * height, 1);
                const double singleError = meanError(single, warm, fullFrame);
                const double recoveredError = meanError(recovered, warm, fullFrame);
                gi.probeHysteresis = editedHysteresis;
                renderer.resetGlobalIllumination();
                const auto cold = frame(true);
                const auto editDelta = changedPixels(warm, edited);
                const auto resetDelta = changedPixels(warm, cold);
                report["hysteresisEdit"][label] = {{"changedPixels",editDelta}, {"resetChangedPixels",resetDelta},
                    {"singleFrameMae",singleError}, {"recoveredMae16",recoveredError}};
                write(output / "raster-gi.json", report.dump(2));
                require(resetDelta > 100 && editDelta < resetDelta / 2,
                    label + " live hysteresis edit lost the converged probe volume.");
                require(singleError > 0.0 && recoveredError < 0.65 * singleError,
                    label + " raised hysteresis gave a single noisy update too much history.");
                gi.probeHysteresis = originalHysteresis;
            }
            gi.indirectDiffuseIntensity = 1;
            settings.antiAliasing.method = AntiAliasingMethod::Disabled;
        }
        Json row{{"label", label}, {"litChangedPixels", changedPixels(lit, off)}, {"indirectPixels", count},
            {"firstFrameChangedPixels", changedPixels(first, off)}, {"timedFrames", durations.size()}};
        if (!dxrDispatchTimes.empty()) {
            std::sort(dxrDispatchTimes.begin(), dxrDispatchTimes.end());
            row["medianDxrDispatchMs"] = dxrDispatchTimes[dxrDispatchTimes.size()/2];
        }
        row["timedDxrDispatches"] = dxrDispatchTimes.size();
        row["wallMsPerFrame"] = wallMs;
        for (auto& [name, values] : passTimes) {
            std::sort(values.begin(), values.end());
            row["medianGpuPassMs"][name] = values[values.size()/2];
        }
        if (!durations.empty()) row["medianGpuFrameMs"] = durations[durations.size()/2];
        report["runs"].push_back(row);
        write(output / "raster-gi.json", report.dump(2));
        std::cout << "PASS " << label << " " << row.dump() << std::endl;
    };
    for (bool hardware : {false, true}) {
        if (hardware && !testHardware) continue;
        for (auto method : {GlobalIlluminationMethod::ScreenSpace, GlobalIlluminationMethod::ProbeGrid,
                GlobalIlluminationMethod::Hybrid})
            for (auto quality : {GlobalIlluminationQuality::Low, GlobalIlluminationQuality::Medium, GlobalIlluminationQuality::High})
                test(method, hardware, quality);
    }
    // In the Cornell fixture recolour a single wall. Measure on neutral receivers
    // selected from the G-buffer so the changed wall's own pixels cannot pass.
    if (wall != world.actors.end()) {
        const auto* original = assets.findMaterial(wall->mesh.materialId);
        require(original != nullptr, "Cornell colour-transfer fixture is missing the red wall material.");
        auto donor = *original;
        gi.indirectSpecular = false;
        settings.debugView = 3;
        const auto normals = frame(true);
        settings.debugView = 6;
        const auto metallic = frame(true);
        Mask neutral(width * height, 0);
        // The authored floor is neutral plaster with its normal facing up.
        // Include the floor/wall contact region, exclude the reflective spheres.
        for (unsigned y = height/2; y < height-2; ++y)
            for (unsigned x = 2; x < width-2; ++x) {
                const auto i = (y*width+x)*4;
                neutral[y*width+x] = normals[i+1] >= 254 &&
                    std::abs(int(normals[i])-128) < 3 && std::abs(int(normals[i+2])-128) < 3 && metallic[i] < 30;
            }
        require(maskCount(neutral) > 1000, "Cornell fixture has no neutral receiver ROI.");
        draft = &donor;
        settings.debugView = 11;
        gi.screenSpaceQuality = gi.probeQuality = GlobalIlluminationQuality::Medium;
        for (bool hardware : {false, true}) {
            if (hardware && !testHardware) continue;
            for (auto method : {GlobalIlluminationMethod::ScreenSpace, GlobalIlluminationMethod::ProbeGrid}) {
                if (hardware && method == GlobalIlluminationMethod::ScreenSpace) continue;
                gi.method = method;
                settings.hardwareRayTracing = hardware;
                auto sample = [&](float red, float blue) {
                    donor.baseColor[0] = red; donor.baseColor[1] = 0.04f; donor.baseColor[2] = blue;
                    Pixels pixels;
                    for (unsigned i = 0; i < 24; ++i) pixels = frame(i == 23);
                    return meanColour(pixels, neutral);
                };
                const auto red = sample(.78f, .04f);
                const auto blue = sample(.04f, .78f);
                const auto label = method == GlobalIlluminationMethod::ScreenSpace ? "ssgi" : hardware ? "dxr-ddgi" : "screen-ddgi";
                report["receiverTint"][label] = {{"redWall", red}, {"blueWall", blue}, {"receiverPixels", maskCount(neutral)}};
                write(output / "raster-gi.json", report.dump(2));
                require(red[0] > blue[0] + 0.0003 && blue[2] > red[2] + 0.0003,
                    std::string(label) + " neutral receivers did not respond to wall colour.");
            }
        }
        draft = nullptr;

        const auto mirror = std::find_if(world.actors.begin(), world.actors.end(),
            [](const auto& actor) { return actor.name == "Mirror sphere" && actor.visible; });
        if (mirror != world.actors.end()) {
            Mask metal(width * height, 0);
            for (std::size_t pixel = 0; pixel < metal.size(); ++pixel)
                metal[pixel] = metallic[pixel * 4] == 255 ? 1 : 0;
            metal = erodeMask(metal, width, height, 2);
            const auto metalPixels = maskCount(metal);
            require(metalPixels > 1000, "Cornell reflection fixture needs visible pure-metal receivers.");

            const auto savedGi = gi;
            const auto savedHardware = settings.hardwareRayTracing;
            const auto savedHardwareReflections = settings.hardwareRayTracingReflections;
            const GlobalIlluminationSettings defaults;
            gi.method = GlobalIlluminationMethod::ProbeGrid;
            gi.screenSpaceQuality = GlobalIlluminationQuality::Custom;
            gi.indirectDiffuseIntensity = 1.0f;
            const auto paintWall = [&](const std::array<float, 3>& color) {
                std::copy(color.begin(), color.end(), donor.baseColor);
            };
            const auto checkPasses = [&](const char* label, bool probes, bool specular, bool hardware) {
                const bool dxrProbes = probes && hardware;
                const bool dxrReflections = specular && hardware && settings.hardwareRayTracingReflections;
                const bool screenProbes = probes && !hardware;
                const bool screenReflections = specular && !dxrReflections;
                const auto dispatches = renderer.hardwareRayTracingDispatchCount();
                auto pixels = frame(true);
                const auto& actual = renderer.globalIlluminationStatus();
                const auto& features = renderer.renderFeatures();
                require(actual.effective == (probes || specular ? GlobalIlluminationMethod::ProbeGrid :
                            GlobalIlluminationMethod::Disabled) &&
                        actual.usesHardwareProbeTrace == dxrProbes &&
                        actual.usesScreenSpaceProbes == screenProbes &&
                        actual.usesHardwareReflections == dxrReflections &&
                        actual.usesScreenSpaceReflections == screenReflections &&
                        features.isActive(RenderFeature::ProbeGridGI) == probes &&
                        features.isActive(RenderFeature::HardwareReflections) == dxrReflections,
                    std::string(label) + " contribution status disagrees with the requested paths: " + actual.reason);
                require(declaresPass(RenderPassKind::ProbeRayTrace) == screenProbes &&
                        declaresPass(RenderPassKind::ScreenSpaceGiSpecular) == screenReflections &&
                        declaresPass(RenderPassKind::HardwareTransport) == (dxrProbes || dxrReflections) &&
                        !declaresPass(RenderPassKind::ScreenSpaceGi) && !declaresPass(RenderPassKind::HardwareResolve),
                    std::string(label) + " scheduled an unexpected Deferred GI pass.");
                require(renderer.hardwareRayTracingDispatchCount() - dispatches ==
                        static_cast<unsigned>(dxrProbes) + static_cast<unsigned>(dxrReflections),
                    std::string(label) + " issued an unexpected number of DXR dispatches.");
                return pixels;
            };
            struct ReflectionCase { const char* label; bool hardware, dxrReflection; };
            for (const auto& [label, hardware, dxrReflection] :
                {ReflectionCase{"screen-ssr", false, false}, ReflectionCase{"dxr-ssr", true, false},
                 ReflectionCase{"dxr-dxr", true, true}}) {
                if (hardware && !testHardware) continue;
                settings.hardwareRayTracing = hardware;
                settings.hardwareRayTracingReflections = dxrReflection;
                gi.indirectDiffuse = true;
                gi.indirectSpecular = true;
                const auto prefix = std::string("ddgi-") + label;
                settings.debugView = 0;
                draft = nullptr;
                gi.screenSpaceRadius = defaults.screenSpaceRadius;
                gi.screenSpaceSteps = defaults.screenSpaceSteps;
                gi.screenSpaceThickness = defaults.screenSpaceThickness;
                for (unsigned i = 0; i < 8; ++i) frame(false);
                savePixels(output / (prefix + "-default-lit.bmp"), checkPasses(label, true, true, hardware), width, height);

                // The fixed metal spheres reflect a wall outside the default 2 m SSR radius.
                gi.screenSpaceRadius = 8.0f;
                gi.screenSpaceSteps = kGiMaxScreenSpaceSteps;
                settings.debugView = 11;
                draft = &donor;
                paintWall({.78f, .04f, .04f});
                for (unsigned i = 0; i < 8; ++i) frame(false);
                const auto both = checkPasses(label, true, true, hardware);
                settings.debugView = 0;
                savePixels(output / (prefix + "-both-lit.bmp"), frame(true), width, height);
                settings.debugView = 11;
                gi.indirectDiffuse = false;
                const auto specularRed = checkPasses(label, false, true, hardware);
                paintWall({.04f, .04f, .78f});
                const auto specularBlue = checkPasses(label, false, true, hardware);

                const double reflectedRed = channelDifference(specularRed, specularBlue, metal, 0);
                const double reflectedBlue = channelDifference(specularBlue, specularRed, metal, 2);
                const double diffuseOnMetal = meanError(both, specularRed, metal);
                const double diffuseOnFloor = meanError(both, specularRed, neutral);
                report["ddgiReflections"][label] = {{"metalReceiverPixels", metalPixels},
                    {"redWallReflectionDelta", reflectedRed}, {"blueWallReflectionDelta", reflectedBlue},
                    {"diffuseToggleMetalMae", diffuseOnMetal}, {"diffuseToggleFloorMae", diffuseOnFloor},
                    {"ssrRadius", gi.screenSpaceRadius}, {"ssrSteps", gi.screenSpaceSteps},
                    {"ssrThickness", gi.screenSpaceThickness}};
                write(output / "raster-gi.json", report.dump(2));
                require(reflectedRed > 0.0003 && reflectedBlue > 0.0003,
                    std::string(label) + " pure metal did not reflect the wall's changed colour.");
                require(diffuseOnMetal < 0.001 && diffuseOnFloor > 0.001,
                    std::string(label) + " turning off indirect diffuse changed the metal reflection or left the floor unchanged.");
                savePixels(output / (prefix + "-specular-red.bmp"), specularRed, width, height);
                savePixels(output / (prefix + "-specular-blue.bmp"), specularBlue, width, height);

                settings.debugView = 12;
                checkPasses(label, true, false, hardware);
                require(declaresPass(RenderPassKind::GiDebugOverlay),
                    std::string(label) + " probe debug view did not render its overlay.");
                settings.debugView = 11;
                const auto resumed = checkPasses(label, false, true, hardware);
                require(meanError(specularBlue, resumed, metal) < 0.001,
                    std::string(label) + " reflections did not return after leaving probe debug.");

                gi.indirectDiffuse = true;
                gi.indirectSpecular = false;
                const auto diffuseOnly = checkPasses(label, true, false, hardware);
                const auto metalWithoutReflection = meanColour(diffuseOnly, metal);
                require(*std::max_element(metalWithoutReflection.begin(), metalWithoutReflection.end()) == 0 &&
                        visiblePixels(diffuseOnly) > 1000,
                    std::string(label) + " turning off reflections lost diffuse GI or left indirect light on pure metal.");

                gi.indirectDiffuse = false;
                settings.debugView = 0;
                const auto bothOff = checkPasses(label, false, false, hardware);
                require(meanError(bothOff, off, metal) < 0.001,
                    std::string(label) + " disabling both contributions changed direct lighting on metal.");
                std::cout << "PASS DDGI independent reflections " << label << " "
                          << report["ddgiReflections"][label].dump() << std::endl;
            }
            if (testHardware) {
                settings.hardwareRayTracing = settings.hardwareRayTracingReflections = true;
                settings.debugView = 0;
                draft = nullptr;
                struct TimingCase { const char* label; bool probes, reflections; };
                for (const auto& [label, probes, reflections] :
                    {TimingCase{"probes-only", true, false}, TimingCase{"reflections-only", false, true},
                     TimingCase{"probes-and-reflections", true, true}}) {
                    gi.indirectDiffuse = probes;
                    gi.indirectSpecular = reflections;
                    std::vector<double> durations;
                    auto lastFrameId = renderer.hardwareTransportTiming().frameId;
                    for (unsigned i = 0; i < 24; ++i) {
                        frame(false);
                        const auto timing = renderer.hardwareTransportTiming();
                        if (i < 8 || !timing.frameId || timing.frameId == lastFrameId ||
                            timing.probeUpdate != probes || timing.reflectionOnly != reflections ||
                            !std::isfinite(timing.gpuMs) || timing.gpuMs <= 0.0) continue;
                        durations.push_back(timing.gpuMs);
                        lastFrameId = timing.frameId;
                    }
                    auto& row = report["ddgiDxrTiming"][label];
                    row["timedFrames"] = durations.size();
                    if (!durations.empty()) {
                        std::sort(durations.begin(), durations.end());
                        row["medianGpuMs"] = durations[durations.size() / 2];
                    }
                }
                write(output / "raster-gi.json", report.dump(2));
            }
            gi = savedGi;
            settings.hardwareRayTracing = savedHardware;
            settings.hardwareRayTracingReflections = savedHardwareReflections;
            settings.debugView = 11;
            draft = nullptr;
        }
    }
    const auto revision = renderer.shaderRevision();
    require(!renderer.applyShaderSource("broken material !", error) && renderer.shaderRevision() == revision,
        "Invalid shader replaced the live pipeline.");
    settings.debugView = 11;
    require(visiblePixels(frame(true)) > 100, "GI image lost after failed hot compile.");
    constexpr char blackReceiver[] = "Surface EvaluateMaterial(float3 p,float3 n,Surface m){m.albedo=0;return m;}";
    require(renderer.applyShaderSource(blackReceiver, error) && renderer.shaderRevision() > revision, error);
    require(visiblePixels(frame(true), 1) == 0, "Hot-compiled black receivers still show diffuse GI.");
    require(renderer.reloadShaders(error) && renderer.shaderRevision() > revision, error);
    require(visiblePixels(frame(true)) > 100, "GI image lost after shader reload.");
    settings.debugView = 0;
    settings.hardwareRayTracing = false;
    settings.antiAliasing.method = AntiAliasingMethod::TAA;
    gi.method = GlobalIlluminationMethod::ScreenSpace;
    frame(false);
    frame(false);
    frame(false);
    const auto stable = renderer.antiAliasingStatus();
    gi.screenSpaceQuality = GlobalIlluminationQuality::Low;
    frame(false);
    require(renderer.antiAliasingStatus().historyRevision > stable.historyRevision,
        "Live SSGI tier edit retained stale TAA history.");
    settings.path = RenderPath::Forward;
    frame(false);
    require(renderer.globalIlluminationStatus().effective == GlobalIlluminationMethod::Disabled,
        "Unsupported Forward GI reported active.");
    const auto fallbackRevision = renderer.antiAliasingStatus().historyRevision;
    frame(false);
    frame(false);
    require(renderer.antiAliasingStatus().historyRevision == fallbackRevision &&
        renderer.antiAliasingStatus().accumulatedFrames >= 2, "Inactive Forward GI continually resets TAA.");
    report["validationErrors"] = renderer.validationErrorCount() - initialErrors;
    require(report["validationErrors"] == 0, "Graphics validation errors in raster GI runs.");
    report["passed"] = true;
    write(output / "raster-gi.json", report.dump(2));
}

void runSoftwareGiSmoke(rae::renderer::SceneRenderer& renderer, rae::renderer::SceneSettings settings,
    const rae::scene::World& world, const rae::assets::AssetLibrary& assets,
    const std::filesystem::path& output, unsigned width, unsigned height) {
    using namespace rae::renderer;
    constexpr unsigned settledFrame = 64;
    constexpr unsigned timingWindow = 16;
    const auto hasActor = [&world](const char* name) {
        return std::any_of(world.actors.begin(), world.actors.end(),
            [name](const auto& actor) { return actor.visible && actor.name == name; });
    };
    require(hasActor("Ceiling") && hasActor("Back wall") && world.environment.areaLight.enabled,
        "Software GI needs the Cornell fixture with its area light, ceiling and back wall.");
    std::filesystem::create_directories(output);
    std::string error;
    require(renderer.ensureSceneTargetSize(width, height, error), error);
    renderer.setDiagnosticsEnabled(true);
    const auto initialDispatches = renderer.hardwareRayTracingDispatchCount();
    settings.editorViewport = settings.viewportVisible = true;
    settings.offscreenTarget = false;
    settings.viewportX = settings.viewportY = 0;
    settings.viewportWidth = width;
    settings.viewportHeight = height;
    settings.path = RenderPath::Deferred;
    settings.rayTracing = false;
    settings.hardwareRayTracing = settings.hardwareRayTracingReflections = settings.hardwareRayTracingShadows = false;
    settings.giDebugExposureEv = 0;
    auto& gi = settings.globalIllumination;
    const auto effectiveProbeBudget = [&gi] {
        auto requested = gi;
        requested.method = GlobalIlluminationMethod::ProbeGrid;
        return resolveGiQuality(requested);
    }();
    auto screenBudget = gi;
    screenBudget.method = GlobalIlluminationMethod::ScreenSpace;
    screenBudget = resolveGiQuality(screenBudget);
    Json report{{"adapter", renderer.adapterName()}, {"width", width}, {"height", height},
        {"antiAliasing", antiAliasingMethodName(settings.antiAliasing.method)},
        {"diffuseIntensity", gi.indirectDiffuseIntensity}, {"probeHysteresis", gi.probeHysteresis},
        {"requestedProbeGrid", {gi.probeGridX, gi.probeGridY, gi.probeGridZ}},
        {"probeGridBudget", {effectiveProbeBudget.probeGridX, effectiveProbeBudget.probeGridY, effectiveProbeBudget.probeGridZ}},
        {"probeRayBudget", effectiveProbeBudget.probeRayCount}, {"ssgiRayBudget", screenBudget.screenSpaceRayCount},
        {"ssgiStepBudget", screenBudget.screenSpaceSteps}, {"screenSpaceRadius", gi.screenSpaceRadius},
        {"captures", Json::object()}, {"passed", false}};
    std::map<std::uint64_t, double> measuredGpuFrames;
    const unsigned settledProbePeriod = effectiveProbeBudget.probeHysteresis > 0.0f ? 4u : 1u;
    const auto frame = [&](const rae::scene::World& scene, unsigned index, const std::string& name,
                           unsigned expectedProbePeriod = 0) {
        TraceFrame trace;
        require(renderer.render(settings, scene, assets, error), error);
        const auto& diagnostic = renderer.diagnosticsFrame();
        if (diagnostic.gpuStatus == GpuTimingStatus::Ready && diagnostic.gpuFrameId)
            measuredGpuFrames.emplace(diagnostic.gpuFrameId, diagnostic.gpuTotalMs);
        const auto status = renderer.globalIlluminationStatus();
        require(status.effective == gi.method && !status.usesHardwareProbeTrace && !status.usesHardwareReflections,
            "Unexpected GI mode during software capture: " + status.reason);
        if (!name.empty()) {
            Pixels image;
            unsigned w = 0, h = 0;
            const bool read = renderer.readScenePixels(image, w, h, error);
            require(read && w == width && h == height, "Software GI readback: " + error);
            const auto filename = name + ".bmp";
            savePixels(output / filename, image, width, height);
            report["captures"][name] = {{"image", filename}, {"frame", index}, {"view", settings.debugView}};
            if (status.screenProbeUpdatePeriod) {
                report["captures"][name]["screenProbeUpdatePeriod"] = status.screenProbeUpdatePeriod;
                report["captures"][name]["screenProbeRayBudget"] = status.screenProbeRayBudget;
            }
            if (gi.method == GlobalIlluminationMethod::ProbeGrid && expectedProbePeriod != 0) {
                const auto columns = effectiveProbeBudget.probeGridX * effectiveProbeBudget.probeGridZ;
                const auto tracedColumns = expectedProbePeriod == 1 ? columns : 2 * ((columns + 3) / 4);
                const auto rayBudget = tracedColumns * effectiveProbeBudget.probeGridY * effectiveProbeBudget.probeRayCount;
                require(status.screenProbeUpdatePeriod == expectedProbePeriod && status.screenProbeRayBudget == rayBudget,
                    name + ": expected screen-probe update period " + std::to_string(expectedProbePeriod) +
                    " and ray budget " + std::to_string(rayBudget) + ", got " +
                    std::to_string(status.screenProbeUpdatePeriod) + " and " + std::to_string(status.screenProbeRayBudget));
            }
        }
        require(renderer.present(false, error), error);
    };
    try {
        gi.method = GlobalIlluminationMethod::Disabled;
        settings.debugView = 3;
        frame(world, 1, "normals");
        settings.debugView = 0;
        frame(world, 1, "lit-off");

        auto editedWorld = world;
        auto& editedLight = editedWorld.environment.areaLight;
        editedLight.center[0] += 0.5f;
        for (auto& channel : editedLight.radiance) channel *= 1.65f;
        report["lightEdit"] = {{"horizontalOffsetMetres", 0.5}, {"radianceMultiplier", 1.65}};
        for (const auto method : {GlobalIlluminationMethod::ProbeGrid, GlobalIlluminationMethod::ScreenSpace}) {
            const std::string label = method == GlobalIlluminationMethod::ProbeGrid ? "ddgi" : "ssgi";
            gi.method = method;
            gi.indirectDiffuse = true;
            gi.indirectSpecular = false;
            settings.debugView = 11;
            renderer.resetGlobalIllumination();
            const auto series = [&](const rae::scene::World& scene, const std::string& prefix) {
                for (unsigned i = 1; i <= settledFrame; ++i) {
                    const bool capture = i == 1 || i == 4 || i == 8 || i == 32 || i == settledFrame;
                    const auto suffix = (i < 10 ? "00" : "0") + std::to_string(i);
                    frame(scene, i, capture ? prefix + "-f" + suffix : std::string{}, i <= 8 ? 1u : settledProbePeriod);
                }
            };
            series(world, label + "-diffuse");
            // Keep live history while editing the light, as the editor does.
            series(editedWorld, label + "-light-edit");

            settings.debugView = 0;
            gi.indirectSpecular = true;
            renderer.resetGlobalIllumination();
            std::uint64_t lastTiming = 0;
            std::vector<double> times;
            std::map<std::string, std::vector<double>> passes;
            for (unsigned i = 1; i <= settledFrame; ++i) {
                const std::string name = i == 1 ? label + "-lit-f001" : i == settledFrame ? label + "-lit-f064" : "";
                frame(world, i, name, i == 1 ? 1u : settledProbePeriod);
                const auto& timing = renderer.diagnosticsFrame();
                if (i <= settledFrame - timingWindow || timing.gpuStatus != GpuTimingStatus::Ready ||
                    timing.gpuFrameId <= lastTiming) continue;
                lastTiming = timing.gpuFrameId;
                times.push_back(timing.gpuTotalMs);
                for (const auto& pass : timing.gpuPasses)
                    passes[pass.name].push_back(pass.gpuMs);
            }
            require(!times.empty(), label + " did not provide GPU timing samples.");
            const auto median = [](std::vector<double>& values) {
                std::sort(values.begin(), values.end());
                return values[values.size() / 2];
            };
            auto& timing = report["timing"][label];
            timing = {{"timedFrames", times.size()}, {"medianGpuFrameMs", median(times)}};
            for (auto& [name, values] : passes)
                timing["medianGpuPassMs"][name] = median(values);
            timing["peakGpuFrameMs"] = times.back();

            // Keep history live during the orbit. Capture masks at the same
            // camera positions so tests can exclude silhouettes and new surfaces.
            const auto savedYaw = settings.cameraYaw;
            const auto savedPitch = settings.cameraPitch;
            const auto savedPose = settings.cameraPose;
            settings.cameraPose.reset();
            std::vector<std::uint64_t> orbitFrameIds;
            for (unsigned i = 1; i <= 16; ++i) {
                settings.cameraYaw = savedYaw + 0.019f * static_cast<float>(i);
                settings.cameraPitch = savedPitch - 0.004f * static_cast<float>(i);
                frame(world, i, i == 8 || i == 16 ? label + "-orbit-" + std::to_string(i) : "", 1u);
                orbitFrameIds.push_back(renderer.diagnosticsFrame().frameId);
            }
            for (unsigned i = 1; i <= settledFrame; ++i)
                frame(world, i, i == settledFrame ? label + "-orbit-rest" : "", settledProbePeriod);
            std::vector<double> orbitTimes;
            for (auto id : orbitFrameIds) {
                const auto found = measuredGpuFrames.find(id);
                if (found != measuredGpuFrames.end()) orbitTimes.push_back(found->second);
            }
            timing["timedOrbitFrames"] = orbitTimes.size();
            if (!orbitTimes.empty()) {
                timing["medianOrbitGpuMs"] = median(orbitTimes);
                timing["peakOrbitGpuMs"] = orbitTimes.back();
            }
            gi.method = GlobalIlluminationMethod::Disabled;
            settings.debugView = 3;
            frame(world, 1, label + "-orbit-normals");
            gi.method = method;
            settings.cameraYaw = savedYaw;
            settings.cameraPitch = savedPitch;
            settings.cameraPose = savedPose;
            settings.debugView = 0;
            // Move the diffuse sphere along the red wall, then abruptly pull
            // it away. Normals at both poses identify newly exposed receivers.
            auto movingWorld = world;
            auto sphere = std::find_if(movingWorld.actors.begin(), movingWorld.actors.end(),
                [](const auto& actor) { return actor.name == "Silver sphere"; });
            require(sphere != movingWorld.actors.end(), "Moving receiver fixture needs the Silver sphere.");
            sphere->transform.position[0] = -1.90f;
            for (unsigned i = 1; i <= 16; ++i) {
                sphere->transform.position[2] = -0.25f + 0.04f * i;
                frame(movingWorld, i, "");
            }
            for (unsigned i = 1; i <= 32; ++i)
                frame(movingWorld, i, i == 32 ? label + "-occluded" : "", settledProbePeriod);
            sphere->transform.position[0] += 1.20f;
            sphere->transform.position[1] -= 0.65f;
            for (unsigned i = 1; i <= settledFrame; ++i)
                frame(movingWorld, i, i == 1 || i == 4 || i == settledFrame
                    ? label + "-revealed-" + std::to_string(i) : "", i <= 4 ? 1u : settledProbePeriod);
            gi.method = GlobalIlluminationMethod::Disabled;
            settings.debugView = 3;
            frame(movingWorld, 1, label + "-revealed-normals");
            sphere->transform.position[0] -= 1.20f;
            sphere->transform.position[1] += 0.65f;
            frame(movingWorld, 1, label + "-occluded-normals");
            gi.method = method;
            gi.indirectDiffuse = false;
            settings.debugView = 11;
            frame(world, 1, label + "-specular");
            std::cout << "PASS: software " << label << " frame sequence and light edit; "
                << timing.dump() << std::endl;
        }
        report["dxrDispatches"] = renderer.hardwareRayTracingDispatchCount() - initialDispatches;
        report["validationErrors"] = renderer.validationErrorCount();
        require(report["dxrDispatches"] == 0 && report["validationErrors"] == 0,
            "Software GI issued DXR work or reported GPU validation errors.");
        report["passed"] = true;
        write(output / "software-gi.json", report.dump(2));
    } catch (const std::exception& failure) {
        report["failure"] = failure.what();
        report["validationErrors"] = renderer.validationErrorCount();
        write(output / "software-gi.json", report.dump(2));
        throw;
    }
}
