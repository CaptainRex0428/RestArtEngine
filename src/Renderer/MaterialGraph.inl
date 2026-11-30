// Per-draw raster material inputs, shared by the main view and tool previews.
rhi::TextureHandle materialTexture(const assets::MaterialNode& node) {
    auto& image = materialImages[{node.texture, node.srgb}];
    const auto now = Clock::now();
    image.lastUsed = now;
    image.lastUsedEpoch = usageEpoch;
    if (now < image.nextCheck) return image.texture;
    image.nextCheck = now + std::chrono::milliseconds(500);

    std::error_code ec;
    const auto path = materialTextureRoot / std::u8string(node.texture.begin(), node.texture.end());
    const auto root = std::filesystem::weakly_canonical(materialTextureRoot, ec);
    const auto resolved = std::filesystem::weakly_canonical(path, ec);
    const auto relative = resolved.lexically_relative(root);
    const bool inside = !materialTextureRoot.empty() && !ec && !relative.empty() &&
        !relative.is_absolute() && *relative.begin() != "..";
    const auto stamp = inside ? std::filesystem::last_write_time(resolved, ec) :
        std::filesystem::file_time_type::min();
    if (image.texture && image.stamp == stamp) return image.texture;
    platform::windows::DecodedImage decoded;
    std::string message;
    if (inside && !ec && platform::windows::decodeImage(resolved, decoded, message)) {
        image.texture = rhiDevice->uploadRgba8(decoded.width, decoded.height, decoded.pixels, node.texture, node.srgb);
    } else {
        if (!missingMaterialImage) {
            const std::array<std::uint8_t, 4> magenta{255, 0, 255, 255};
            missingMaterialImage = rhiDevice->uploadRgba8(1, 1, std::as_bytes(std::span(magenta)), "Missing material texture");
        }
        image.texture = missingMaterialImage;
        rae::diagnostics::runtimeDiagnostics().log(rae::diagnostics::MessageSeverity::Warning,
            "Material", "Cannot load material texture " + node.texture + (message.empty() ? "" : ": " + message));
    }
    image.stamp = stamp;
    ++materialImageRevision;
    return image.texture;
}

void bindMaterialGraph(assets::AssetId id, const assets::MaterialGraph& graph) {
    auto& binding = graphBindings[id];
    if (!binding.buffer || binding.graph != graph) {
        std::string error;
        if (!assets::validateMaterialGraph(graph, error)) throw std::runtime_error(error);
        GraphBinding candidate;
        candidate.graph = graph;
        auto& data = candidate.constants;
        data.program = XMUINT4(static_cast<unsigned>(graph.nodes.size()), graph.baseColor + 1,
            graph.roughness + 1, graph.metallic + 1);
        for (unsigned i = 0; i < graph.nodes.size(); ++i) {
            const auto& node = graph.nodes[i];
            data.instructions[i] = XMUINT4(static_cast<unsigned>(node.op), node.a + 1, node.b + 1, node.c + 1);
            auto& value = data.values[i];
            value = XMFLOAT4(node.value.data());
            if (node.op == assets::MaterialOp::UV || node.op == assets::MaterialOp::TextureSample)
                value.x = static_cast<float>(node.uvSet);
            if (node.op == assets::MaterialOp::Channel) value.x = static_cast<float>(node.channel);
            if (node.op == assets::MaterialOp::TextureSample) {
                value.y = static_cast<float>(assets::MaxMaterialTextures); // Unassigned sample is white.
                if (!node.texture.empty()) {
                    value.y = static_cast<float>(candidate.sampleCount);
                    candidate.sampleNodes[candidate.sampleCount++] = i;
                }
            }
            if (node.op == assets::MaterialOp::CustomHlsl) {
                for (std::size_t slot = 0; slot < node.inputs.size(); ++slot) {
                    const auto& input = node.inputs[slot];
                    if (!input.name.empty()) data.inputDefaults[i * node.inputs.size() + slot] = XMFLOAT4(input.value.data());
                }
            }
        }
        candidate.buffer = rhiDevice->createBuffer({sizeof(data), rhi::BufferUsage::Constant, false, "Material graph"},
            gpuBytes(&data, sizeof(data)));
        binding = std::move(candidate);
    }
    binding.lastUsed = Clock::now();
    binding.lastUsedEpoch = usageEpoch;
    rhi::MaterialTextures textures{};
    for (unsigned slot = 0; slot < binding.sampleCount; ++slot)
        textures[slot] = materialTexture(graph.nodes[binding.sampleNodes[slot]]);
    // A frame capture snapshots observed writes. Normal draws reuse the original upload.
    if (captureRequested) uploadConstants(binding.buffer, binding.constants);
    auto& commands = sceneCommands();
    commands.bindConstantBuffers(rhi::ShaderStage::Pixel, 11, std::span(&binding.buffer, 1));
    commands.bindMaterialTextures(textures);
}

void unbindMaterialGraph() {
    const rhi::BufferHandle empty;
    auto& commands = sceneCommands();
    commands.bindConstantBuffers(rhi::ShaderStage::Pixel, 11, std::span(&empty, 1));
    commands.bindMaterialTextures({});
}
