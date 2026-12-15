#pragma once

#include <RestArtEngine/Renderer/Rhi.h>

namespace rae::renderer {

// Screen-space editor overlay. The renderer supplies the selected geometry,
// the cached RHI pipelines and a viewport in scene texture coordinates. Each
// begin call leaves the pass open for the caller's inspected Draw commands.
class SelectionOutlinePass {
public:
    // Shared with the shader reflection check. No extra scene constants are
    // required for runtime frames without an editor selection.
    struct alignas(16) Constants {
        float color[4];
        float params[4]; // radius in pixels, viewport origin xy, front-object flag
    };
    static_assert(sizeof(Constants) == 32);

    void initialize(rhi::Device& device);
    // The first selection allocates the mask. A replacement is published only
    // after allocation succeeds. Neither draw writes to the loaded depth.
    void beginMasks(rhi::Device& device, rhi::CommandContext& commands, std::string_view name,
        const rhi::TextureHandle& sceneDepth, const rhi::Viewport& viewport);
    void beginComposite(rhi::CommandContext& commands, std::string_view name,
        const rhi::TextureHandle& sceneColor, const rhi::TextureHandle& sceneDepth,
        const rhi::Viewport& viewport, const float color[4], float thickness, bool frontObjects);
    [[nodiscard]] const rhi::TextureHandle& mask() const noexcept { return mask_; }

private:
    rhi::TextureHandle mask_;
    rhi::BufferHandle constants_;
};

} // namespace rae::renderer
