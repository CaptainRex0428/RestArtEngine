// Pipeline variants share modules and are owned by the same device as targets
// and buffers. No native context is passed through this execution contract.
// Depth indices encode (compare * 2 + write). Both mask draws preserve scene depth.
static constexpr unsigned visibleOutlineDepth = 2u * static_cast<unsigned>(rhi::CompareOperation::LessEqual);
static constexpr unsigned hiddenOutlineDepth = 2u * static_cast<unsigned>(rhi::CompareOperation::Greater);

rhi::GraphicsPipelineHandle graphicsPipeline(unsigned shaderIndex,
    unsigned rasterIndex, unsigned depthIndex, bool fullscreen, bool hasDepth = true, GraphProgram* program = nullptr) {
    // 7 is the shadow pass with no pixel stage; 8..10 are AA shaders.
    if (shaderIndex >= pixelModules.size()) throw std::runtime_error("Unknown RHI scene pixel shader.");
    const auto key = std::make_tuple(shaderIndex, rasterIndex, depthIndex, fullscreen, hasDepth);
    auto& cache = program ? program->pipelines : graphicsPipelines;
    if (const auto found = cache.find(key); found != cache.end()) return found->second;
    rhi::GraphicsPipelineDesc description;
    description.vertexShader = fullscreen ? fullscreenModule : geometryModule;
    if (shaderIndex != 7) description.pixelShader = program ? program->shaders.at(shaderIndex) : pixelModules[shaderIndex];
    if (!fullscreen) description.attributes = {
        {"POSITION", 0, 0, 0, 3}, {"NORMAL", 0, 0, 12, 3},
        {"TEXCOORD", 0, 1, 0, 4}, {"TEXCOORD", 1, 1, 16, 4}};
    description.cullMode = rasterIndex / 2 == 1 ? rhi::CullMode::Front
        : rasterIndex / 2 == 2 ? rhi::CullMode::Back : rhi::CullMode::None;
    description.frontCounterClockwise = (rasterIndex & 1u) == 0;
    const auto comparison = depthIndex / 2;
    description.depthEnable = comparison != 8;
    description.depthWrite = description.depthEnable && (depthIndex & 1u);
    description.depthCompare = static_cast<rhi::CompareOperation>(std::min(comparison, 7u));
    if (hasDepth) description.depthFormat = rhi::Format::Depth32Float;
    if (shaderIndex == 15)
        description.colorFormats.assign(2, rhi::Format::RGBA16Float);
    else if (shaderIndex == 1)
        description.colorFormats.assign(4, rhi::Format::RGBA16Float);
    else if (shaderIndex == 9 || shaderIndex == 11 || shaderIndex == 12 || shaderIndex == 16 || shaderIndex == 17 || shaderIndex == 18 || shaderIndex == 19 || shaderIndex == 20) description.colorFormats = {rhi::Format::RGBA16Float};
    else if (shaderIndex == 13) description.colorFormats = {rhi::Format::RGBA8Unorm, rhi::Format::RGBA16Float};
    else if (shaderIndex != 7) description.colorFormats = {rhi::Format::RGBA8Unorm};
    description.name = fullscreen ? "Scene fullscreen pipeline" : "Scene mesh pipeline";
    if (shaderIndex == 4) {
        const bool visible = depthIndex == visibleOutlineDepth;
        description.colorWriteMask = visible ? rhi::ColorWriteMask::Red : rhi::ColorWriteMask::Green;
        description.name = visible ? "Visible selection" : "Occluded selection";
    } else if (shaderIndex == 5) {
        description.alphaBlend = true;
        description.name = "Selection composite";
    } else if (shaderIndex == 6) {
        description.name = "Screen-space depth of field";
    }
    auto graphicsState = rhiDevice->createGraphicsPipeline(description);
    cache.emplace(key, graphicsState);
    return graphicsState;
}

void bindRhiMaterialPipeline(const assets::MaterialAsset& material, bool mirrored, unsigned shader) {
    diagnosticVS = "Private/Scene.hlsl::VSMain";
    static constexpr const char* entries[] = {"PSForward", "PSGBuffer", "PSDeferred", "PSBackground", "PSOutlineMask", "PSOutlineComposite", "PSDepthOfField", "Depth-only (no pixel shader)"};
    diagnosticPS = shader < std::size(entries) ? entries[shader] : "Unknown";
    const auto rasterIndex = 2u * static_cast<unsigned>(material.effectiveCullMode()) + (mirrored ? 1u : 0u);
    auto comparison = static_cast<unsigned>(material.depthTest);
    if (comparison >= 9u) comparison = static_cast<unsigned>(assets::MaterialDepthTest::Less);
    const auto depthIndex = shader == 7 ? 3u : comparison * 2u + (material.depthWrite ? 1u : 0u);
    GraphProgram* program = nullptr;
    if (shader <= 1 && hasGraphOutput(material))
        program = findGraphProgram(material.graph);
    sceneCommands().bindGraphicsPipeline(graphicsPipeline(shader, rasterIndex, depthIndex, false, true,
        program && program->error.empty() ? program : nullptr));
}

void bindRhiMesh(const GpuMesh& mesh) {
    const rhi::VertexBufferBinding streams[] = {
        {mesh.vertexBuffer, static_cast<std::uint32_t>(sizeof(assets::MeshVertex)), 0},
        {mesh.uvBuffer ? mesh.uvBuffer : zeroUv,
            mesh.uvBuffer ? static_cast<std::uint32_t>(sizeof(meshAttributes::PackedUv)) : 0u, 0}};
    sceneCommands().bindVertexBuffers(0, streams);
    sceneCommands().bindIndexBuffer(mesh.indexBuffer);
}

void drawRhiFullscreen(unsigned shader, bool hasDepth) {
    diagnosticVS = "Private/Scene.hlsl::VSFullscreen";
    diagnosticPS = shader < pixelModules.size() && scenePixelEntries[shader] ?
        scenePixelEntries[shader] : "Unknown";
    sceneCommands().bindGraphicsPipeline(graphicsPipeline(shader, 0, 16, true, hasDepth));
    sceneCommands().draw(3);
    recordDraw(0, 0, 0, 0, 3);
}

template<class T> void uploadConstants(const rhi::BufferHandle& buffer, const T& value) {
    sceneCommands().writeBuffer(buffer, gpuBytes(&value, sizeof(value)));
}
