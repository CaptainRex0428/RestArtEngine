#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace rae::editor {

struct HlslHint {
    std::string name;
    std::string detail;
    bool operator==(const HlslHint&) const = default;
};
using HlslHintInputs = std::array<HlslHint, 3>;

namespace hlsl_hints {
using View = std::string_view;

constexpr std::size_t maxSourceBytes = 128 * 1024;
constexpr std::size_t maxResults = 12;

constexpr bool isDigit(char ch) { return ch >= '0' && ch <= '9'; }
constexpr bool startsIdentifier(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_';
}
constexpr bool inIdentifier(char ch) { return startsIdentifier(ch) || isDigit(ch); }
constexpr bool isSpace(char ch) { return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f'; }

struct Token {
    View text;
    bool identifier = false;
};

// Reaching the caret inside a comment, string, or directive suppresses hints.
// Every token is a slice of user text, with no copies of identifier strings.
inline bool scan(View source, std::vector<Token>& tokens) {
    for (std::size_t i = 0; i < source.size();) {
        const char ch = source[i];
        if (isSpace(ch)) { ++i; continue; }
        if (source.substr(i, 2) == "/*") {
            const auto end = source.find("*/", i + 2);
            if (end == View::npos) return false;
            i = end + 2;
            continue;
        }
        if (ch == '#' || source.substr(i, 2) == "//") {
            // A continued macro or line comment may span multiple lines.
            for (;;) {
                const auto end = source.find('\n', i);
                if (end == View::npos) return false;
                auto last = end;
                if (last > i && source[last - 1] == '\r') --last;
                const bool continued = last > i && source[last - 1] == '\\';
                i = end + 1;
                if (!continued) break;
            }
            continue;
        }
        if (ch == '"' || ch == '\'') {
            bool closed = false;
            const auto start = i++;
            while (i < source.size()) {
                const char next = source[i++];
                if (next == ch) { closed = true; break; }
                if (next == '\\' && i < source.size()) ++i;
            }
            if (!closed) return false;
            tokens.push_back({source.substr(start, i - start)});
            continue;
        }
        const auto start = i++;
        const bool identifier = startsIdentifier(ch);
        if (identifier) {
            while (i < source.size() && inIdentifier(source[i])) ++i;
        } else if (isDigit(ch)) {
            // Incomplete literals are opaque. In particular, 1.0 or 1e-2
            // must not make a member access or identifier prefix.
            while (i < source.size() && (inIdentifier(source[i]) || source[i] == '.' ||
                ((source[i] == '+' || source[i] == '-') && (source[i - 1] == 'e' || source[i - 1] == 'E')))) ++i;
        }
        tokens.push_back({source.substr(start, i - start), identifier});
    }
    return true;
}

struct NumericType {
    View base;
    unsigned columns = 0;
    unsigned rows = 0;
};

inline NumericType numericType(View type) {
    for (const View base : {"float", "half", "double", "int", "uint", "bool",
        "min16float", "min10float", "min16int", "min12int", "min16uint"}) {
        if (!type.starts_with(base)) continue;
        const auto dimensions = type.substr(base.size());
        const auto dimension = [](char ch) -> unsigned {
            return ch >= '1' && ch <= '4' ? static_cast<unsigned>(ch - '0') : 0;
        };
        if (dimensions.empty()) return {base, 1, 1};
        if (dimensions.size() == 1 && dimension(dimensions[0])) return {base, dimension(dimensions[0]), 1};
        if (dimensions.size() == 3 && dimension(dimensions[0]) && dimensions[1] == 'x' && dimension(dimensions[2]))
            return {base, dimension(dimensions[2]), dimension(dimensions[0])};
    }
    return {};
}

inline bool declarationType(View type) {
    return type == "void" || type == "Surface" || numericType(type).columns != 0;
}

struct Symbol {
    View name;
    View type;
    std::size_t depth;
    bool function = false;
    bool input = false;
};

// Collect simple declarations visible at the caret. Braced blocks and function
// parameters have their own scope. This is a text aid for unfinished source.
// The compiler handles includes, macros, overloads and complex declarations.
inline std::vector<Symbol> visibleSymbols(const std::vector<Token>& tokens, bool customNode, const HlslHintInputs& inputs) {
    std::vector<Symbol> symbols;
    if (customNode) {
        symbols = {{"A", "float4", 0, false, true}, {"B", "float4", 0, false, true}, {"C", "float4", 0, false, true}};
        for (const auto& input : inputs) {
            if (!input.name.empty()) symbols.push_back({input.name, input.detail, 0});
        }
    }
    std::vector<Symbol> parameters;
    std::size_t depth = 0;
    std::size_t parens = 0;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const auto token = tokens[i].text;
        if (token == "{") {
            ++depth;
            symbols.insert(symbols.end(), parameters.begin(), parameters.end());
            parameters.clear();
        } else if (token == "}") {
            while (!symbols.empty() && symbols.back().depth == depth && depth != 0) symbols.pop_back();
            if (depth != 0) --depth;
        } else if (token == "(") {
            ++parens;
        } else if (token == ")") {
            if (parens != 0) --parens;
        } else if (token == ";") {
            parameters.clear();
        } else if (parens == 0 && declarationType(token) && i + 1 < tokens.size() && tokens[i + 1].identifier) {
            const auto& name = tokens[++i].text;
            const bool function = i + 1 < tokens.size() && tokens[i + 1].text == "(";
            if (!function) {
                // A bare declaration at the caret may still be an unfinished name.
                if (i + 1 < tokens.size() && tokens[i + 1].text != "[") symbols.push_back({name, token, depth});
                continue;
            }
            if (customNode || depth != 0) continue;
            symbols.push_back({name, token, 0, true});
            for (i += 2; i < tokens.size() && tokens[i].text != ")" && tokens[i].text != "{"; ++i) {
                if (declarationType(tokens[i].text) && i + 1 < tokens.size() && tokens[i + 1].identifier)
                    parameters.push_back({tokens[i + 1].text, tokens[i].text, 1});
            }
            // Process an opening brace on the next iteration if the closing
            // parenthesis is still missing in the user's draft.
            if (i < tokens.size() && tokens[i].text == "{") --i;
        }
    }
    return symbols;
}

struct Entry {
    View name;
    View detail;
};

inline constexpr Entry surfaceMembers[]{
    {"albedo", "float3"}, {"roughness", "float"}, {"metallic", "float"}, {"grid", "float"},
    {"uv0", "float2"}, {"uv1", "float2"}, {"uv2", "float2"}, {"uv3", "float2"}, {"uvMask", "uint"}
};

inline constexpr Entry builtins[]{
    {"abs", "abs(x)"}, {"acos", "acos(x)"}, {"asin", "asin(x)"}, {"atan", "atan(x)"},
    {"atan2", "atan2(y, x)"}, {"ceil", "ceil(x)"}, {"clamp", "clamp(x, minValue, maxValue)"},
    {"cos", "cos(x)"}, {"cross", "cross(a, b)"}, {"ddx", "ddx(x) | pixel shader"},
    {"ddy", "ddy(x) | pixel shader"}, {"distance", "distance(a, b)"}, {"dot", "dot(a, b)"},
    {"exp", "exp(x)"}, {"exp2", "exp2(x)"}, {"floor", "floor(x)"}, {"fmod", "fmod(x, y)"},
    {"frac", "frac(x)"}, {"length", "length(v)"}, {"lerp", "lerp(a, b, t)"}, {"log", "log(x)"},
    {"log2", "log2(x)"}, {"max", "max(a, b)"}, {"min", "min(a, b)"}, {"mul", "mul(a, b)"},
    {"normalize", "normalize(v)"}, {"pow", "pow(x, exponent)"}, {"reflect", "reflect(incident, normal)"},
    {"refract", "refract(incident, normal, eta)"}, {"round", "round(x)"}, {"rsqrt", "rsqrt(x)"},
    {"saturate", "saturate(x) | clamps to [0, 1]"}, {"sign", "sign(x)"}, {"sin", "sin(x)"},
    {"smoothstep", "smoothstep(minValue, maxValue, x)"}, {"sqrt", "sqrt(x)"}, {"step", "step(edge, x)"},
    {"tan", "tan(x)"}, {"trunc", "trunc(x)"}
};

inline std::string swizzleType(View type, View swizzle) {
    const auto numeric = numericType(type);
    if (numeric.columns < 2 || numeric.rows != 1 || swizzle.empty() || swizzle.size() > 4) return {};
    const auto uses = [&](View family) {
        const auto available = family.substr(0, numeric.columns);
        return swizzle.find_first_not_of(available) == View::npos;
    };
    if (!uses("xyzw") && !uses("rgba")) return {};
    auto result = std::string(numeric.base);
    if (swizzle.size() > 1) result += static_cast<char>('0' + swizzle.size());
    return result;
}

inline std::string receiverType(const std::vector<Token>& tokens, std::size_t receiver, const std::vector<Symbol>& symbols) {
    const auto end = receiver;
    if (!tokens[receiver].identifier) return {};
    while (receiver >= 2 && tokens[receiver - 1].text == "." && tokens[receiver - 2].identifier) receiver -= 2;
    const auto found = std::find_if(symbols.rbegin(), symbols.rend(),
        [&](const Symbol& symbol) { return symbol.name == tokens[receiver].text; });
    if (found == symbols.rend() || found->function) return {};
    auto type = std::string(found->type);
    for (auto i = receiver + 2; i <= end && !type.empty(); i += 2) {
        if (type == "Surface") {
            const auto name = tokens[i].text;
            const auto member = std::find_if(std::begin(surfaceMembers), std::end(surfaceMembers),
                [name](const Entry& entry) { return entry.name == name; });
            if (member == std::end(surfaceMembers)) return {};
            type = member->detail;
        } else {
            type = swizzleType(type, tokens[i].text);
        }
    }
    return type;
}

} // namespace hlsl_hints

// Read-only completion candidates. Member suggestions contain just the field
// or swizzle, for example "rgb" for "A.". No shader compilation is required.
inline std::vector<HlslHint> hlslHints(std::string_view source, std::size_t cursor, bool customNode,
    bool explicitRequest = false, const HlslHintInputs& inputs = {}) {
    using namespace hlsl_hints;
    if (cursor > source.size() || cursor > maxSourceBytes) return {};
    const auto before = source.substr(0, cursor);
    const char tail = before.empty() ? '\0' : before.back();
    if (!explicitRequest && tail != '.' && !inIdentifier(tail)) return {};
    std::vector<Token> tokens;
    if (!scan(before, tokens)) return {};
    View prefix;
    if (inIdentifier(tail) && !tokens.empty() &&
        tokens.back().text.data() + tokens.back().text.size() == before.data() + before.size()) {
        if (!tokens.back().identifier) return {};
        prefix = tokens.back().text;
        tokens.pop_back();
    }
    const bool member = !tokens.empty() && tokens.back().text == ".";
    if (!member && prefix.empty() && !explicitRequest) return {};

    const auto symbols = visibleSymbols(tokens, customNode, inputs);
    std::vector<HlslHint> result;
    const auto add = [&](View name, View detail) {
        if (result.size() >= maxResults || !name.starts_with(prefix) ||
            std::any_of(result.begin(), result.end(), [name](const HlslHint& hint) { return hint.name == name; })) return;
        result.push_back({std::string(name), std::string(detail)});
    };
    if (member) {
        if (tokens.size() < 2) return {};
        const auto type = receiverType(tokens, tokens.size() - 2, symbols);
        if (type == "Surface") {
            for (const auto& entry : surfaceMembers) add(entry.name, entry.detail);
        } else {
            for (const View name : {"xy", "rgb", "rgba", "xyz", "xyzw", "x", "y", "z", "w", "r", "g", "b", "a", "rg", "xz", "yz", "zw", "bgr"}) {
                if (!name.starts_with(prefix)) continue;
                const auto detail = swizzleType(type, name);
                if (!detail.empty()) add(name, detail);
            }
        }
        return result;
    }

    for (auto it = symbols.rbegin(); it != symbols.rend(); ++it) {
        if (it->input || !it->name.starts_with(prefix)) continue;
        if (it->function) add(it->name, std::string(it->type) + " function");
        else add(it->name, it->type);
    }
    for (const auto& symbol : symbols)
        if (symbol.input) add(symbol.name, "float4 material input");
    for (const auto& builtin : builtins) add(builtin.name, builtin.detail);
    if (!prefix.empty()) {
        for (const View name : {"float", "float2", "float3", "float4", "float3x3", "float4x4", "half", "half2", "half3", "half4",
            "int", "int2", "int3", "int4", "uint", "uint2", "uint3", "uint4", "bool"})
            add(name, "type");
    }
    return result;
}

} // namespace rae::editor
