#pragma once

#include "HlslHints.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace rae::editor {
namespace shader_code {

enum class Token { Text, Keyword, Type, Function, Input, Number, String, Comment, Directive };

inline bool digit(char c) { return c >= '0' && c <= '9'; }
inline bool identifierStart(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
inline bool identifierChar(char c) { return identifierStart(c) || digit(c); }

inline bool containsWord(std::string_view words, std::string_view token) {
    for (std::size_t pos = words.find(token); pos != words.npos; pos = words.find(token, pos + 1)) {
        const auto end = pos + token.size();
        if ((pos == 0 || words[pos - 1] == ' ') && (end == words.size() || words[end] == ' ')) return true;
    }
    return false;
}

inline bool numericType(std::string_view word) {
    constexpr std::array<std::string_view, 11> bases{
        "bool", "int", "uint", "half", "float", "double", "min16float", "min10float", "min16int", "min12int", "min16uint"
    };
    const auto dimension = [](char c) { return c >= '1' && c <= '4'; };
    for (const auto base : bases) {
        if (!word.starts_with(base)) continue;
        const auto shape = word.substr(base.size());
        if (shape.empty() || (shape.size() == 1 && dimension(shape[0])) ||
            (shape.size() == 3 && dimension(shape[0]) && shape[1] == 'x' && dimension(shape[2]))) return true;
    }
    return false;
}

// This lexer colours source while it is being typed, including incomplete expressions.
// Byte offsets keep UTF-8 comments and strings synchronized with ImGui's text buffer.
inline Token nextToken(std::string_view source, std::size_t& offset) {
    const auto at = [&](std::size_t index) { return index < source.size() ? source[index] : '\0'; };
    const auto start = offset;
    const char first = source[offset++];
    const char second = at(offset);
    if (first == '/' && second == '/') {
        offset = source.find('\n', offset + 1);
        if (offset == source.npos) offset = source.size();
        return Token::Comment;
    }
    if (first == '/' && second == '*') {
        offset = source.find("*/", offset + 1);
        offset = offset == source.npos ? source.size() : offset + 2;
        return Token::Comment;
    }
    if (first == '"' || first == '\'') {
        while (offset < source.size() && source[offset] != '\n') {
            const char c = source[offset++];
            if (c == first) break;
            if (c == '\\' && offset < source.size()) ++offset;
        }
        return Token::String;
    }
    if (first == '#') {
        while (at(offset) == ' ' || at(offset) == '\t') ++offset;
        while (identifierChar(at(offset))) ++offset;
        return Token::Directive;
    }
    if (digit(first) || (first == '.' && digit(second))) {
        const bool hex = first == '0' && (second == 'x' || second == 'X');
        if (hex) ++offset;
        while (digit(at(offset)) || (hex && ((at(offset) >= 'a' && at(offset) <= 'f') ||
            (at(offset) >= 'A' && at(offset) <= 'F')))) ++offset;
        if (!hex) {
            if (first != '.' && at(offset) == '.') ++offset;
            while (digit(at(offset))) ++offset;
            if (at(offset) == 'e' || at(offset) == 'E') {
                ++offset;
                if (at(offset) == '+' || at(offset) == '-') ++offset;
                while (digit(at(offset))) ++offset;
            }
        }
        while (at(offset) != '\0' && std::string_view("fFhHuUlL").find(at(offset)) != source.npos) ++offset;
        return Token::Number;
    }
    if (identifierStart(first)) {
        while (identifierChar(at(offset))) ++offset;
        const auto word = source.substr(start, offset - start);
        if (containsWord("A B C", word)) return Token::Input;
        if (containsWord("break case cbuffer const continue default discard do else for if in inline inout "
            "namespace nointerpolation out precise register return row_major column_major static struct switch "
            "typedef uniform while unroll loop branch flatten", word)) return Token::Keyword;
        if (word == "true" || word == "false") return Token::Number;
        if (numericType(word) || containsWord("void vector matrix Texture1D Texture2D Texture2DArray Texture3D "
            "TextureCube SamplerState SamplerComparisonState StructuredBuffer ByteAddressBuffer RWTexture2D "
            "RWStructuredBuffer RayQuery RaytracingAccelerationStructure Surface", word)) return Token::Type;
        const auto argument = source.find_first_not_of(" \t\r\n", offset);
        if (argument != source.npos && source[argument] == '(') return Token::Function;
    }
    return Token::Text;
}

inline std::array<ImU32, 9> palette() {
    // Both editor themes use a dark code background. Apply ImGui's style alpha
    // so the same palette also follows disabled widgets and window fades.
    return {ImGui::GetColorU32(ImGuiCol_Text),
        ImGui::GetColorU32(ImVec4(.94f, .68f, .94f, 1.f)), // Keyword
        ImGui::GetColorU32(ImVec4(.52f, .85f, 1.f, 1.f)),   // Type
        ImGui::GetColorU32(ImVec4(1.f, .90f, .63f, 1.f)),   // Function
        ImGui::GetColorU32(ImVec4(1.f, .74f, .48f, 1.f)),   // A/B/C
        ImGui::GetColorU32(ImVec4(.76f, .91f, .65f, 1.f)), // Number
        ImGui::GetColorU32(ImVec4(1.f, .72f, .69f, 1.f)),   // String
        ImGui::GetColorU32(ImVec4(.62f, .73f, .67f, 1.f)), // Comment
        ImGui::GetColorU32(ImVec4(.77f, .77f, 1.f, 1.f))}; // Directive
}

inline bool matchesGlyph(const ImDrawVert* quad, const ImFontGlyph& glyph, float x, float y, float scale, ImU32 ink) {
    // Not a cursor, selection, or frame vertex. Require the native glyph's
    // texture bounds and its position before changing the text quad.
    return quad[0].col == ink && quad[1].col == ink && quad[2].col == ink && quad[3].col == ink &&
        quad[0].uv.x == glyph.U0 && quad[0].uv.y == glyph.V0 && quad[2].uv.x == glyph.U1 && quad[2].uv.y == glyph.V1 &&
        std::abs(quad[0].pos.x - (x + glyph.X0 * scale)) < .015625f &&
        std::abs(quad[0].pos.y - (y + glyph.Y0 * scale)) < .015625f &&
        std::abs(quad[2].pos.x - (x + glyph.X1 * scale)) < .015625f &&
        std::abs(quad[2].pos.y - (y + glyph.Y1 * scale)) < .015625f;
}

inline void colorText(ImGuiWindow& editor, std::string_view source, float horizontalScroll) {
    const auto& padding = ImGui::GetStyle().FramePadding;
    const auto& clip = editor.InnerClipRect;
    auto* font = ImGui::GetFont();
    const float scale = editor.CalcFontSize() / font->FontSize;
    const float lineHeight = font->FontSize * scale;
    // InputTextEx adds FramePadding to its child content origin before AddText.
    // Use the final child scroll so cursor-follow edits are coloured that frame.
    const float left = std::trunc(editor.Pos.x + editor.WindowPadding.x + editor.DecoOuterSizeX1 + padding.x - horizontalScroll);
    float y = std::trunc(editor.Pos.y + editor.WindowPadding.y + editor.DecoOuterSizeY1 + padding.y - editor.Scroll.y);
    float x = left;
    auto& verts = editor.DrawList->VtxBuffer;
    const auto inks = palette();
    struct GlyphColor { int firstVertex; ImU32 ink; };
    std::vector<GlyphColor> colors;
    int vertex = 0;
    Token token = Token::Text;
    std::size_t tokenEnd = 0;
    for (std::size_t offset = 0; offset < source.size() && y <= clip.Max.y;) {
        if (offset >= tokenEnd) {
            tokenEnd = offset;
            token = nextToken(source, tokenEnd);
        }
        unsigned codepoint = static_cast<unsigned char>(source[offset]);
        offset += codepoint < 128 ? 1 : ImTextCharFromUtf8(&codepoint, source.data() + offset, source.data() + source.size());
        if (codepoint == '\n') {
            x = left;
            y += lineHeight;
            continue;
        }
        if (codepoint == '\r' || y + lineHeight < clip.Min.y) continue;
        const auto* glyph = font->FindGlyph(static_cast<ImWchar>(codepoint));
        if (!glyph) continue;
        if (glyph->Visible && x + glyph->X0 * scale <= clip.Max.x && x + glyph->X1 * scale >= clip.Min.x) {
            const ImU32 ink = glyph->Colored ? inks[0] | ~IM_COL32_A_MASK : inks[0];
            while (vertex + 3 < verts.Size && !matchesGlyph(verts.Data + vertex, *glyph, x, y, scale, ink)) ++vertex;
            if (vertex + 3 >= verts.Size) return; // If ImGui changes its text renderer, keep its normal text.
            if (!glyph->Colored && token != Token::Text) colors.push_back({vertex, inks[static_cast<std::size_t>(token)]});
            vertex += 4;
        }
        x += glyph->AdvanceX * scale;
    }
    for (const auto& color : colors)
        for (int i = 0; i < 4; ++i) verts[color.firstVertex + i].col = color.ink;
}

inline const std::vector<HlslHint>& cachedHints(std::string_view source, int cursor, bool material, bool explicitRequest,
    const HlslHintInputs& declarations) {
    // Keep one owning result even when ImGui switches contexts.
    struct Query {
        bool material = false;
        bool explicitRequest = false;
        std::string prefix;
        HlslHintInputs declarations;
        std::vector<HlslHint> result;
    };
    static thread_local Query cached;
    if (cursor < 0 || static_cast<std::size_t>(cursor) > hlsl_hints::maxSourceBytes) {
        cached = {};
        return cached.result;
    }
    const auto before = source.substr(0, static_cast<std::size_t>(cursor));
    if (cached.material != material || cached.explicitRequest != explicitRequest || cached.prefix != before ||
        cached.declarations != declarations) {
        cached = {material, explicitRequest, std::string(before), declarations,
            hlslHints(before, before.size(), material, explicitRequest, declarations)};
    }
    return cached.result;
}

} // namespace shader_code

inline bool shaderCodeInput(const char* label, std::string& text, ImVec2 size,
    const std::array<std::string, 3>* materialInputs = nullptr, const HlslHintInputs& declarations = {}) {
    auto* parent = ImGui::GetCurrentWindow();
    const auto id = parent->GetID(label);
    const auto resize = [](ImGuiInputTextCallbackData* data) {
        auto& text = *static_cast<std::string*>(data->UserData);
        text.resize(static_cast<std::size_t>(data->BufTextLen));
        data->Buf = text.data();
        return 0;
    };
    const bool changed = ImGui::InputTextMultiline(label, text.data(), text.capacity() + 1, size,
        ImGuiInputTextFlags_CallbackResize | ImGuiInputTextFlags_AllowTabInput, resize, &text);
    auto* storage = ImGui::GetStateStorage();
    const auto hintsId = ImHashStr("HLSL hints", 0, id);
    const auto cursorId = ImHashStr("HLSL hint cursor", 0, id);
    const auto& context = *ImGui::GetCurrentContext();
    const auto* state = ImGui::GetInputTextState(id);
    const bool focused = !context.IO.AppFocusLost && ImGui::IsItemActive() && state && !state->HasSelection() &&
        (context.LastItemData.ItemFlags & ImGuiItemFlags_Disabled) == 0;
    int hintMode = storage->GetInt(hintsId);
    const int cursor = focused ? state->GetCursorPos() : -1;
    if (!focused || context.ActiveIdIsJustActivated) hintMode = 0;
    if (focused && (changed || (hintMode == 2 && cursor != storage->GetInt(cursorId)))) hintMode = 1;
    if (focused && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Space)) hintMode = 2;
    storage->SetInt(hintsId, hintMode);
    storage->SetInt(cursorId, cursor);

    // Multiline InputText owns a child draw list in the pinned ImGui version.
    // Only recolour its existing geometry; layout, editing and clipping remain native.
    for (auto* child : parent->DC.ChildWindows) {
        if (child->ChildId != id || child->SkipItems) continue;
        const bool editing = context.ActiveId == id || context.ActiveId == ImGui::GetWindowScrollbarID(child, ImGuiAxis_Y);
        shader_code::colorText(*child, text, state && editing ? state->Scroll.x : 0.f);
        if (hintMode == 0 || !context.PlatformImeData.WantVisible) break;
        const auto& hints = shader_code::cachedHints(text, cursor, materialInputs != nullptr, hintMode == 2, declarations);
        if (hints.empty()) break;
        // Pin the passive tooltip to the editor's own viewport. A floating
        // material window may be on a different monitor from the mouse.
        const auto* view = child->Viewport;
        const auto& style = ImGui::GetStyle();
        const float left = view->WorkPos.x + style.WindowPadding.x;
        const float right = view->WorkPos.x + view->WorkSize.x - style.WindowPadding.x;
        const float maxWidth = ImMin(ImGui::GetFontSize() * 34.0f, right - left);
        if (maxWidth <= 0.0f) break;
        const auto caret = context.PlatformImeData.InputPos;
        const float lineHeight = context.PlatformImeData.InputLineHeight;
        // Keep the panel clear of an offscreen caret when the widget is
        // scrolled manually, and cap its height to a few useful matches.
        if (!child->InnerClipRect.Contains(caret)) break;
        const std::size_t visible = ImMin(hints.size(), std::size_t{6});
        float height = ImGui::GetTextLineHeightWithSpacing() + style.WindowPadding.y * 2.0f;
        const auto hintDetail = [&](const HlslHint& hint) {
            if (materialInputs && hint.detail == "float4 material input" && hint.name.size() == 1 &&
                hint.name[0] >= 'A' && hint.name[0] <= 'C')
                return "float4 | " + (*materialInputs)[hint.name[0] - 'A'];
            return hint.detail;
        };
        std::array<std::string, 6> details;
        for (std::size_t i = 0; i < visible; ++i) {
            details[i] = hintDetail(hints[i]);
            const auto line = hints[i].name + "  " + details[i];
            height += ImGui::CalcTextSize(line.c_str(), nullptr, false, maxWidth).y + style.ItemSpacing.y;
        }
        const float bottom = view->WorkPos.y + view->WorkSize.y;
        const bool below = caret.y + lineHeight + height <= bottom;
        const float x = ImClamp(caret.x, left, ImMax(left, right - maxWidth - style.WindowPadding.x));
        const float y = below ? caret.y + lineHeight : ImMax(caret.y, view->WorkPos.y + height);
        ImGui::SetNextWindowViewport(view->ID);
        ImGui::SetNextWindowPos({x, y}, ImGuiCond_Always, {0.0f, below ? 0.0f : 1.0f});
        if (ImGui::BeginTooltip()) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + maxWidth);
            ImGui::TextDisabled("HLSL hints");
            for (std::size_t i = 0; i < visible; ++i) {
                const auto& hint = hints[i];
                ImGui::TextUnformatted(hint.name.c_str());
                ImGui::SameLine();
                ImGui::TextDisabled("%s", details[i].c_str());
            }
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        break;
    }
    return changed;
}

} // namespace rae::editor
