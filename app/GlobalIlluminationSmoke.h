#pragma once

#include <filesystem>

namespace rae::renderer { class SceneRenderer; }

// Progressive convergence and realtime raster-consumer evidence use actual GPU
// images. All geometry/materials live in memory; source and size are restored.
void runGlobalIlluminationSmoke(rae::renderer::SceneRenderer& renderer,
    const std::filesystem::path& outputDirectory);


namespace rae::renderer { struct SceneSettings; }
namespace rae::scene { class World; }
namespace rae::assets { class AssetLibrary; }

void runMetalReflectionSmoke(rae::renderer::SceneRenderer& renderer, bool testHardware,
    const std::filesystem::path& output);

void runRealtimeGiSmoke(rae::renderer::SceneRenderer& renderer, rae::renderer::SceneSettings settings,
    const rae::scene::World& world, const rae::assets::AssetLibrary& assets,
    const std::filesystem::path& output);

void runWorldGiSmoke(rae::renderer::SceneRenderer& renderer, rae::renderer::SceneSettings settings,
    const rae::scene::World& world, const rae::assets::AssetLibrary& assets,
    const std::filesystem::path& output);

void runRasterGiSmoke(rae::renderer::SceneRenderer& renderer, rae::renderer::SceneSettings settings,
    const rae::scene::World& world, const rae::assets::AssetLibrary& assets,
    const std::filesystem::path& output);

void runSoftwareGiSmoke(rae::renderer::SceneRenderer& renderer, rae::renderer::SceneSettings settings,
    const rae::scene::World& world, const rae::assets::AssetLibrary& assets,
    const std::filesystem::path& output, unsigned width, unsigned height);
