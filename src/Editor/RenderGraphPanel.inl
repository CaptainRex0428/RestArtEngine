// Included by DiagnosticsPanel.cpp. Both views navigate the same immutable
// graph format, but the live cursor never changes the frozen selection.
void drawVersionLifetime(const renderer::RenderResourceVersion& value, std::uint32_t selectedPass,
                         std::size_t passCount) {
    const auto origin = ImGui::GetCursorScreenPos();
    const float width = std::max(1.f, ImGui::GetContentRegionAvail().x);
    const float step = width / static_cast<float>(passCount);
    const float height = ImGui::GetTextLineHeight();
    ImGui::Dummy({width, height});
    auto* draw = ImGui::GetWindowDrawList();
    const auto x = [&](std::uint32_t pass) { return origin.x + step * static_cast<float>(pass); };
    draw->AddRectFilled({origin.x, origin.y + 3}, {origin.x + width, origin.y + height - 3},
        ImGui::GetColorU32(ImGuiCol_FrameBg), 2);
    draw->AddRectFilled({x(value.firstUse), origin.y + 3}, {x(value.lastUse + 1), origin.y + height - 3},
        ImGui::GetColorU32(ImGuiCol_PlotHistogram), 2);
    const float marker = x(selectedPass) + step * .5f;
    draw->AddLine({marker, origin.y}, {marker, origin.y + height}, ImGui::GetColorU32(ImGuiCol_Text), 2);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("First to last use: P%u - P%u\nMarker: P%u",
        value.firstUse + 1, value.lastUse + 1, selectedPass + 1);
}

void drawRenderGraph(const renderer::RenderGraph& graph, std::uint32_t& selectedPass,
                     std::uint32_t& selectedVersion) {
    if (!graph.valid()) {
        ImGui::TextWrapped("%s", graph.error.empty() ? "Waiting for a main-scene frame." : graph.error.c_str());
        return;
    }
    const auto& passes = graph.pipeline.passes;
    if (selectedPass >= passes.size()) selectedPass = 0;
    ImGui::TextWrapped("%zu stages | %zu resource versions | %zu dependencies",
        passes.size(), graph.versions.size(), graph.dependencies.size());
    const auto label = [&](std::uint32_t index) {
        const auto& pass = passes[index];
        return "P" + std::to_string(index + 1) + "  " + pass.name + (pass.skipped ? " (skipped)" : "");
    };
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##Graph stage", label(selectedPass).c_str())) {
        for (std::uint32_t i = 0; i < passes.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Selectable(label(i).c_str(), i == selectedPass)) selectedPass = i;
            if (i == selectedPass) ImGui::SetItemDefaultFocus();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", label(i).c_str());
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", label(selectedPass).c_str());
    const auto& stage = passes[selectedPass];
    if (!stage.reason.empty()) ImGui::TextWrapped("%s", stage.reason.c_str());
    const auto touches = [&](const renderer::RenderResourceVersion& value) {
        return value.producer == selectedPass || value.readBy(selectedPass);
    };
    if (selectedVersion >= graph.versions.size() || !touches(graph.versions[selectedVersion])) {
        const auto first = std::find_if(graph.versions.begin(), graph.versions.end(), touches);
        selectedVersion = static_cast<std::uint32_t>(first - graph.versions.begin());
    }
    if (selectedVersion == graph.versions.size()) {
        ImGui::TextDisabled("No resources used by this stage.");
        return;
    }
    const auto rows = std::count_if(graph.versions.begin(), graph.versions.end(), touches);
    const float rowHeight = ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2;
    const float tableHeight = (std::min(7.f, static_cast<float>(rows)) + 1) * rowHeight +
        ImGui::GetStyle().ScrollbarSize + 4.f;
    if (ImGui::BeginTable("Graph versions", 4, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
            ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
            {0, tableHeight}, std::max(520.f, ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize))) {
        ImGui::TableSetupColumn("Access", ImGuiTableColumnFlags_WidthFixed, 62.f);
        ImGui::TableSetupColumn("Resource version", ImGuiTableColumnFlags_WidthFixed, 210.f);
        ImGui::TableSetupColumn("Use span", ImGuiTableColumnFlags_WidthFixed, 82.f);
        ImGui::TableSetupColumn("Lifetime by pass", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        for (std::uint32_t index = 0; index < graph.versions.size(); ++index) {
            const auto& value = graph.versions[index];
            if (!touches(value)) continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(static_cast<int>(index));
            const auto name = renderer::describePipelineResources(value.resource) + " v" + std::to_string(value.version);
            const bool writes = value.producer == selectedPass;
            if (ImGui::Selectable(writes ? "Write" : "Read", selectedVersion == index, ImGuiSelectableFlags_SpanAllColumns))
                selectedVersion = index;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", name.c_str());
            ImGui::TableNextColumn(); ImGui::TextUnformatted(name.c_str());
            ImGui::TableNextColumn(); ImGui::Text("P%u - P%u", value.firstUse + 1, value.lastUse + 1);
            ImGui::TableNextColumn(); drawVersionLifetime(value, selectedPass, passes.size());
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    const auto& value = graph.versions[selectedVersion];
    const auto name = renderer::describePipelineResources(value.resource);
    const bool imported = value.producer == renderer::noGraphPass;
    ImGui::TextWrapped("P%u %s %s v%u | P%u - P%u | %s", selectedPass + 1,
        value.producer == selectedPass ? "writes" : "reads", name.c_str(), value.version, value.firstUse + 1, value.lastUse + 1,
        value.exported == renderer::RenderGraphExport::None ? "Frame use" : renderer::toString(value.exported));
    if (ImGui::GetContentRegionAvail().x < 520.f)
        drawVersionLifetime(value, selectedPass, passes.size());
    ImGui::TextWrapped("Producer: %s", imported ? (value.initialized ? "Imported frame input" :
        "History reset. Previous contents were ignored.") : label(value.producer).c_str());
    std::string readers;
    for (std::uint32_t i = 0; i < passes.size(); ++i) {
        if (!value.readBy(i)) continue;
        if (!readers.empty()) readers += ", ";
        readers += label(i);
    }
    ImGui::TextWrapped("Consumers: %s", readers.empty() ? "None in this graph" : readers.c_str());
    ImGui::BeginDisabled(imported || value.producer == selectedPass);
    if (ImGui::Button("Go to producer")) selectedPass = value.producer;
    ImGui::EndDisabled();
    nextButton("Next consumer");
    const auto passCount = static_cast<std::uint32_t>(passes.size());
    ImGui::BeginDisabled(!(value.readers & ~(1ull << selectedPass)));
    if (ImGui::Button("Next consumer")) {
        for (std::uint32_t offset = 1; offset < passCount; ++offset) {
            const auto index = (selectedPass + offset) % passCount;
            if (value.readBy(index)) { selectedPass = index; break; }
        }
    }
    ImGui::EndDisabled();
    if (ImGui::TreeNode("Scheduling constraints")) {
        ImGui::TextWrapped("RAW reads an earlier write. WAR protects an earlier read. WAW orders overwrites. Order preserves a side effect.");
        for (const auto& edge : graph.dependencies) {
            if (edge.from != selectedPass && edge.to != selectedPass) continue;
            const auto access = edge.resource == renderer::PipelineResource::None ? "" :
                " | " + renderer::describePipelineResources(edge.resource) + " v" + std::to_string(edge.version);
            ImGui::TextWrapped("P%u -> P%u | %s%s", edge.from + 1, edge.to + 1, renderer::toString(edge.kind), access.c_str());
        }
        ImGui::TreePop();
    }
}
