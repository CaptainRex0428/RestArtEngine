// A single path check, WIC decode and timestamp drive both uploads. A cached
// raster-only image is decoded once more when first used by a ray.
MaterialImage& materialTexture(const assets::MaterialNode& node, bool forRay = false) {
    auto& image = materialImages[{node.texture, node.srgb}];
    const auto now = Clock::now();
    image.lastUsed = now;
    image.lastUsedEpoch = usageEpoch;
    const bool ready = image.texture && (!forRay || image.rayTexture);
    if (ready && now < image.nextCheck) return image;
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
    if (ready && image.stamp == stamp) return image;
    platform::windows::DecodedImage decoded;
    std::string message;
    const std::array<std::uint8_t, 4> magenta{255, 0, 255, 255};
    if (inside && !ec && platform::windows::decodeImage(resolved, decoded, message)) {
        if (!image.texture || image.stamp != stamp || image.texture == missingMaterialImage)
            image.texture = rhiDevice->uploadRgba8(decoded.width, decoded.height, decoded.pixels, node.texture, node.srgb);
    } else {
        if (!missingMaterialImage) {
            missingMaterialImage = rhiDevice->uploadRgba8(1, 1, std::as_bytes(std::span(magenta)), "Missing material texture");
        }
        image.texture = missingMaterialImage;
        rae::diagnostics::runtimeDiagnostics().log(rae::diagnostics::MessageSeverity::Warning,
            "Material", "Cannot load material texture " + node.texture + (message.empty() ? "" : ": " + message));
    }
    image.stamp = stamp;
    image.revision = ++materialImageRevision;
    image.rayTexture.reset();
    if (forRay) {
        image.rayTexture = decoded.pixels.empty()
            ? hardwareRayTracing->createGraphTexture(1, 1, std::as_bytes(std::span(magenta)), false, message)
            : hardwareRayTracing->createGraphTexture(decoded.width, decoded.height, decoded.pixels, node.srgb, message);
        if (!image.rayTexture) throw std::runtime_error(node.texture + ": " + message);
    }
    return image;
}

GraphBinding& prepareGraphBinding(assets::AssetId id, const assets::MaterialGraph& graph) {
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
        candidate.revision = ++graphBindingRevision;
        binding = std::move(candidate);
    }
    binding.lastUsed = Clock::now();
    binding.lastUsedEpoch = usageEpoch;
    return binding;
}

void bindMaterialGraph(assets::AssetId id, const assets::MaterialGraph& graph) {
    auto& binding = prepareGraphBinding(id, graph);
    rhi::MaterialTextures textures{};
    for (unsigned slot = 0; slot < binding.sampleCount; ++slot)
        textures[slot] = materialTexture(graph.nodes[binding.sampleNodes[slot]]).texture;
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

// Use only drawn sections, including off-screen Actors that may appear in a
// reflection. Tool previews never replace the main view's table or its history.
using VisibleGraphs = std::map<assets::AssetId, const assets::MaterialAsset*>;

std::string graphComputeDiagnostic(const VisibleGraphs& visible, const std::string& compiler) const {
    // DXIL validation reports a derivative in every inlined call site, often
    // without the original #line label. Keep that full log out of the panel.
    const bool derivatives = compiler.find("Derivatives in CS") != std::string::npos;
    std::string nodeLabels;
    for (const auto& [id, material] : visible) {
        const auto& nodes = material->graph.nodes;
        for (std::size_t i = 0; i < nodes.size() && nodeLabels.size() < 180; ++i) {
            const auto& node = nodes[i];
            if (node.op != assets::MaterialOp::CustomHlsl) continue;
            if (derivatives && node.code.find("ddx") == std::string::npos &&
                node.code.find("ddy") == std::string::npos && node.code.find("fwidth") == std::string::npos)
                continue;
            if (!nodeLabels.empty()) nodeLabels += ", ";
            nodeLabels += "'" + (material->name.empty() ? std::to_string(id) : material->name) +
                "' node " + std::to_string(i + 1);
        }
    }
    if (!nodeLabels.empty()) nodeLabels += ". ";
    return "Material graph cannot execute in a DXR compute shader. " + nodeLabels + (derivatives
        ? "Screen-space derivatives (ddx, ddy or fwidth) require pixel shading. Raster output retained."
        : compiler.substr(0, 360));
}

std::string prepareRayMaterials(const VisibleGraphs& visible) {
    try {
        if (!visible.empty()) rayMaterialLastUsed = Clock::now();
        std::vector<std::uint64_t> key;
        for (const auto& [id, material] : visible) {
            const auto& binding = prepareGraphBinding(id, material->graph);
            key.insert(key.end(), {id, binding.revision, binding.sampleCount});
            for (unsigned slot = 0; slot < binding.sampleCount; ++slot) {
                const auto& node = binding.graph.nodes[binding.sampleNodes[slot]];
                key.push_back(materialTexture(node, true).revision);
            }
        }
        if (key != rayMaterialKey) {
            d3d12::MaterialTable next;
            GraphFunctions functions;
            std::unordered_map<std::string, unsigned> bodies;
            std::unordered_map<const d3d12::GraphTexture*, unsigned> slots;
            for (const auto& [id, material] : visible) {
                const auto& binding = graphBindings.at(id);
                next.indices.emplace(id, static_cast<unsigned>(next.programs.size()));
                auto& data = next.programs.emplace_back(binding.constants);
                for (unsigned i = 0; i < material->graph.nodes.size(); ++i) {
                    const auto& node = material->graph.nodes[i];
                    if (node.op == assets::MaterialOp::TextureSample) {
                        data.values[i].y = static_cast<float>(d3d12::maxRayGraphTextures);
                        if (node.texture.empty()) continue; // Unassigned samples are white.
                        const auto& image = materialImages.at({node.texture, node.srgb});
                        const auto [entry, inserted] = slots.emplace(image.rayTexture.get(), static_cast<unsigned>(slots.size()));
                        if (inserted) {
                            if (slots.size() > d3d12::maxRayGraphTextures)
                                return "Material graph exceeds the DXR scene texture limit of " +
                                    std::to_string(d3d12::maxRayGraphTextures) + ".";
                            next.textures.push_back(image.rayTexture);
                        }
                        data.values[i].y = static_cast<float>(entry->second);
                    } else if (node.op == assets::MaterialOp::CustomHlsl) {
                        const auto [entry, inserted] = bodies.emplace(assets::materialHlslBody(node), static_cast<unsigned>(bodies.size()));
                        if (inserted) functions.add(entry->second, "DXR material " + std::to_string(id) +
                            " node " + std::to_string(i + 1), entry->first);
                        data.values[i].x = static_cast<float>(entry->second);
                    }
                }
            }
            if (!bodies.empty()) next.customSource = functions.finish();
            // A preview draw can repackage the same material with different
            // constants between scene frames. Only invalidate the rendered data.
            if (next.indices != rayMaterials.indices || next.programs.size() != rayMaterials.programs.size() ||
                next.textures != rayMaterials.textures ||
                next.customSource != rayMaterials.customSource ||
                (!next.programs.empty() && std::memcmp(next.programs.data(), rayMaterials.programs.data(),
                    next.programs.size() * sizeof(MaterialGraphConstants)) != 0)) {
                next.revision = rayMaterials.revision + 1;
                rayMaterials = std::move(next);
            }
            rayMaterialKey = std::move(key);
        }
        std::string message;
        if (!visible.empty() && !hardwareRayTracing->prepareGraphPipeline(shaderRoot, materialPath(),
                sceneSource, materialSource, rayMaterials.customSource, message))
            return graphComputeDiagnostic(visible, message);
        return {};
    } catch (const std::exception& exception) {
        return std::string("Material graph unavailable for DXR. ") + exception.what();
    }
}
