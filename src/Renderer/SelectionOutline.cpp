#include <RestArtEngine/Renderer/SelectionOutline.h>

namespace rae::renderer {

void SelectionOutlinePass::initialize(rhi::Device& device) {
    constants_ = device.createBuffer({sizeof(Constants), rhi::BufferUsage::Constant, false, "Outline constants"});
}

void SelectionOutlinePass::beginMasks(rhi::Device& device, rhi::CommandContext& commands,
    std::string_view name, const rhi::TextureHandle& sceneDepth, const rhi::Viewport& viewport) {
    const auto& desc = sceneDepth->description();
    if (!mask_ || mask_->description().width != desc.width || mask_->description().height != desc.height)
        mask_ = device.createTexture({desc.width, desc.height, 1, rhi::Format::RGBA8Unorm, true, "Selection mask"});

    rhi::RenderPassDesc pass;
    pass.name = name;
    pass.colors = {{mask_, rhi::LoadOp::Clear}};
    pass.depth = rhi::DepthAttachment{sceneDepth, 0, rhi::LoadOp::Load};
    commands.beginRenderPass(pass);
    commands.setViewport(viewport);
}

void SelectionOutlinePass::beginComposite(rhi::CommandContext& commands, std::string_view name,
    const rhi::TextureHandle& sceneColor, const rhi::TextureHandle& sceneDepth,
    const rhi::Viewport& viewport, const float color[4], float thickness, bool frontObjects) {
    const Constants data{{color[0], color[1], color[2], color[3]},
        {thickness, viewport.x, viewport.y, frontObjects ? 1.0f : 0.0f}};
    commands.writeBuffer(constants_, std::as_bytes(std::span(&data, 1)));
    commands.bindConstantBuffers(rhi::ShaderStage::Pixel, 4, std::span(&constants_, 1));

    rhi::RenderPassDesc pass;
    pass.name = name;
    pass.colors = {{sceneColor, rhi::LoadOp::Load}};
    pass.reads = {{mask_, 5}, {sceneDepth, 6}};
    commands.beginRenderPass(pass);
    commands.setViewport(viewport);
}

} // namespace rae::renderer
