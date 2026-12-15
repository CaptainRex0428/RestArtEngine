#pragma once
#include <filesystem>
#include <nlohmann/json_fwd.hpp>
namespace rae::renderer { class SceneRenderer; }
void runCameraSmoke(rae::renderer::SceneRenderer&, const std::filesystem::path&);
void runSelectionEffectsSmoke(rae::renderer::SceneRenderer&, const std::filesystem::path&, nlohmann::json&);
