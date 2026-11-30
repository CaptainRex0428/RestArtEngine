#include "RestArtEngine/Assets/AssetFile.h"
#include "RestArtEngine/Assets/AssetRegistry.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using namespace rae::assets;
int checks = 0;
void require(bool value, const std::string& message) {
    ++checks;
    if (!value) throw std::runtime_error(message);
}
struct TemporaryTree {
    fs::path root = fs::temp_directory_path() / ("rae_material_persistence_" + assetIdText(generateAssetId()));
    TemporaryTree() { fs::create_directory(root); }
    ~TemporaryTree() {
        std::error_code ignored;
        if (root.parent_path() == fs::temp_directory_path() && root.filename().string().starts_with("rae_material_persistence_"))
            fs::remove_all(root, ignored);
    }
};
std::string bytes(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}
MaterialAsset readMaterial(const fs::path& path) {
    AssetFile file; MaterialAsset material; std::string error;
    require(readAssetFile(path, file, error), "Read material container: " + error);
    require(readMaterialAssetFile(file, material, error), "Read material payload: " + error);
    return material;
}
void graphPersistence(const fs::path& folder) {
    AssetLibrary library;
    const auto id = library.createMaterial("Paint");
    MaterialGraph graph;
    MaterialNode uv; uv.op = MaterialOp::UV; uv.uvSet = 3;
    MaterialNode image; image.op = MaterialOp::TextureSample; image.a = 0;
    image.texture = "Textures/涂层/paint.png"; image.srgb = false;
    MaterialNode tint; tint.op = MaterialOp::Color; tint.name = "Paint tint"; tint.value = {.1f,.2f,.5f,1};
    MaterialNode weight; weight.name = "Mix"; weight.value[0] = .35f;
    MaterialNode multiply; multiply.op = MaterialOp::Multiply; multiply.a = 1; multiply.b = 2;
    MaterialNode add; add.op = MaterialOp::Add; add.a = 3; add.b = 4;
    MaterialNode lerp; lerp.op = MaterialOp::Lerp; lerp.a = 4; lerp.b = 5; lerp.c = 3;
    MaterialNode saturate; saturate.op = MaterialOp::Saturate; saturate.a = 6;
    MaterialNode green; green.op = MaterialOp::Channel; green.a = 1; green.channel = 1;
    MaterialNode blue = green; blue.channel = 2;
    MaterialNode constant; constant.op = MaterialOp::CustomHlsl; constant.code = "return float4(.25, .25, .25, .25);";
    MaterialNode coat; coat.op = MaterialOp::CustomHlsl; coat.a = 7; coat.b = 10;
    coat.code = "// 层混合\r\nfloat3 mixed = Tint * Strength;\nreturn float4(mixed, Alpha);";
    coat.inputs[0] = {"Tint", MaterialInputType::Float3, {.1f, .2f, .3f, 1.f}};
    coat.inputs[1] = {"Strength", MaterialInputType::Float, {.75f}};
    coat.inputs[2] = {"Alpha", MaterialInputType::Float, {1.f}};
    require(materialHlslBody(constant) == constant.code, "A legacy unbound function body keeps its exact source.");
    require(materialHlslBody(coat) == "float3 Tint = A.xyz;\nfloat Strength = B.x;\nfloat Alpha = C.x;\n#line 1\n" + coat.code,
        "Typed input aliases map to the expected slot and preserve user diagnostic line numbers.");
    graph.nodes = {uv, image, tint, weight, multiply, add, lerp, saturate, green, blue, constant, coat};
    graph.baseColor = 11; graph.roughness = 8; graph.metallic = 9;
    library.findMaterial(id)->graph = graph;
    std::string error;
    require(library.saveMaterial(id, folder, error), "Save authored material graph: " + error);
    const auto path = folder / "Paint.rasset";
    const auto saved = bytes(path);
    require(readMaterial(path).graph == graph, "Every input, connection and output survives disk round-trip.");

    const auto copyId = library.cloneMaterial(id, "Paint copy");
    require(copyId != id && library.findMaterial(copyId)->graph == graph, "Material copies retain the complete graph.");
    library.findMaterial(copyId)->graph.nodes[3].value[0] = 2;
    library.findMaterial(copyId)->graph.nodes[11].code = "return A;";
    library.findMaterial(copyId)->graph.nodes[11].inputs[0].name = "Independent";
    library.findMaterial(copyId)->graph.nodes[11].inputs[2].value[0] = .5f;
    require(library.findMaterial(id)->graph == graph, "Copies own their input values and HLSL source.");
    library.findMaterial(id)->graph.nodes[0].a = 9;
    require(!library.saveMaterial(id, folder, error) && bytes(path) == saved, "An invalid graph save preserves the previous file.");

    auto legacy = readMaterial(path);
    legacy.graph = {};
    const auto oldFile = makeMaterialAssetFile(legacy);
    auto decoded = readMaterial(path);
    require(!oldFile.manifest.at("payload").contains("graph") && readMaterialAssetFile(oldFile, decoded, error) &&
        decoded.graph == MaterialGraph{}, "Old materials load and save without graph metadata.");
    legacy.graph = graph;
    legacy.graph.nodes[11].inputs = {};
    legacy.graph.nodes[11].code = "return A * B;";
    const auto version1 = makeMaterialAssetFile(legacy);
    require(version1.manifest["payload"]["graph"]["version"] == 1 &&
        readMaterialAssetFile(version1, decoded, error) && decoded.graph == legacy.graph,
        "Version one shader graphs load with legacy float4 slots and zero defaults.");
    decoded.graph = graph;
    const auto goodFile = makeMaterialAssetFile(decoded);
    require(goodFile.manifest["payload"]["graph"]["version"] == 2, "New input metadata requires version two.");
    const auto reject = [&](const auto& edit) {
        auto bad = goodFile;
        edit(bad.manifest["payload"]["graph"]);
        require(!readMaterialAssetFile(bad, decoded, error) && !error.empty() && decoded.graph == graph,
            "Invalid graph payload must fail without partially publishing nodes.");
    };
    using Json = nlohmann::json;
    reject([](Json& g) { g["version"] = 3; });
    reject([](Json& g) { g["version"] = 1; });
    reject([](Json& g) { g["nodes"][11]["inputs"].erase(1); });
    reject([](Json& g) { g["nodes"][11]["inputs"][0]["type"] = "float3x3"; });
    reject([](Json& g) { g["nodes"][11]["inputs"][1]["name"] = "Tint"; });
    reject([](Json& g) { g["nodes"][11]["inputs"][0]["name"] = "B"; });
    reject([](Json& g) { g["nodes"][11]["inputs"][0]["name"] = "return"; });
    reject([](Json& g) { g["nodes"][11]["inputs"][0]["name"] = "half4x3"; });
    reject([](Json& g) { g["nodes"][11]["inputs"][0]["name"] = "0Tint"; });
    reject([](Json& g) { g["nodes"][11]["inputs"][0]["name"] = "基底色"; });
    reject([](Json& g) { g["nodes"][11]["inputs"][0]["name"] = std::string(MaxMaterialInputNameBytes + 1, 'a'); });
    reject([](Json& g) { g["nodes"][11]["inputs"][0]["value"][3] = "1"; });
    reject([](Json& g) { g["nodes"][11]["inputs"][0]["value"][3] = std::numeric_limits<float>::infinity(); });
    reject([](Json& g) { g["nodes"][0]["inputs"] = g["nodes"][11]["inputs"]; });
    reject([](Json& g) { g["nodes"][2]["op"] = "unknown"; });
    reject([](Json& g) { g["nodes"][0]["uvSet"] = 4; });
    reject([](Json& g) { g["nodes"][1]["texture"] = "../source.jpg"; });
    reject([](Json& g) { g["nodes"][1]["texture"] = "D:/source.jpg"; });
    reject([](Json& g) { g["nodes"][1]["texture"] = "Textures/.. /source.png"; });
    reject([](Json& g) { g["nodes"][1]["a"] = 1; });
    reject([](Json& g) { g["nodes"][4]["b"] = 8; });
    reject([](Json& g) { g["nodes"][6]["c"] = -1; });
    reject([](Json& g) { g["nodes"][8]["channel"] = 4; });
    reject([](Json& g) { g["nodes"][9]["a"] = -1; });
    reject([](Json& g) { g["nodes"][2]["value"] = {1, 2, 3}; });
    reject([](Json& g) { g["nodes"][2]["value"][0] = 1e100; });
    reject([](Json& g) { g["nodes"][10].erase("code"); });
    reject([](Json& g) { g["nodes"][10]["code"] = " \r\n\t"; });
    reject([](Json& g) { g["nodes"][10]["code"] = std::string("return\0 A;", 10); });
    reject([](Json& g) { g["nodes"][11]["code"] = std::string(MaxMaterialHlslBytes + 1, 'x'); });
    reject([](Json& g) { g["outputs"]["baseColor"] = 12; });
    reject([](Json& g) { g["outputs"]["baseColor"] = 3.5; });
    reject([](Json& g) { g["outputs"]["baseColor"] = std::numeric_limits<std::uint64_t>::max(); });
    reject([](Json& g) {
        const Json scalar = g["nodes"][3];
        while (g["nodes"].size() <= MaxMaterialNodes) g["nodes"].push_back(scalar);
    });
    reject([](Json& g) {
        const Json sample = g["nodes"][1];
        for (std::size_t i = 0; i < MaxMaterialTextures; ++i) g["nodes"].push_back(sample);
    });
    MaterialGraph unbound;
    image.texture.clear(); image.a = -1; image.uvSet = 1;
    unbound.nodes = {image};
    require(validateMaterialGraph(unbound, error), "Unbound samples and independent unconnected inputs are valid.");
}
void persistence(const fs::path& root) {
    AssetLibrary library;
    MaterialAsset a; a.id = 101; a.name = "First";
    MaterialAsset b; b.id = 102; b.name = "Second";
    library.materials = {a,b};
    const auto folder = root / "Content";
    const auto first = folder / "First.rasset", second = folder / "Second.rasset";
    std::string error;
    require(library.saveMaterials(folder, error), "Save initial materials: " + error);
    const auto oldTime = fs::file_time_type::clock::now() - std::chrono::hours(24);
    fs::last_write_time(first, oldTime); fs::last_write_time(second, oldTime);
    const auto firstBytes = bytes(first), secondBytes = bytes(second);
    require(library.saveMaterial(a.id, folder, error), "Save unchanged selected material.");
    require(library.saveMaterials(folder, error), "Save unchanged material collection.");
    require(fs::last_write_time(first) == oldTime && bytes(first) == firstBytes &&
        fs::last_write_time(second) == oldTime && bytes(second) == secondBytes,
        "Unchanged material saves preserve bytes and exact mtime.");
    library.materials[0].roughness = .51f; library.materials[1].roughness = .73f;
    require(library.saveMaterial(a.id, folder, error), "Save only first dirty material.");
    require(readMaterial(first).roughness == .51f, "Selected material changes reach disk.");
    require(fs::last_write_time(second) == oldTime && bytes(second) == secondBytes,
        "Selected save leaves another dirty material untouched.");
    library.materials[1].roughness = std::numeric_limits<float>::quiet_NaN();
    require(library.saveMaterial(a.id, folder, error), "Invalid unrelated material cannot block selected save.");
    require(!library.saveMaterial(b.id, folder, error), "Invalid selected material fails.");
    require(bytes(second) == secondBytes, "Invalid selected save preserves existing file.");
    library.materials[1].roughness = .73f;
    require(library.saveMaterial(b.id, folder, error), "Repaired selected material retries successfully.");
    require(readMaterial(second).roughness == .73f, "Repair is persisted.");

    fs::create_directory(folder / "Moved");
    const auto moved = folder / "Moved" / "RenamedOnDisk.rasset";
    fs::rename(first, moved);
    library.materials[0].name = "New display name";
    library.materials[0].metallic = .2f;
    require(library.saveMaterial(a.id, folder, error), "Save moved GUID material.");
    require(!fs::exists(first) && readMaterial(moved).name == "New display name", "GUID path survives file/display rename.");
    MaterialAsset c = a; c.id = 103; c.name = "Second";
    library.materials.push_back(c);
    const auto preservedSecond = bytes(second);
    require(library.saveMaterial(c.id, folder, error), "Save new colliding-name asset.");
    require(bytes(second) == preservedSecond && fs::is_regular_file(folder / ("Second-" + assetIdText(c.id) + ".rasset")),
        "New asset uses GUID suffix without overwriting existing material.");
    MaterialAsset engine = a; engine.id = EngineDefaultMaterialId; engine.origin = AssetOrigin::Engine; engine.name = "EngineDefault";
    library.materials.push_back(engine);
    require(!library.saveMaterial(engine.id, folder, error), "Explicit Engine save is rejected as read-only.");
    require(library.saveMaterials(folder, error), "Batch skips Engine materials.");
    require(!fs::exists(folder / "EngineDefault.rasset"), "Engine material is not copied to Project Content.");
    require(!library.saveMaterial(999, folder, error), "Missing selected material fails.");

    const auto legacyFolder = root / "Legacy";
    fs::create_directory(legacyFolder);
    require(writeAssetFile(legacyFolder / "First.raasset", makeMaterialAssetFile(a), error), "Write legacy fixture.");
    AssetLibrary legacy; legacy.materials.push_back(a);
    require(legacy.saveMaterial(a.id, legacyFolder, error), "Explicit save migrates legacy asset.");
    require(fs::exists(legacyFolder / "First.raasset") && readMaterial(legacyFolder / "First.rasset").id == a.id,
        "Legacy migration preserves source and publishes modern asset.");

    // Metadata-only indexing must not load container thumbnails or render the
    // scene fallback, while the default browser scan retains both behaviors.
    const auto scene = folder / "Layout.rascene";
    { std::ofstream stream(scene); stream << R"({"actors":[{"transform":{"position":[0,0,0],"scale":[1,1,1]},"mesh":{"meshId":101}}]})"; }
    AssetRegistry registry; registry.setContentRoot(folder);
    require(registry.scan(error, false), "Index assets without preview work.");
    require(!registry.entries().empty(), "Metadata scan retains entries.");
    bool foundMaterial = false;
    for (const auto& entry : registry.entries()) {
        require(!entry.thumbnail.valid() && entry.thumbnail.rgba.empty(), "Metadata scan leaves all preview buffers empty.");
        if (entry.id == a.id) foundMaterial = entry.type == AssetType::Material;
    }
    require(foundMaterial, "Metadata scan retains material identity and type.");
    require(registry.scan(error), "Default scan loads previews.");
    require(registry.find("Layout.rascene") && registry.find("Layout.rascene")->thumbnail.valid(), "Default browser scan renders scene fallback.");
    require(registry.find("Second.rasset") && registry.find("Second.rasset")->thumbnail.valid(), "Default browser scan reads material thumbnail.");
}
} // namespace
int main() {
    try {
        TemporaryTree files;
        persistence(files.root);
        graphPersistence(files.root / "MaterialGraphs");
        std::cout << "Material persistence: " << checks << " checks passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
