#pragma once

#include <filesystem>

namespace rae::renderer { class SceneRenderer; }
namespace rae::project { struct ProjectPaths; }

// In-memory fixtures and actual GPU readback exercise depth/cull states and
// camera submission culling. The caller owns serialized GPU test scheduling.
void runMaterialRenderStateSmoke(rae::renderer::SceneRenderer& renderer,
    const std::filesystem::path& outputDirectory);

void runMaterialGraphSmoke(rae::renderer::SceneRenderer& renderer,
    const rae::project::ProjectPaths& project, const std::filesystem::path& outputDirectory);
