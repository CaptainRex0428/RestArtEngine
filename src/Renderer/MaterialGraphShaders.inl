// Raster uses the local node index. DXR needs one dispatch function covering
// every distinct node body that a ray in the scene can encounter.
struct GraphFunctions {
    std::string source = "#define RAE_GRAPH_CUSTOM_DEFINED 1\n";
    std::string dispatch = "float4 EvaluateGraphCustom(uint i, float4 A, float4 B, float4 C) {\n";
    void add(unsigned i, const std::string& label, const std::string& body) {
        const auto index = std::to_string(i);
        const auto name = "RaeMaterialNode" + index;
        source += "float4 " + name + "(float4 A, float4 B, float4 C) {\n#line 1 \"" +
            label + "\"\n" + body + "\n}\n";
        dispatch += "if (i == " + index + ") return " + name + "(A,B,C);\n";
    }
    std::string finish() const { return source + dispatch + "return A;\n}\n"; }
};

GraphProgram buildGraphProgram(const GraphCode& code) {
    GraphProgram program;
    program.lastUsed = Clock::now();
    GraphFunctions functions;
    for (unsigned i = 0; i < code.size(); ++i) {
        if (code[i].code.empty()) continue;
        assets::MaterialNode node;
        node.code = code[i].code;
        for (std::size_t slot = 0; slot < node.inputs.size(); ++slot) {
            const auto& [alias, type] = code[i].aliases[slot];
            node.inputs[slot] = {alias, type};
        }
        functions.add(i, "Material node " + std::to_string(i + 1), assets::materialHlslBody(node));
    }
    const auto source = functions.finish() + "#line 1 \"Private/Scene.hlsl\"\n" + sceneSource;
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
    const GraphCodeView code(graph.nodes);
    if (std::none_of(code.begin(), code.end(), [](const assets::MaterialNode& node) {
        return node.op == assets::MaterialOp::CustomHlsl;
    })) return nullptr;
    auto found = graphPrograms.find(code);
    if (found == graphPrograms.end()) {
        GraphCode owned;
        for (std::size_t i = 0; i < code.size(); ++i) {
            owned[i].code = GraphCodeLess::body(code, i);
            if (owned[i].code.empty()) continue;
            for (std::size_t slot = 0; slot < owned[i].aliases.size(); ++slot) {
                const auto [name, type] = GraphCodeLess::alias(code, i, slot);
                owned[i].aliases[slot] = {std::string(name), type};
            }
        }
        auto candidate = buildGraphProgram(owned);
        if (!candidate.error.empty())
            rae::diagnostics::runtimeDiagnostics().log(rae::diagnostics::MessageSeverity::Error, "Material", candidate.error);
        found = graphPrograms.emplace(std::move(owned), std::move(candidate)).first;
    }
    found->second.lastUsed = Clock::now();
    return &found->second;
}
