// Each custom node is a separate HLSL function. Only the material's two
// raster surface stages depend on this source; graph values stay in constants.
GraphProgram buildGraphProgram(const GraphCode& bodies) {
    GraphProgram program;
    program.lastUsed = Clock::now();
    std::string source = "#define RAE_GRAPH_CUSTOM_DEFINED 1\n";
    std::string dispatch = "float4 EvaluateGraphCustom(uint i, float4 A, float4 B, float4 C) {\n";
    for (unsigned i = 0; i < bodies.size(); ++i) {
        if (bodies[i].empty()) continue;
        const auto index = std::to_string(i);
        const auto name = "RaeMaterialNode" + index;
        source += "float4 " + name + "(float4 A, float4 B, float4 C) {\n#line 1 \"Material node " +
            std::to_string(i + 1) + "\"\n" + bodies[i] + "\n}\n";
        dispatch += "if (i == " + index + ") return " + name + "(A,B,C);\n";
    }
    source += dispatch + "return A;\n}\n#line 1 \"Private/Scene.hlsl\"\n" + sceneSource;
    try {
        for (unsigned i = 0; i < program.shaders.size(); ++i) {
            const char* entry = scenePixelEntries[i];
            ComPtr<ID3DBlob> blob;
            if (!compile(shaderRoot, materialPath(), source, materialSource, entry, "ps_5_0", blob, program.error))
                return program;
            program.shaders[i] = rhiDevice->createShader(rhi::ShaderStage::Pixel,
                gpuBytes(blob->GetBufferPointer(), blob->GetBufferSize()), entry);
            (void)graphicsPipeline(i, 0, 3, false, true, &program);
        }
    } catch (const std::exception& e) { program.error = e.what(); }
    return program;
}

GraphProgram* findGraphProgram(const assets::MaterialGraph& graph) {
    if (graph.nodes.size() > assets::MaxMaterialNodes) return nullptr;
    GraphCodeView code{};
    bool custom = false;
    for (std::size_t i = 0; i < graph.nodes.size(); ++i) {
        if (graph.nodes[i].op == assets::MaterialOp::CustomHlsl) {
            code[i] = graph.nodes[i].code;
            custom = true;
        }
    }
    if (!custom) return nullptr;
    auto found = graphPrograms.find(code);
    if (found == graphPrograms.end()) {
        GraphCode owned;
        std::copy(code.begin(), code.end(), owned.begin());
        auto candidate = buildGraphProgram(owned);
        if (!candidate.error.empty())
            rae::diagnostics::runtimeDiagnostics().log(rae::diagnostics::MessageSeverity::Error, "Material", candidate.error);
        found = graphPrograms.emplace(std::move(owned), std::move(candidate)).first;
    }
    found->second.lastUsed = Clock::now();
    return &found->second;
}
