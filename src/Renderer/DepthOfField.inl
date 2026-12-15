// Included in SceneRenderer::Impl. The raster target may be a non-sampleable
// swapchain image or the input to AA. Only the snapshot can persist here.
rhi::TextureHandle dofSourceImage;

void copyDepthOfFieldSource(const rhi::TextureHandle& target) {
    const auto& desc = target->description();
    if (!dofSourceImage || dofSourceImage->description().width != desc.width ||
        dofSourceImage->description().height != desc.height || dofSourceImage->description().format != desc.format)
        dofSourceImage = rhiDevice->createTexture({desc.width, desc.height, 1, desc.format, true, "Depth of field source"});
    rhiDevice->copyTextureRegion(dofSourceImage, target, 0, 0, desc.width, desc.height);
}

void renderDepthOfField(std::string_view name, const rhi::TextureHandle& target,
    const rhi::Viewport& viewport, const camera::Lens& lens) {
    const auto& dof = lens.depthOfField;
    const float sensorHeight = dof.sensorHeightMm * .001f;
    const float focalLength = sensorHeight / (2 * std::tan(lens.verticalFovDegrees * .008726646259971648f));
    const float scale = .5f * focalLength * focalLength * viewport.height /
        (dof.fStop * (dof.focusDistance - focalLength) * sensorHeight);
    const DepthOfFieldConstants data{
        XMFLOAT4(viewport.x, viewport.y, viewport.width, viewport.height),
        XMFLOAT4(dof.focusDistance, scale, 24.0f, 0)};
    uploadConstants(dofBuffer, data);
    auto& commands = sceneCommands();
    commands.bindConstantBuffers(rhi::ShaderStage::Pixel, 0, std::span(&sceneBuffer, 1));
    commands.bindConstantBuffers(rhi::ShaderStage::Pixel, 8, std::span(&dofBuffer, 1));
    rhi::RenderPassDesc pass;
    pass.name = name;
    // Keep pixels outside the authored camera rectangle, including letterbox bars.
    pass.colors = {{target, rhi::LoadOp::Load}};
    pass.reads = {{dofSourceImage, 12}, {sceneDepthImage, 6}};
    commands.beginRenderPass(pass);
    commands.setViewport(viewport);
    drawRhiFullscreen(6, false);
}
