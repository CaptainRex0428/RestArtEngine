// Surface graph controls for the material workspace. Connections use earlier
// nodes, so every connection offered by the UI has an evaluation order.
namespace {
using assets::MaterialGraph;
using assets::MaterialInputDeclaration;
using assets::MaterialInputType;
using assets::MaterialNode;
using assets::MaterialOp;
constexpr const char* graphHlslSlots[] = {"A", "B", "C"};
constexpr const char* graphOpLabels[] = {
    "Scalar", "Color", "UV", "Texture sample", "Add", "Multiply", "Lerp", "Saturate", "Channel", "Custom HLSL"
};
std::string graphNodeLabel(const MaterialGraph& graph, int index) {
    const auto& node = graph.nodes[index];
    const char* op = graphOpLabels[static_cast<unsigned>(node.op)];
    return std::to_string(index + 1) + ". " + (node.name.empty() ? op : node.name);
}

void graphConnection(const char* label, const MaterialGraph& graph, int limit, int& source, const char* disconnected) {
    const std::string current = source < 0 ? (disconnected ? disconnected : "") : graphNodeLabel(graph, source);
    if (!ImGui::BeginCombo(label, current.c_str())) return;
    if (disconnected && ImGui::Selectable(disconnected, source == -1)) source = -1;
    for (int i = 0; i < limit; ++i) {
        ImGui::PushID(i);
        const auto item = graphNodeLabel(graph, i) + "###source";
        if (ImGui::Selectable(item.c_str(), source == i)) source = i;
        ImGui::PopID();
    }
    ImGui::EndCombo();
}

const char* hlslInputComponents(MaterialOp op) {
    switch (op) {
    case MaterialOp::Scalar:
    case MaterialOp::Channel: return ".x";
    case MaterialOp::Color:
    case MaterialOp::TextureSample: return ".rgb";
    case MaterialOp::UV: return ".xy";
    default: return "";
    }
}

void graphHlslInput(const char* input, const MaterialGraph& graph, int limit, int& source,
    const MaterialInputDeclaration& active) {
    std::string label = input;
    if (!active.name.empty()) label += " (" + active.name + ")";
    else if (source >= 0) label += hlslInputComponents(graph.nodes[source].op);
    label += "###";
    label += input;
    graphConnection(label.c_str(), graph, limit, source, active.name.empty() ? "Zero" : "Default value");
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (source >= 0)
            ImGui::SetTooltip("%s is the float4 result of %s.", input, graphNodeLabel(graph, source).c_str());
        else if (!active.name.empty())
            ImGui::SetTooltip("%s reads the default value for %s.", input, active.name.c_str());
        else
            ImGui::SetTooltip("%s is unconnected and reads as float4(0, 0, 0, 0).", input);
    }
}

bool graphHlslDeclaration(MaterialInputDeclaration& draft, MaterialInputDeclaration& active, bool connected,
    std::optional<std::array<float, 4>>& pendingDefault) {
    bool edited = textInput("HLSL name", draft.name);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("A name adds a typed variable for this slot. Leave it empty for the float4 slot alone.");
    int type = static_cast<int>(draft.type);
    ImGui::BeginDisabled(draft.name.empty());
    if (ImGui::Combo("Type", &type, "float\0float2\0float3\0float4\0")) {
        draft.type = static_cast<MaterialInputType>(type);
        edited = true;
    }
    ImGui::EndDisabled();
    const auto typeName = assets::materialInputTypeName(draft.type);
    if (!draft.name.empty()) ImGui::TextWrapped("%.*s %s", static_cast<int>(typeName.size()), typeName.data(), draft.name.c_str());
    const bool staged = draft.name != active.name || draft.type != active.type || pendingDefault.has_value();
    auto stagedValue = pendingDefault.value_or(active.value);
    auto& value = staged ? stagedValue : active.value;
    const int components = static_cast<int>(draft.type) + 1;
    ImGui::BeginDisabled(draft.name.empty() || (connected && !staged));
    const bool valueEdited = components == 1
        ? ImGui::DragFloat("Default value", value.data(), .01f)
        : ImGui::DragScalarN("Default value", ImGuiDataType_Float, value.data(), components, .01f);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (draft.name.empty()) ImGui::SetTooltip("Name the input to define a default value.");
        else if (connected) ImGui::SetTooltip("Unplug the slot to use the default value.");
        else if (staged) ImGui::SetTooltip("Compile the HLSL draft to preview this default value.");
        else ImGui::SetTooltip("Changes update the material preview immediately.");
    }
    if (valueEdited && staged) {
        if (stagedValue != active.value) pendingDefault = stagedValue;
        else pendingDefault.reset();
        edited = true;
    }
    return edited;
}

struct GraphHlslExample {
    const char* code = nullptr;
    bool namedInputs = false;
};

GraphHlslExample chooseGraphHlslExample() {
    if (ImGui::Button("Examples...")) ImGui::OpenPopup("HLSL examples");
    if (!ImGui::BeginPopup("HLSL examples")) return {};
    ImGui::TextDisabled("Load into the HLSL draft");
    GraphHlslExample example;
    if (ImGui::MenuItem("Constant blue")) example.code = "return float4(0.05, 0.25, 0.8, 1.0);";
    if (ImGui::MenuItem("Pass through A")) example.code = "return A;";
    if (ImGui::MenuItem("Scale A by B.x")) example.code = "return float4(A.rgb * B.x, A.a);";
    if (ImGui::MenuItem("Blend A and B by C.x")) example.code = "return lerp(A, B, saturate(C.x));";
    if (ImGui::MenuItem("Named Tint and Strength"))
        example = {"float3 paint = Tint * Strength;\nreturn float4(paint, 1.0);", true};
    ImGui::EndPopup();
    return example;
}

bool graphImageExtension(std::filesystem::path file) {
    auto ext = file.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) {
        return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    });
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".bmp" ||
        ext == L".tif" || ext == L".tiff";
}

bool insideFolder(const std::filesystem::path& relative) {
    return !relative.empty() && !relative.has_root_path() && *relative.begin() != ".." && relative != ".";
}

std::filesystem::path pickMaterialImage(const std::filesystem::path& root) {
    wchar_t file[32768]{};
    OPENFILENAMEW dialog{sizeof(dialog)};
    dialog.hwndOwner = GetActiveWindow();
    dialog.lpstrFile = file;
    dialog.nMaxFile = static_cast<DWORD>(std::size(file));
    dialog.lpstrTitle = L"Choose material texture";
    dialog.lpstrInitialDir = root.c_str();
    dialog.lpstrFilter = L"Material images\0*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff\0\0";
    dialog.Flags = OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST;
    return GetOpenFileNameW(&dialog) ? std::filesystem::path(file) : std::filesystem::path();
}

std::string importGraphImage(const std::filesystem::path& source, const project::ProjectPaths& project) {
    namespace fs = std::filesystem;
    const auto content = fs::canonical(project.contentRoot);
    const auto image = fs::canonical(source);
    if (!fs::is_regular_file(image) || !graphImageExtension(image))
        throw std::runtime_error("Choose a PNG, JPEG, BMP or TIFF image.");
    // relative() uses the platform's path rules and resolves symlinks.
    const auto existing = fs::relative(image, content);
    if (insideFolder(existing)) return pathText(existing);
    const auto folder = fs::weakly_canonical(content / "Textures");
    const auto engine = fs::weakly_canonical(project.engineRoot / "Content");
    if (!insideFolder(fs::relative(folder, content)) || folder == engine || insideFolder(fs::relative(folder, engine)))
        throw std::runtime_error("The Textures folder must be inside project Content.");
    fs::create_directories(folder);
    for (unsigned n = 0;; ++n) {
        const auto name = n ? image.stem().wstring() + L"_" + std::to_wstring(n) + image.extension().wstring()
                            : image.filename().wstring();
        const auto destination = folder / name;
        std::error_code error;
        if (fs::copy_file(image, destination, fs::copy_options::none, error))
            return pathText(fs::relative(destination, content));
        if (error != std::errc::file_exists)
            throw fs::filesystem_error("Could not import the texture", image, destination, error);
    }
}

void listGraphImages(const std::filesystem::path& root, std::vector<std::string>& images) {
    namespace fs = std::filesystem;
    images.clear();
    const auto content = fs::canonical(root);
    for (const auto& item : fs::recursive_directory_iterator(content, fs::directory_options::skip_permission_denied)) {
        if (!graphImageExtension(item.path()) || !item.is_regular_file()) continue;
        const auto relative = fs::relative(item.path(), content);
        if (insideFolder(relative)) images.push_back(pathText(relative));
    }
    std::sort(images.begin(), images.end());
}
} // namespace

void SceneEditor::resetGraphEditor() {
    graphUndo_.clear();
    graphCodeDrafts_.clear();
    graphDiagnostics_.clear();
    graphSelectedNode_ = -1;
}

void SceneEditor::restoreDraftGraph(const assets::MaterialGraph& graph) {
    materialDraft_.graph = graph;
    const auto* applied = assets_.findMaterial(selectedMaterial_);
    materialDraftDirty_ = !graphCodeDrafts_.empty() || !applied || applied->graph != graph || applied->name != materialDraft_.name ||
        !std::equal(std::begin(applied->baseColor), std::end(applied->baseColor), std::begin(materialDraft_.baseColor)) ||
        applied->roughness != materialDraft_.roughness || applied->metallic != materialDraft_.metallic ||
        applied->grid != materialDraft_.grid || applied->effectiveCullMode() != materialDraft_.effectiveCullMode() ||
        applied->depthWrite != materialDraft_.depthWrite || applied->depthTest != materialDraft_.depthTest;
    graphSelectedNode_ = std::min(graphSelectedNode_, static_cast<int>(graph.nodes.size()) - 1);
}

void SceneEditor::drawMaterialGraph(renderer::SceneRenderer& renderer) {
    auto& graph = materialDraft_.graph;
    ImGui::PushID("SurfaceGraphControls");
    const bool shortcuts = materialWindowFocused_ && graphCodeDrafts_.empty() &&
        !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive() &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    ImGui::BeginDisabled(!graphUndo_.canUndo() || !graphCodeDrafts_.empty());
    if (ImGui::Button("Undo") || (shortcuts && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Z))) graphUndo_.undo();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!graphUndo_.canRedo() || !graphCodeDrafts_.empty());
    if (ImGui::Button("Redo") || (shortcuts && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Y))) graphUndo_.redo();
    ImGui::EndDisabled();

    const auto before = graph;
    const int count = static_cast<int>(graph.nodes.size());
    const auto samples = std::count_if(graph.nodes.begin(), graph.nodes.end(),
        [](const MaterialNode& n) { return n.op == MaterialOp::TextureSample; });
    ImGui::SameLine();
    ImGui::BeginDisabled(graph.nodes.size() >= assets::MaxMaterialNodes);
    if (ImGui::Button("Add node")) ImGui::OpenPopup("Add graph node");
    if (ImGui::BeginPopup("Add graph node")) {
        for (std::size_t i = 0; i < std::size(graphOpLabels); ++i) {
            const auto op = static_cast<MaterialOp>(i);
            const bool needsInput = op >= MaterialOp::Add && op != MaterialOp::CustomHlsl;
            const bool enabled = (!needsInput || count > 0) &&
                (op != MaterialOp::TextureSample || samples < static_cast<int>(assets::MaxMaterialTextures));
            if (ImGui::MenuItem(graphOpLabels[i], nullptr, false, enabled)) {
                MaterialNode node;
                node.op = op;
                node.name = graphOpLabels[i];
                if (needsInput) node.a = graphSelectedNode_ >= 0 ? graphSelectedNode_ : count - 1;
                if (op == MaterialOp::Add || op == MaterialOp::Multiply || op == MaterialOp::Lerp)
                    node.b = count - 1;
                if (op == MaterialOp::Lerp) node.c = count - 1;
                if (op == MaterialOp::CustomHlsl) {
                    node.code = "return A;";
                    node.a = graphSelectedNode_;
                }
                graph.nodes.push_back(std::move(node));
                if (op != MaterialOp::CustomHlsl || renderer.prepareMaterialGraph(graph, graphDiagnostics_))
                    graphSelectedNode_ = count;
                else graph.nodes.pop_back();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%zu / %zu", graph.nodes.size(), assets::MaxMaterialNodes);

    const int size = static_cast<int>(graph.nodes.size());
    ImGui::SeparatorText("Surface outputs");
    ImGui::PushItemWidth(std::clamp(ImGui::GetContentRegionAvail().x * .62f, 90.f, 280.f));
    graphConnection("Base color (RGB)", graph, size, graph.baseColor, "Material base color");
    graphConnection("Roughness (R)", graph, size, graph.roughness, "Material roughness");
    graphConnection("Metallic (R)", graph, size, graph.metallic, "Material metallic");
    ImGui::PopItemWidth();
    if (size) {
        graphSelectedNode_ = std::clamp(graphSelectedNode_, 0, size - 1);
        ImGui::SeparatorText("Nodes");
        const bool columns = ImGui::GetContentRegionAvail().x >= 490.f && ImGui::BeginTable("GraphNodes", 2,
            ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV);
        if (columns) {
            ImGui::TableSetupColumn("Nodes", ImGuiTableColumnFlags_WidthStretch, 1.f);
            ImGui::TableSetupColumn("Node properties", ImGuiTableColumnFlags_WidthStretch, 1.65f);
            ImGui::TableNextRow(); ImGui::TableSetColumnIndex(0);
        }
        for (int i = 0; i < size; ++i) {
            ImGui::PushID(i);
            const auto label = graphNodeLabel(graph, i) + "###node";
            if (ImGui::Selectable(label.c_str(), graphSelectedNode_ == i)) graphSelectedNode_ = i;
            ImGui::PopID();
        }
        if (columns) ImGui::TableSetColumnIndex(1);
        else ImGui::Separator();
        const int index = graphSelectedNode_;
        auto& node = graph.nodes[index];
        ImGui::PushID(index);
        ImGui::TextDisabled("%s", graphOpLabels[static_cast<unsigned>(node.op)]);
        ImGui::PushItemWidth(std::clamp(ImGui::GetContentRegionAvail().x * .62f, 70.f, 250.f));
        textInput("Node name", node.name);
        switch (node.op) {
        case MaterialOp::Scalar: ImGui::DragFloat("Value", &node.value[0], .01f); break;
        case MaterialOp::Color: ImGui::ColorEdit4("Value", node.value.data()); break;
        case MaterialOp::UV:
        case MaterialOp::TextureSample: {
            if (node.op == MaterialOp::TextureSample) {
                if (ImGui::BeginCombo("Image", node.texture.empty() ? "White (unbound)" : node.texture.c_str())) {
                    if (ImGui::IsWindowAppearing()) {
                        try { listGraphImages(project_.contentRoot, graphImages_); }
                        catch (const std::exception& e) { status_ = e.what(); }
                    }
                    if (ImGui::Selectable("White (unbound)", node.texture.empty())) node.texture.clear();
                    for (const auto& image : graphImages_) {
                        if (ImGui::Selectable(image.c_str(), node.texture == image)) node.texture = image;
                    }
                    ImGui::EndCombo();
                }
                if (ImGui::Button("Browse image...")) {
                    const auto picked = pickMaterialImage(project_.contentRoot);
                    if (!picked.empty()) {
                        try { node.texture = importGraphImage(picked, project_); }
                        catch (const std::exception& e) { status_ = e.what(); }
                    }
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Files outside this project are copied into Content/Textures.");
                ImGui::Checkbox("sRGB color", &node.srgb);
                graphConnection("Coordinates", graph, index, node.a, "Mesh UV");
            }
            if (node.op == MaterialOp::UV || node.a < 0) {
                int uv = static_cast<int>(node.uvSet);
                if (ImGui::Combo("UV channel", &uv, "UV0\0UV1\0UV2\0UV3\0")) node.uvSet = static_cast<unsigned>(uv);
            }
            break;
        }
        case MaterialOp::CustomHlsl: {
            const std::array links{&node.a, &node.b, &node.c};
            const auto pending = graphCodeDrafts_.find(index);
            auto draft = pending == graphCodeDrafts_.end() ? GraphHlslDraft{node.code, node.inputs, {}} : pending->second;
            for (std::size_t slot = 0; slot < links.size(); ++slot)
                graphHlslInput(graphHlslSlots[slot], graph, index, *links[slot], node.inputs[slot]);
            bool declarationEdited = false;
            std::string signature;
            for (std::size_t slot = 0; slot < links.size(); ++slot) {
                const auto& input = draft.inputs[slot];
                if (slot) signature += ", ";
                signature += input.name.empty() ? "float4" : assets::materialInputTypeName(input.type);
                signature += ' ';
                signature += input.name.empty() ? graphHlslSlots[slot] : input.name;
            }
            ImGui::TextWrapped("Inputs (%s) -> float4", signature.c_str());
            if (ImGui::TreeNode("Input names and defaults")) {
                ImGui::TextWrapped("Use names and types in the HLSL body. Compile to apply declaration changes.");
                for (std::size_t slot = 0; slot < links.size(); ++slot) {
                    ImGui::PushID(graphHlslSlots[slot]);
                    ImGui::SeparatorText(graphHlslSlots[slot]);
                    declarationEdited |= graphHlslDeclaration(draft.inputs[slot], node.inputs[slot],
                        *links[slot] >= 0, draft.pendingDefaults[slot]);
                    ImGui::PopID();
                }
                ImGui::TreePop();
            }
            const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("HLSL body (returns float4)");
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Type or press Ctrl+Space for HLSL hints.");
            const auto& style = ImGui::GetStyle();
            const float examplesWidth = ImGui::CalcTextSize("Examples...").x + 2 * style.FramePadding.x;
            if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + examplesWidth <= right) ImGui::SameLine();
            const auto example = chooseGraphHlslExample();
            if (example.code) draft.code = example.code;
            if (example.namedInputs) {
                draft.inputs[0].name = "Tint";
                draft.inputs[0].type = MaterialInputType::Float3;
                draft.inputs[1].name = "Strength";
                draft.inputs[1].type = MaterialInputType::Float;
                draft.inputs[2].name.clear();
                draft.pendingDefaults[0] = std::array{.05f, .25f, .8f, 1.f};
                draft.pendingDefaults[1] = std::array{1.f, 0.f, 0.f, 0.f};
            }
            std::array<std::string, 3> sources;
            HlslHintInputs declarations;
            for (std::size_t slot = 0; slot < links.size(); ++slot) {
                const auto& input = draft.inputs[slot];
                const int link = *links[slot];
                sources[slot] = link >= 0 ? graphNodeLabel(graph, link)
                    : input.name.empty() ? "Unconnected (zero)" : "Default value";
                declarations[slot] = {input.name, std::string(assets::materialInputTypeName(input.type))};
            }
            const bool edited = shaderCodeInput("##HLSL body", draft.code,
                {-1, ImGui::GetTextLineHeightWithSpacing() * 5.f}, &sources, declarations);
            ImGui::TextWrapped("Base color uses RGB. Roughness and metallic use R.");
            if (edited || example.code || declarationEdited) {
                bool changed = draft.code != node.code;
                for (std::size_t slot = 0; slot < links.size(); ++slot) {
                    const auto& current = node.inputs[slot];
                    auto& next = draft.inputs[slot];
                    if (next.name.empty()) {
                        next.type = MaterialInputType::Float4;
                        draft.pendingDefaults[slot].reset();
                    }
                    const auto& value = draft.pendingDefaults[slot];
                    changed |= next.name != current.name || next.type != current.type || (value && *value != current.value);
                }
                if (changed) graphCodeDrafts_[index] = std::move(draft);
                else graphCodeDrafts_.erase(index);
                graphDiagnostics_.clear();
                restoreDraftGraph(graph);
            }
            ImGui::BeginDisabled(graphCodeDrafts_.empty());
            if (ImGui::Button("Compile & preview")) {
                auto candidate = graph;
                for (const auto& [at, pendingDraft] : graphCodeDrafts_) {
                    auto& target = candidate.nodes[at];
                    target.code = pendingDraft.code;
                    for (std::size_t slot = 0; slot < target.inputs.size(); ++slot) {
                        target.inputs[slot].name = pendingDraft.inputs[slot].name;
                        target.inputs[slot].type = pendingDraft.inputs[slot].type;
                        if (const auto& value = pendingDraft.pendingDefaults[slot]) target.inputs[slot].value = *value;
                    }
                }
                if (assets::validateMaterialGraph(candidate, graphDiagnostics_) &&
                    renderer.prepareMaterialGraph(candidate, graphDiagnostics_)) {
                    // Keep references into the active node list valid for the rest of this frame.
                    for (const auto& entry : graphCodeDrafts_) {
                        const auto at = entry.first;
                        graph.nodes[at].code = std::move(candidate.nodes[at].code);
                        graph.nodes[at].inputs = std::move(candidate.nodes[at].inputs);
                    }
                    graphCodeDrafts_.clear();
                    graphDiagnostics_ = "Compilation succeeded.";
                    status_ = "Material preview updated. Apply to confirm the draft.";
                } else {
                    status_ = "Material HLSL compilation failed. See the compiler output in Surface graph.";
                }
            }
            ImGui::EndDisabled();
            continueButtonRow("Revert HLSL");
            ImGui::BeginDisabled(!graphCodeDrafts_.contains(index));
            if (ImGui::Button("Revert HLSL")) {
                graphCodeDrafts_.erase(index);
                graphDiagnostics_.clear();
                restoreDraftGraph(graph);
                status_ = "Restored the last compiled HLSL and input declarations for this node.";
            }
            ImGui::EndDisabled();
            break;
        }
        default:
            graphConnection("A", graph, index, node.a, nullptr);
            if (node.op == MaterialOp::Add || node.op == MaterialOp::Multiply || node.op == MaterialOp::Lerp)
                graphConnection("B", graph, index, node.b, nullptr);
            if (node.op == MaterialOp::Lerp) graphConnection("Factor", graph, index, node.c, nullptr);
            if (node.op == MaterialOp::Channel) {
                int channel = static_cast<int>(node.channel);
                if (ImGui::Combo("Component", &channel, "R\0G\0B\0A\0")) node.channel = static_cast<unsigned>(channel);
            }
            break;
        }
        ImGui::PopItemWidth();
        const auto dependent = std::find_if(graph.nodes.begin() + index + 1, graph.nodes.end(),
            [index](const MaterialNode& n) {
                return n.op != MaterialOp::TextureSample && n.op != MaterialOp::CustomHlsl &&
                    (n.a == index || n.b == index || n.c == index);
            });
        ImGui::BeginDisabled(dependent != graph.nodes.end() || !graphCodeDrafts_.empty());
        if (ImGui::Button("Remove node")) {
            graph.nodes.erase(graph.nodes.begin() + index);
            const auto remap = [index](int& link) { if (link == index) link = -1; else if (link > index) --link; };
            for (auto& n : graph.nodes) { remap(n.a); remap(n.b); remap(n.c); }
            remap(graph.baseColor); remap(graph.roughness); remap(graph.metallic);
            graphSelectedNode_ = std::min(index, size - 2);
        } else if (dependent != graph.nodes.end() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            const int user = static_cast<int>(dependent - graph.nodes.begin());
            ImGui::SetTooltip("Reconnect or remove %s first.", graphNodeLabel(graph, user).c_str());
        }
        ImGui::EndDisabled();
        ImGui::PopID();
        if (columns) ImGui::EndTable();
    }
    if (!graphDiagnostics_.empty()) ImGui::TextWrapped("%s", graphDiagnostics_.c_str());
    if (ImGui::GetCurrentContext()->ActiveIdIsJustActivated) ++graphGesture_;
    if (before != graph) {
        const auto active = ImGui::GetActiveID();
        const auto merge = active ? std::to_string(active) + "-" + std::to_string(graphGesture_) : std::string();
        graphUndo_.push("Edit material graph",
            [this, before] { restoreDraftGraph(before); }, [this, after = graph] { restoreDraftGraph(after); },
            {merge, std::numeric_limits<int>::max()});
        materialDraftDirty_ = true;
    }
    ImGui::PopID();
}
