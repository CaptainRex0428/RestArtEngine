#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11_4.h>
#include <d3d11sdklayers.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3d12shader.h>
#include <dxgi1_4.h>
#include <dxcapi.h>
#include <DirectXMath.h>
#include <wrl/client.h>

#include "HardwareRayTracing.h"
#include "../MeshAttributes.h"
#include <RestArtEngine/Assets/AssetLibrary.h>
#include <RestArtEngine/Scene/World.h>
#include <RestArtEngine/Core/TraceProfiler.h>
#include <RestArtEngine/Core/RuntimeDiagnostics.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace rae::renderer::d3d12 {

struct GraphTexture {
    Microsoft::WRL::ComPtr<ID3D12Resource> image, staging;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
};

namespace {
using Microsoft::WRL::ComPtr;
using namespace DirectX;

bool failed(HRESULT hr, const char* operation, std::string& error) {
    if (SUCCEEDED(hr)) return false;
    std::ostringstream stream;
    stream << operation << " failed (HRESULT 0x" << std::hex << static_cast<unsigned long>(hr) << ").";
    error = stream.str();
    return true;
}

struct Library {
    HMODULE handle = nullptr;
    ~Library() { if (handle) FreeLibrary(handle); }
};
struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value) CloseHandle(value); }
};
std::string utf8(const std::filesystem::path& path) {
    const auto bytes = path.generic_u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}
std::filesystem::path pathFromUtf8(std::string_view text) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}
bool readText(const std::filesystem::path& path, std::string& text, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) { error = "Cannot read DXR shader: " + utf8(path); return false; }
    text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    if (file.bad()) { error = "Failed reading DXR shader: " + utf8(path); return false; }
    return true;
}
void appendImportDiagnostics(ID3D11Device* device, std::string& error) {
    ComPtr<ID3D11InfoQueue> queue;
    if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&queue)))) return;
    const auto count = queue->GetNumStoredMessagesAllowedByRetrievalFilter();
    for (UINT64 index = count > 8 ? count - 8 : 0; index < count; ++index) {
        SIZE_T bytes = 0;
        if (FAILED(queue->GetMessage(index, nullptr, &bytes))) continue;
        std::vector<unsigned char> storage(bytes);
        auto* message = reinterpret_cast<D3D11_MESSAGE*>(storage.data());
        if (SUCCEEDED(queue->GetMessage(index, message, &bytes)) && message->pDescription &&
            message->Severity <= D3D11_MESSAGE_SEVERITY_WARNING) {
            error += "\nDX11: ";
            error.append(message->pDescription, message->DescriptionByteLength &&
                message->pDescription[message->DescriptionByteLength - 1] == '\0' ?
                message->DescriptionByteLength - 1 : message->DescriptionByteLength);
        }
    }
}

// DXC's include callback has no parent argument. Rewrite only literal include
// paths in each source to absolute paths before giving that source to DXC.
// The compiler still evaluates conditionals/macros and include guards itself;
// inactive includes are never opened. Every nested file keeps its own parent.
class Includes final : public IDxcIncludeHandler {
    std::atomic<ULONG> references_{1};
    ComPtr<IDxcUtils> utils_;
    std::filesystem::path scenePath_, engineMaterialPath_, materialPath_;
    std::vector<std::filesystem::path> includeDirectories_;
    const std::string& sceneSource_;
    const std::string& materialSource_;
public:
    std::string lastError;
    Includes(IDxcUtils* utils, const std::filesystem::path& root,
             const std::filesystem::path& materialPath, const std::string& sceneSource,
             const std::string& materialSource)
        : utils_(utils), scenePath_(std::filesystem::absolute(root / "Private/Scene.hlsl").lexically_normal()),
          engineMaterialPath_(std::filesystem::absolute(root / "Materials/Standard.hlsli").lexically_normal()),
          materialPath_(std::filesystem::absolute(materialPath).lexically_normal()),
          sceneSource_(sceneSource), materialSource_(materialSource) {
        includeDirectories_.push_back(std::filesystem::absolute(root).lexically_normal());
        includeDirectories_.push_back(engineMaterialPath_.parent_path());
        includeDirectories_.push_back(scenePath_.parent_path());
        includeDirectories_.push_back(materialPath_.parent_path());
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDxcIncludeHandler)) {
            *result = static_cast<IDxcIncludeHandler*>(this); AddRef(); return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }
    std::string rewrite(const std::string& source, const std::filesystem::path& parent) const {
        std::string result;
        result.reserve(source.size());
        std::size_t start = 0;
        while (start < source.size()) {
            const auto end = source.find('\n', start);
            std::string line = source.substr(start, end == std::string::npos ? std::string::npos : end - start);
            auto cursor = line.find_first_not_of(" \t\r");
            if (cursor != std::string::npos && line[cursor] == '#') {
                cursor = line.find_first_not_of(" \t", cursor + 1);
                if (cursor != std::string::npos && line.compare(cursor, 7, "include") == 0) {
                    cursor = line.find_first_not_of(" \t", cursor + 7);
                    if (cursor != std::string::npos && (line[cursor] == '"' || line[cursor] == '<')) {
                        const auto close = line.find(line[cursor] == '"' ? '"' : '>', cursor + 1);
                        if (close != std::string::npos) {
                            auto path = pathFromUtf8(std::string_view(line).substr(cursor + 1, close - cursor - 1));
                            path = std::filesystem::absolute(parent / path).lexically_normal();
                            if (path == engineMaterialPath_) path = materialPath_;
                            line.replace(cursor, close - cursor + 1, "\"" + utf8(path) + "\"");
                        }
                    }
                }
            }
            result += line;
            if (end == std::string::npos) break;
            result += '\n'; start = end + 1;
        }
        return result;
    }
    HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR name, IDxcBlob** result) override {
        if (!name || !result) return E_POINTER;
        *result = nullptr;
        try {
            std::filesystem::path path(name);
            // Literal paths were made absolute above. Macro-expanded includes
            // remain the compiler's responsibility; DXC normally supplies its
            // resolved -I candidate. Also accept relative callback names, using
            // the actual directories of sources already opened in this compile.
            if (!path.is_absolute()) {
                bool found = false;
                for (auto directory = includeDirectories_.rbegin(); directory != includeDirectories_.rend(); ++directory) {
                    const auto candidate = std::filesystem::absolute(*directory / path).lexically_normal();
                    std::error_code code;
                    if (candidate == scenePath_ || candidate == materialPath_ || std::filesystem::is_regular_file(candidate, code)) {
                        path = candidate; found = true; break;
                    }
                }
                if (!found) path = std::filesystem::absolute(path).lexically_normal();
            } else path = path.lexically_normal();
            if (path == engineMaterialPath_) path = materialPath_;
            std::string source;
            if (path == scenePath_) source = sceneSource_;
            else if (path == materialPath_) source = materialSource_;
            else if (!readText(path, source, lastError)) return E_FAIL;
            includeDirectories_.push_back(path.parent_path());
            source = rewrite(source, path.parent_path());
            if (source.size() > std::numeric_limits<UINT32>::max()) return E_OUTOFMEMORY;
            ComPtr<IDxcBlobEncoding> blob;
            const HRESULT hr = utils_->CreateBlob(source.data(), static_cast<UINT32>(source.size()), DXC_CP_UTF8, &blob);
            if (SUCCEEDED(hr)) *result = blob.Detach();
            return hr;
        } catch (const std::exception& exception) {
            lastError = std::string("Cannot resolve DXR include: ") + exception.what();
            return E_FAIL;
        }
    }
};

struct RayTriangle {
    XMFLOAT3 position0, position1, position2, normal;
    XMFLOAT4 color, properties;
    // Previous frame world positions for per-object motion vectors. Static or
    // newly-created objects carry their current positions.
    XMFLOAT3 previousPosition0, previousPosition1, previousPosition2;
};
struct RayGraphInstance {
    XMFLOAT4X4 worldToObject;
    XMUINT4 info;
};
static_assert(sizeof(RayGraphInstance) == 80);
struct HardwareConstants {
    std::array<float, 16> inverseViewProjection;
    std::uint32_t outputInfo[4];
    float traceOptions[4]; // reflections, realtime history cap, indirect diffuse intensity, reserved
    std::uint32_t accumulationInfo[4]; // sample offset, batch, bounces, GI method
    std::uint32_t giOptions[4]; // mode, contribution bits, pass, continuous sample sequence
    std::array<float, 16> areaLight;
    std::array<float, 4> thinLens;
};
static_assert(sizeof(RayTriangle) == 116 && sizeof(HardwareConstants) == 208);
// Bound as b6 for the resolve/temporal dispatch. Kept out of HardwareConstants
// so the trace pass keeps its existing 256-byte constant slot.
struct DenoiseConstants {
    std::array<float, 16> previousViewProjection;
    // mode (0 off, 1 spatial, 2 temporal+spatial), current-frame weight,
    // reset history, spatial iterations.
    float options[4];
};
static_assert(sizeof(DenoiseConstants) == 80);

// Compare the full frame contract rather than one combined frame hash. Geometry
// hashes are the same immutable-content identities used by the upload cache.
// Exposure is a resolve operation and is deliberately removed from this key.
struct HistoryKey {
    std::array<float, 44> sceneConstants;
    std::array<float, 16> inverseViewProjection;
    std::array<float, 4> thinLens;
    LightingConstants lighting;
    std::array<float, 16> areaLight;
    std::uint64_t positions = 0, triangles = 0, normals = 0, uvVertices = 0, uvTriangles = 0;
    std::uint64_t pipelineRevision = 0, materialRevision = 0, epoch = 0, viewId = 1;
    std::uint32_t width = 0, height = 0, maxBounces = 0, method = 0, mode = 0, contributions = 0;
    float indirectDiffuseIntensity = 1.0f;
    bool shadows = false;
    bool operator==(const HistoryKey&) const = default;
};

// The volume is world-space. Camera motion and exposure do not invalidate it,
// but the volume mapping, geometry and lighting still must match.
struct ProbeHistoryKey {
    std::array<float, 3> dimensions{};
    std::array<float, 4> origin{}, cellSize{};
    LightingConstants lighting;
    std::array<float, 16> areaLight{};
    std::array<std::uint64_t, 5> geometry{};
    std::uint64_t epoch = 0, view = 0;
    std::uint32_t rays = 0, order = 0;
    bool shadows = false;
    std::uint64_t materialRevision = 0;
    bool operator==(const ProbeHistoryKey&) const = default;
};
constexpr UINT kProbeAtlasColumns = kGiMaxProbeGridAxis * kGiMaxProbeGridAxis * 9;
constexpr UINT kProbeDepthDirections = 6; // matches ProbeLighting.hlsli
constexpr UINT kDxrDescriptorCount = 18;
constexpr UINT kGraphDescriptors = kDxrDescriptorCount * 2;

std::uint64_t hashBytes(const void* data, std::size_t bytes) {
    auto hash = UINT64_C(1469598103934665603);
    const auto* input = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < bytes; ++i) { hash ^= input[i]; hash *= UINT64_C(1099511628211); }
    return hash;
}
bool validTransform(const scene::Actor& actor) {
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(actor.transform.position[i]) || !std::isfinite(actor.transform.rotation[i]) ||
            !std::isfinite(actor.transform.scale[i]) || std::abs(actor.transform.scale[i]) < 0.0001f) return false;
    return true;
}
bool finite3(FXMVECTOR value) {
    XMFLOAT3 stored; XMStoreFloat3(&stored, value);
    return std::isfinite(stored.x) && std::isfinite(stored.y) && std::isfinite(stored.z);
}

// These small inputs completely determine gather() output. Geometry changes
// carry an explicit asset revision; moving the camera never scans mesh bytes.
struct SceneInput {
    scene::ActorId actor = 0;
    assets::AssetId mesh = 0, material = 0;
    assets::MeshGeometryKey geometry{};
    std::array<float, 14> values{}; // transform, base color, roughness, metallic
    bool grid = false, twoSided = false, cullFront = false;
    assets::MaterialDepthTest depthTest = assets::MaterialDepthTest::Less;
    bool depthWrite = true;
    std::uint32_t slot = 0;
    unsigned graph = 0, projection = 0;
    bool operator==(const SceneInput&) const = default;
};
std::vector<SceneInput> sceneInputs(const scene::World& world, const assets::AssetLibrary& assets,
                                  const assets::MaterialAsset* preview, const MaterialTable& table) {
    std::vector<SceneInput> result;
    result.reserve(world.actors.size());
    for (const auto& actor : world.actors) {
        if (actor.light || !actor.visible || !validTransform(actor)) continue;
        const auto* mesh = assets.findMesh(actor.mesh.meshId);
        if (!mesh) continue;
        const auto& t = actor.transform;
        for (std::size_t slot = 0; slot < mesh->materialSlotCount(); ++slot) {
            const auto id = actor.mesh.materialForSlot(*mesh, slot);
            const auto* material = preview && preview->id == id ? preview : assets.findMaterial(id);
            if (!material) continue;
            const auto graph = table.indices.find(id);
            result.push_back({actor.id, mesh->id, material->id, mesh->geometryKey(),
                {t.position[0], t.position[1], t.position[2], t.rotation[0], t.rotation[1], t.rotation[2],
                 t.scale[0], t.scale[1], t.scale[2], material->baseColor[0], material->baseColor[1],
                 material->baseColor[2], material->roughness, material->metallic}, material->grid, material->twoSided,
                 material->effectiveCullMode() == assets::MaterialCullMode::Front,
                 material->depthTest, material->depthWrite, static_cast<std::uint32_t>(slot),
                 graph == table.indices.end() ? 0u : graph->second + 1u,
                 graph == table.indices.end() ? 0u : graphUvProjection(*mesh)});
        }
    }
    return result;
}

bool gather(const scene::World& world, const assets::AssetLibrary& assets,
            const assets::MaterialAsset* preview, const std::vector<SceneInput>* previousInputs,
            const MaterialTable& table, std::vector<RayGraphInstance>& instances,
            std::vector<RayTriangle>& triangles,
            std::vector<XMFLOAT3>& positions, std::vector<XMFLOAT3>& normals,
            meshAttributes::RayUvData& uvData, std::string& error) {
    std::unordered_map<scene::ActorId, std::array<float, 9>> previousTransforms;
    if (previousInputs) {
        for (const auto& input : *previousInputs)
            previousTransforms[input.actor] = {input.values[0], input.values[1], input.values[2],
                input.values[3], input.values[4], input.values[5], input.values[6], input.values[7], input.values[8]};
    }
    // Reserve once from topology counts. At ten million triangles, geometric
    // vector growth otherwise briefly retains gigabytes of superseded storage.
    std::size_t expectedTriangles = 0;
    constexpr std::size_t maximumTriangles = std::numeric_limits<UINT>::max() / 3u;
    for (const auto& actor : world.actors) {
        if (actor.light || !actor.visible || !validTransform(actor)) continue;
        const auto* mesh = assets.findMesh(actor.mesh.meshId);
        if (!mesh) continue;
        const auto count = mesh->indices.size() / 3;
        if (count > maximumTriangles - expectedTriangles) {
            error = "DXR scene exceeds the addressable geometry size.";
            return false;
        }
        expectedTriangles += count;
    }
    triangles.reserve(expectedTriangles);
    positions.reserve(expectedTriangles * 3);
    normals.reserve(expectedTriangles * 3);
    for (const auto& actor : world.actors) {
        if (actor.light || !actor.visible || !validTransform(actor)) continue;
        const auto* mesh = assets.findMesh(actor.mesh.meshId);
        if (!mesh) continue;
        std::vector<const assets::MaterialAsset*> materials;
        for (std::size_t slot = 0; slot < mesh->materialSlotCount(); ++slot) {
            const auto id = actor.mesh.materialForSlot(*mesh, slot);
            materials.push_back(preview && preview->id == id ? preview : assets.findMaterial(id));
        }
        meshAttributes::validateSections(*mesh);
        const auto uvOffset = uvData.appendMesh(*mesh);
        if (mesh->indices.size() % 3 != 0) { error = "DXR mesh is not triangulated: " + mesh->name; return false; }
        const auto& t = actor.transform;
        const XMMATRIX matrix = XMMatrixScaling(t.scale[0], t.scale[1], t.scale[2]) *
            XMMatrixRotationRollPitchYaw(XMConvertToRadians(t.rotation[0]), XMConvertToRadians(t.rotation[1]), XMConvertToRadians(t.rotation[2])) *
            XMMatrixTranslation(t.position[0], t.position[1], t.position[2]);
        const XMMATRIX inverse = XMMatrixInverse(nullptr, matrix);
        const XMMATRIX normalMatrix = XMMatrixTranspose(inverse);
        std::vector<unsigned> graphTokens;
        if (!table.indices.empty()) {
            graphTokens.resize(materials.size());
            for (std::size_t slot = 0; slot < materials.size(); ++slot) {
                if (!materials[slot]) continue;
                const auto graph = table.indices.find(materials[slot]->id);
                if (graph == table.indices.end()) continue;
                RayGraphInstance instance{};
                XMStoreFloat4x4(&instance.worldToObject, inverse);
                instance.info = {graph->second, graphUvProjection(*mesh), 0, 0};
                instances.push_back(instance);
                graphTokens[slot] = static_cast<unsigned>(instances.size());
            }
        }
        const bool mirrored = std::signbit(t.scale[0]) ^ std::signbit(t.scale[1]) ^ std::signbit(t.scale[2]);
        const std::array<float, 9> currentTransform = {t.position[0], t.position[1], t.position[2],
            t.rotation[0], t.rotation[1], t.rotation[2], t.scale[0], t.scale[1], t.scale[2]};
        auto previousTransform = currentTransform;
        if (const auto found = previousTransforms.find(actor.id); found != previousTransforms.end())
            previousTransform = found->second;
        const XMMATRIX previousMatrix = XMMatrixScaling(previousTransform[6], previousTransform[7], previousTransform[8]) *
            XMMatrixRotationRollPitchYaw(XMConvertToRadians(previousTransform[3]),
                XMConvertToRadians(previousTransform[4]), XMConvertToRadians(previousTransform[5])) *
            XMMatrixTranslation(previousTransform[0], previousTransform[1], previousTransform[2]);
        for (std::size_t index = 0; index < mesh->indices.size(); index += 3) {
            const auto slot = mesh->materialSlotForIndex(static_cast<std::uint32_t>(index));
            if (slot >= materials.size()) { error = "DXR material section index is invalid."; return false; }
            const auto* material = materials[slot];
            if (!material) continue;
            XMVECTOR points[3], previousPoints[3], vertexNormals[3];
            for (unsigned vertex = 0; vertex < 3; ++vertex) {
                const auto offset = mesh->indices[index + vertex];
                if (offset >= mesh->vertices.size()) { error = "DXR mesh index out of range: " + mesh->name; return false; }
                const auto& input = mesh->vertices[offset];
                const XMVECTOR local = XMVectorSet(input.position[0], input.position[1], input.position[2], 1);
                points[vertex] = XMVector3TransformCoord(local, matrix);
                previousPoints[vertex] = XMVector3TransformCoord(local, previousMatrix);
                vertexNormals[vertex] = XMVector3TransformNormal(XMVectorSet(input.normal[0], input.normal[1], input.normal[2], 0), normalMatrix);
                if (!finite3(points[vertex])) { error = "DXR mesh has a non-finite world position: " + mesh->name; return false; }
            }
            const XMVECTOR cross = XMVector3Cross(XMVectorSubtract(points[1], points[0]), XMVectorSubtract(points[2], points[0]));
            const float area = XMVectorGetX(XMVector3LengthSq(cross));
            if (!std::isfinite(area)) { error = "DXR mesh has an overflowing triangle: " + mesh->name; return false; }
            if (area < 1e-12f) continue;
            if (triangles.size() >= std::numeric_limits<UINT>::max() / 3u) {
                error = "DXR scene exceeds the addressable geometry size."; return false;
            }
            const XMVECTOR faceNormal = XMVectorScale(XMVector3Normalize(cross), mirrored ? -1.0f : 1.0f);
            RayTriangle triangle{};
            XMStoreFloat3(&triangle.position0, points[0]); XMStoreFloat3(&triangle.position1, points[1]);
            XMStoreFloat3(&triangle.position2, points[2]); XMStoreFloat3(&triangle.normal, faceNormal);
            XMStoreFloat3(&triangle.previousPosition0, previousPoints[0]);
            XMStoreFloat3(&triangle.previousPosition1, previousPoints[1]);
            XMStoreFloat3(&triangle.previousPosition2, previousPoints[2]);
            triangle.color = {material->baseColor[0], material->baseColor[1], material->baseColor[2],
                uvData.appendTriangle(*mesh, index, uvOffset)};
            triangle.properties = {material->roughness, material->metallic,
                std::bit_cast<float>(graphTokens.empty() ? 0u : graphTokens[slot]),
                static_cast<float>((material->grid ? 1u : 0u) | (material->twoSided ? 2u : 0u) |
                    (material->effectiveCullMode() == assets::MaterialCullMode::Front ? 4u : 0u))};
            triangles.push_back(triangle);
            for (unsigned vertex = 0; vertex < 3; ++vertex) {
                XMFLOAT3 position, normal;
                XMStoreFloat3(&position, points[vertex]); positions.push_back(position);
                XMVECTOR n = vertexNormals[vertex];
                if (!finite3(n) || XMVectorGetX(XMVector3LengthSq(n)) < 1e-12f) n = faceNormal;
                XMStoreFloat3(&normal, XMVector3Normalize(n)); normals.push_back(normal);
            }
        }
    }
    return true;
}

D3D12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES result{}; result.Type = type;
    result.CreationNodeMask = result.VisibleNodeMask = 1; return result;
}
D3D12_RESOURCE_DESC bufferDescription(std::uint64_t bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC result{};
    result.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; result.Width = std::max<std::uint64_t>(bytes, 256);
    result.Height = result.DepthOrArraySize = result.MipLevels = 1;
    result.SampleDesc.Count = 1; result.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; result.Flags = flags;
    return result;
}
void uavBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource) {
    D3D12_RESOURCE_BARRIER barrier{}; barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource; list->ResourceBarrier(1, &barrier);
}

bool validateGraphLayout(ID3D12ShaderReflection* reflection, const D3D12_SHADER_INPUT_BIND_DESC& binding) {
    const auto* name = binding.Name;
    const bool graph = binding.BindPoint == 18;
    if (std::strcmp(name, graph ? "rayMaterialGraphs" : "rayGraphInstances") != 0) return false;
    auto* field = reflection->GetConstantBufferByName(name)->GetVariableByIndex(0);
    D3D12_SHADER_VARIABLE_DESC variable{};
    D3D12_SHADER_TYPE_DESC shape{};
    if (FAILED(field->GetDesc(&variable)) || FAILED(field->GetType()->GetDesc(&shape)) ||
        shape.Class != D3D_SVC_STRUCT) return false;
    const auto member = [&](const char* key, UINT offset, D3D_SHADER_VARIABLE_TYPE type,
                            UINT count = 0, bool matrix = false) {
        D3D12_SHADER_TYPE_DESC desc{};
        return SUCCEEDED(field->GetType()->GetMemberTypeByName(key)->GetDesc(&desc)) &&
            desc.Offset == offset && desc.Type == type && desc.Elements == count && desc.Columns == 4 &&
            desc.Class == (matrix ? D3D_SVC_MATRIX_ROWS : D3D_SVC_VECTOR) && desc.Rows == (matrix ? 4u : 1u);
    };
    if (graph)
        return variable.Size == sizeof(MaterialGraphConstants) && shape.Members == 4 &&
            member("graphProgram", offsetof(MaterialGraphConstants, program), D3D_SVT_UINT) &&
            member("graphInstructions", offsetof(MaterialGraphConstants, instructions), D3D_SVT_UINT, 16) &&
            member("graphValues", offsetof(MaterialGraphConstants, values), D3D_SVT_FLOAT, 16) &&
            member("graphInputDefaults", offsetof(MaterialGraphConstants, inputDefaults), D3D_SVT_FLOAT, 48);
    return variable.Size == sizeof(RayGraphInstance) && shape.Members == 2 &&
        member("worldToObject", offsetof(RayGraphInstance, worldToObject), D3D_SVT_FLOAT, 0, true) &&
        member("info", offsetof(RayGraphInstance, info), D3D_SVT_UINT);
}

bool validateShader(IDxcUtils* utils, IDxcResult* result, bool graphVariant, std::string& error) {
    ComPtr<IDxcBlob> reflectionBlob;
    if (failed(result->GetOutput(DXC_OUT_REFLECTION, IID_PPV_ARGS(&reflectionBlob), nullptr), "Get DXR shader reflection", error)) return false;
    const DxcBuffer buffer{reflectionBlob->GetBufferPointer(), reflectionBlob->GetBufferSize(), DXC_CP_ACP};
    ComPtr<ID3D12ShaderReflection> reflection;
    if (failed(utils->CreateReflection(&buffer, IID_PPV_ARGS(&reflection)), "Reflect DXR shader", error)) return false;
    D3D12_SHADER_DESC description{};
    if (failed(reflection->GetDesc(&description), "Read DXR shader reflection", error)) return false;
    bool scene = false, hardware = false, lighting = false, acceleration = false, triangles = false, normals = false;
    bool denoise = false, probe = false;
    unsigned uavMask = 0, historySrvs = 0, graphBindings = 0;
    for (UINT index = 0; index < description.BoundResources; ++index) {
        D3D12_SHADER_INPUT_BIND_DESC binding{};
        if (failed(reflection->GetResourceBindingDesc(index, &binding), "Read DXR binding", error)) return false;
        if (graphVariant && binding.Space == 0 && binding.Type == D3D_SIT_TEXTURE &&
            binding.BindPoint == 24 && binding.BindCount == maxRayGraphTextures &&
            binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D && binding.ReturnType == D3D_RETURN_TYPE_FLOAT &&
            std::strcmp(binding.Name, "rayGraphTextures") == 0) {
            graphBindings |= 1u;
            continue;
        }
        if (binding.Space != 0 || binding.BindCount != 1) { error = "Unexpected DXR descriptor array or register space."; return false; }
        if (binding.Type == D3D_SIT_CBUFFER && (binding.BindPoint == 0 || binding.BindPoint == 5)) {
            const bool isScene = binding.BindPoint == 0;
            auto* constants = reflection->GetConstantBufferByName(binding.Name);
            D3D12_SHADER_BUFFER_DESC constantDescription{};
            if (failed(constants->GetDesc(&constantDescription), "Read DXR constant buffer", error)) return false;
            if (constantDescription.Size != (isScene ? 176u : 208u)) {
                error = std::string(binding.Name) + ": DXR constant buffer size does not match the CPU contract."; return false;
            }
            struct Field { const char* name; UINT offset, size; };
            static constexpr Field sceneFields[] = {{"viewProjection",0,64},{"cameraPosition",64,16},{"baseColor",80,16},
                {"lightDirectionIntensity",96,16},{"parameters",112,16},{"viewportDebug",128,16},
                {"cameraForward",144,16},{"cameraLensParams",160,16}};
            static constexpr Field hardwareFields[] = {{"inverseViewProjection",0,64},{"outputInfo",64,16},
                {"traceOptions",80,16},{"accumulationInfo",96,16},{"giOptions",112,16},
                {"areaLightCenter",128,16},{"areaLightU",144,16},{"areaLightV",160,16},{"areaLightRadiance",176,16},
                {"thinLens",192,16}};
            const Field* fields = isScene ? sceneFields : hardwareFields;
            const auto count = isScene ? std::size(sceneFields) : std::size(hardwareFields);
            for (std::size_t fieldIndex = 0; fieldIndex < count; ++fieldIndex) {
                const auto& field = fields[fieldIndex]; D3D12_SHADER_VARIABLE_DESC variable{};
                auto* reflectedVariable = constants->GetVariableByName(field.name);
                if (FAILED(reflectedVariable->GetDesc(&variable)) || variable.StartOffset != field.offset || variable.Size != field.size) {
                    error = std::string("DXR constant field contract mismatch: ") + field.name; return false;
                }
                D3D12_SHADER_TYPE_DESC type{};
                if (FAILED(reflectedVariable->GetType()->GetDesc(&type)) ||
                    type.Type != ((std::strcmp(field.name, "outputInfo") == 0 ||
                        std::strcmp(field.name, "accumulationInfo") == 0 ||
                        std::strcmp(field.name, "giOptions") == 0) ? D3D_SVT_UINT : D3D_SVT_FLOAT) ||
                    (field.size == 64 && (type.Class != D3D_SVC_MATRIX_ROWS || type.Rows != 4 || type.Columns != 4)) ||
                    (field.size == 16 && (type.Class != D3D_SVC_VECTOR || type.Columns != 4))) {
                    error = std::string("DXR constant field type mismatch: ") + field.name; return false;
                }
            }
            if (isScene) scene = true; else hardware = true;
        } else if (binding.Type == D3D_SIT_CBUFFER && binding.BindPoint == 7) {
            if (std::strcmp(binding.Name, "LightingConstants") != 0) {
                error = "DXR b7 must be the shared LightingConstants buffer."; return false;
            }
            auto* constants = reflection->GetConstantBufferByName(binding.Name);
            D3D12_SHADER_BUFFER_DESC lightingDescription{};
            if (FAILED(constants->GetDesc(&lightingDescription)) || lightingDescription.Size != sizeof(LightingConstants)) {
                error = "DXR LightingConstants must match the 3104-byte CPU layout."; return false;
            }
            const char* fields[] = {"lightInfo", "skyColor", "sceneLights"};
            const UINT offsets[] = {0, 16, 32};
            const UINT sizes[] = {16, 16, sizeof(GpuLight) * maxSceneLights};
            for (UINT field = 0; field < std::size(fields); ++field) {
                auto* variable = constants->GetVariableByName(fields[field]);
                D3D12_SHADER_VARIABLE_DESC layout{};
                D3D12_SHADER_TYPE_DESC type{};
                if (FAILED(variable->GetDesc(&layout)) || layout.StartOffset != offsets[field] || layout.Size != sizes[field] ||
                    FAILED(variable->GetType()->GetDesc(&type))) {
                    error = std::string("DXR lighting field layout mismatch: ") + fields[field]; return false;
                }
                if (field < 2) {
                    if (type.Type != D3D_SVT_FLOAT || type.Class != D3D_SVC_VECTOR || type.Rows != 1 || type.Columns != 4 || type.Elements != 0) {
                        error = std::string("DXR lighting field must be float4: ") + fields[field]; return false;
                    }
                } else {
                    if (type.Class != D3D_SVC_STRUCT || type.Elements != maxSceneLights || type.Members != 6) {
                        error = "DXR sceneLights requires 32 six-vector light structures."; return false;
                    }
                    const char* members[] = {"positionType", "directionRange", "colorIntensity", "axisUWidth", "axisVHeight", "spotShadow"};
                    for (UINT memberIndex = 0; memberIndex < std::size(members); ++memberIndex) {
                        D3D12_SHADER_TYPE_DESC member{};
                        if (FAILED(variable->GetType()->GetMemberTypeByName(members[memberIndex])->GetDesc(&member)) ||
                            member.Offset != memberIndex * 16 || member.Type != D3D_SVT_FLOAT || member.Class != D3D_SVC_VECTOR ||
                            member.Rows != 1 || member.Columns != 4 || member.Elements != 0) {
                            error = std::string("DXR lighting member layout mismatch: ") + members[memberIndex]; return false;
                        }
                    }
                }
            }
            lighting = true;
        } else if (binding.Type == D3D_SIT_CBUFFER && binding.BindPoint == 8) {
            if (std::strcmp(binding.Name, "DenoiseConstants") != 0) {
                error = "DXR b8 must be the temporal reconstruction DenoiseConstants buffer."; return false;
            }
            auto* constants = reflection->GetConstantBufferByName(binding.Name);
            D3D12_SHADER_BUFFER_DESC denoiseDescription{};
            if (FAILED(constants->GetDesc(&denoiseDescription)) || denoiseDescription.Size != 80) {
                error = "DXR DenoiseConstants must match the 80-byte CPU layout."; return false;
            }
            struct Field { const char* name; UINT offset, size; };
            static constexpr Field fields[] = {
                {"denoisePreviousViewProjection", 0, 64}, {"denoiseOptions", 64, 16}};
            for (const auto& field : fields) {
                D3D12_SHADER_VARIABLE_DESC variable{};
                auto* reflectedVariable = constants->GetVariableByName(field.name);
                if (FAILED(reflectedVariable->GetDesc(&variable)) || variable.StartOffset != field.offset ||
                    variable.Size != field.size) {
                    error = std::string("DXR denoise field contract mismatch: ") + field.name; return false;
                }
            }
            denoise = true;
        } else if (binding.Type == D3D_SIT_CBUFFER && binding.BindPoint == 9) {
            if (std::strcmp(binding.Name, "ProbeConstants") != 0) {
                error = "DXR b9 must be the shared ProbeConstants buffer."; return false;
            }
            auto* constants = reflection->GetConstantBufferByName(binding.Name);
            D3D12_SHADER_BUFFER_DESC probeDescription{};
            if (FAILED(constants->GetDesc(&probeDescription)) || probeDescription.Size != 80) {
                error = "DXR ProbeConstants must match the 80-byte CPU layout."; return false;
            }
            const char* fields[] = {"probeGrid", "probeOrigin", "probeParameters", "probeLayout", "probeCellSize"};
            for (UINT field = 0; field < std::size(fields); ++field) {
                D3D12_SHADER_VARIABLE_DESC variable{};
                D3D12_SHADER_TYPE_DESC type{};
                auto* reflected = constants->GetVariableByName(fields[field]);
                if (FAILED(reflected->GetDesc(&variable)) || FAILED(reflected->GetType()->GetDesc(&type)) ||
                    variable.StartOffset != field * 16 || variable.Size != 16 ||
                    type.Type != D3D_SVT_FLOAT || type.Class != D3D_SVC_VECTOR ||
                    type.Rows != 1 || type.Columns != 4) {
                    error = std::string("DXR probe constant field mismatch: ") + fields[field]; return false;
                }
            }
            probe = true;
        } else if (graphVariant && binding.Type == D3D_SIT_STRUCTURED &&
                   (binding.BindPoint == 18 || binding.BindPoint == 19)) {
            if (!validateGraphLayout(reflection.Get(), binding)) {
                error = std::string("DXR material graph layout mismatch: ") + binding.Name;
                return false;
            }
            graphBindings |= binding.BindPoint == 18 ? 2u : 4u;
        } else if (graphVariant && binding.Type == D3D_SIT_SAMPLER && binding.BindPoint == 2 &&
                   std::strcmp(binding.Name, "graphSampler") == 0) {
            graphBindings |= 8u;
        } else if (binding.Type == D3D_SIT_STRUCTURED && (binding.BindPoint == 4 || binding.BindPoint == 8)) {
            // DXC exposes a structured resource as RESOURCE_BIND_INFO with a
            // single $Element variable. Validate the element itself, since a
            // valid register binding alone cannot protect a structured upload.
            auto* resource = reflection->GetConstantBufferByName(binding.Name);
            D3D12_SHADER_BUFFER_DESC resourceDescription{};
            if (FAILED(resource->GetDesc(&resourceDescription)) || resourceDescription.Variables != 1) {
                error = std::string("Cannot reflect DXR structured element: ") + binding.Name; return false;
            }
            auto* element = resource->GetVariableByIndex(0);
            D3D12_SHADER_VARIABLE_DESC variable{};
            D3D12_SHADER_TYPE_DESC elementType{};
            if (FAILED(element->GetDesc(&variable)) || FAILED(element->GetType()->GetDesc(&elementType))) {
                error = std::string("Cannot read DXR structured element: ") + binding.Name; return false;
            }
            if (binding.BindPoint == 4) {
                if (variable.Size != sizeof(RayTriangle) || elementType.Class != D3D_SVC_STRUCT || elementType.Members != 9) {
                    error = "DXR rayTriangles requires the renderer's 116-byte RayTriangle structure."; return false;
                }
                const char* names[] = {"position0", "position1", "position2", "normal", "color", "properties",
                    "previousPosition0", "previousPosition1", "previousPosition2"};
                const UINT offsets[] = {0, 12, 24, 36, 48, 64, 80, 92, 104};
                for (UINT memberIndex = 0; memberIndex < std::size(names); ++memberIndex) {
                    D3D12_SHADER_TYPE_DESC member{};
                    const UINT columns = (memberIndex == 4 || memberIndex == 5) ? 4u : 3u;
                    if (FAILED(element->GetType()->GetMemberTypeByName(names[memberIndex])->GetDesc(&member)) ||
                        member.Offset != offsets[memberIndex] || member.Type != D3D_SVT_FLOAT ||
                        member.Class != D3D_SVC_VECTOR || member.Rows != 1 || member.Columns != columns) {
                        error = std::string("DXR RayTriangle layout mismatch: ") + names[memberIndex]; return false;
                    }
                }
                triangles = true;
            } else {
                if (variable.Size != sizeof(XMFLOAT3) || elementType.Type != D3D_SVT_FLOAT ||
                    elementType.Class != D3D_SVC_VECTOR || elementType.Rows != 1 || elementType.Columns != 3) {
                    error = "DXR vertex normals require tightly packed float3 elements."; return false;
                }
                normals = true;
            }
        }
        else if (binding.Type == D3D_SIT_STRUCTURED &&
                 ((binding.BindPoint == 10 && std::strcmp(binding.Name, "rayUvVertices") == 0) ||
                  (binding.BindPoint == 11 && std::strcmp(binding.Name, "rayUvTriangles") == 0))) {
            auto* resource = reflection->GetConstantBufferByName(binding.Name);
            D3D12_SHADER_VARIABLE_DESC variable{}; D3D12_SHADER_TYPE_DESC type{};
            auto* element = resource->GetVariableByIndex(0);
            if (FAILED(element->GetDesc(&variable)) || FAILED(element->GetType()->GetDesc(&type)) ||
                variable.Size != 16 || type.Class != D3D_SVC_VECTOR || type.Rows != 1 || type.Columns != 4 ||
                type.Type != (binding.BindPoint == 10 ? D3D_SVT_FLOAT : D3D_SVT_UINT)) {
                error = "DXR UV resources require tightly packed float4 / uint4 elements."; return false;
            }
        }
        else if (binding.Type == D3D_SIT_RTACCELERATIONSTRUCTURE && binding.BindPoint == 7) acceleration = true;
        else if (binding.Type == D3D_SIT_UAV_RWTYPED && binding.BindPoint <= 11 &&
                 binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D && binding.ReturnType == D3D_RETURN_TYPE_FLOAT) {
            uavMask |= 1u << binding.BindPoint;
        }
        else if (binding.Type == D3D_SIT_TEXTURE && binding.BindPoint >= 12 && binding.BindPoint <= 15 &&
                 binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D && binding.ReturnType == D3D_RETURN_TYPE_FLOAT) {
            historySrvs |= 1u << (binding.BindPoint - 12);
        }
        else if (binding.Type == D3D_SIT_TEXTURE &&
                 ((binding.BindPoint == 16 && std::strcmp(binding.Name, "probeAtlasPrevious") == 0) ||
                  (binding.BindPoint == 17 && std::strcmp(binding.Name, "probeDepthPrevious") == 0)) &&
                 binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D && binding.ReturnType == D3D_RETURN_TYPE_FLOAT) {
            historySrvs |= 1u << (binding.BindPoint - 12);
        }
        else { error = std::string("Unexpected DXR shader resource: ") + binding.Name; return false; }
    }
    UINT x = 0, y = 0, z = 0; reflection->GetThreadGroupSize(&x, &y, &z);
    if (graphVariant && graphBindings != 15u) {
        error = "DXR material graph requires t18/t19 programs and instances, t24 textures and s2 sampler. "
            "Check the engine shader directory (binding mask " + std::to_string(graphBindings) + "/15).";
        return false;
    }
    if (!(scene && hardware && lighting && acceleration && triangles && normals && denoise && probe) ||
        uavMask != 0xfffu || historySrvs != 0x3fu || x != 8 || y != 8 || z != 1) {
        error = "DXR shader must preserve b0/b5/b7/b8/b9, t4/t7/t8/t12..t17, u0..u11 and the 8x8x1 thread-group contract. (uavMask=" +
            std::to_string(uavMask) + ", historySrvs=" + std::to_string(historySrvs) +
            ", flags=" + std::to_string(scene) + std::to_string(hardware) + std::to_string(lighting) +
            std::to_string(acceleration) + std::to_string(triangles) + std::to_string(normals) +
            std::to_string(denoise) + std::to_string(probe) + ")";
        return false;
    }
    return true;
}
} // namespace

struct HardwareRayTracing::Impl {
    // The DLL outlives every compiler object created through it.
    Library compilerLibrary;
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> compiler;
    // Fence completion registrations can outlive a timed-out wait. Keep their
    // event alive until both native devices and all shared fences are released.
    Handle event;
    ComPtr<ID3D11Device5> device11;
    ComPtr<ID3D11DeviceContext4> context11;
    ComPtr<ID3D11Fence> fence11;
    ComPtr<ID3D12Device5> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList4> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12InfoQueue> infoQueue;
    UINT64 nextFence = 0, submitted = 0;
    // One batch in flight. Realtime trace + resolve is the largest batch.
    static constexpr UINT maxTimingQueries = 4;
    ComPtr<ID3D12QueryHeap> timingQueries;
    ComPtr<ID3D12Resource> timingReadback;
    UINT64 timingFrequency = 0;
    UINT pendingTimingQueries = 0;
    HardwareTransportTiming pendingTiming{}, lastTiming{};
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12RootSignature> graphRootSignature;
    ComPtr<ID3D12PipelineState> graphPipeline;
    std::string graphCustomSource, rejectedGraphSource, graphError;
    ComPtr<ID3D12Resource> graphPrograms, graphInstances;
    std::uint64_t graphRevision = 0, denoiseTopology = 0;
    std::vector<std::shared_ptr<GraphTexture>> boundGraphTextures;
    bool graphUploadSubmitted = false;
    bool buildPipeline(const std::filesystem::path& root, const std::filesystem::path& materialPath,
                       const std::string& sceneSource, const std::string& materialSource,
                       const std::string* customSource, ComPtr<ID3D12RootSignature>& rootCandidate,
                       ComPtr<ID3D12PipelineState>& candidate, std::string& error);
    ComPtr<ID3D12DescriptorHeap> descriptors;
    ComPtr<ID3D12Resource> outputTexture, accumulationTexture, normalGuide, indirectTexture, albedoGuide;
    ComPtr<ID3D12Resource> probeAtlasTexture, probeDepthTexture, probeAtlasHistory, probeDepthHistory;
    ComPtr<ID3D11Texture2D> sharedProbeAtlas, sharedProbeDepth;
    D3D12_RESOURCE_STATES nativeProbeAtlasState = D3D12_RESOURCE_STATE_COMMON;
    bool probeAtlasReady = false, probeHistoryValid = false;
    std::uint32_t probeFrame = 0;
    ProbeHistoryKey probeKey{};
    // Per-object motion: world position of the primary surface in the previous
    // frame. RGBA32F with w=0 for background.
    ComPtr<ID3D12Resource> primaryPreviousPosition;
    // Realtime temporal reconstruction: fixed read/write history pairs, copied
    // read<-write after each resolve so descriptors never need swapping.
    ComPtr<ID3D12Resource> historyIndirectRead, historyIndirectWrite;
    ComPtr<ID3D12Resource> historyGeometryRead, historyGeometryWrite;
    // Previous-frame ReSTIR indirect reservoir estimate (rgb, confidence).
    ComPtr<ID3D12Resource> restirReservoirRead, restirReservoirWrite;
    ComPtr<ID3D12Resource> restirDirectRead, restirDirectWrite;
    std::array<float, 16> previousViewProjection{};
    HistoryKey denoiseKey{};
    HistoryKey restirKey{};
    bool denoiseHistoryValid = false;
    bool restirHistoryValid = false;
    bool restirDirectHistoryValid = false;
    ComPtr<ID3D11Texture2D> sharedOutput, sharedIndirect;
    ComPtr<ID3D11ShaderResourceView> indirectView;
    bool indirectReady = false;
    std::uint32_t width = 0, height = 0;
    ComPtr<ID3D12Resource> constants, triangleData, normalData, uvVertexData, uvTriangleData;
    ComPtr<ID3D12Resource> vertexData, instanceData, blas, tlas, scratch;
    std::uint64_t positionHash = 0, triangleHash = 0, normalHash = 0, uvVertexHash = 0, uvTriangleHash = 0;
    std::uint32_t triangleCount = 0;
    bool geometryReady = false, capable = false;
    // Native D3D12 mode shares the raster device/queue and exposes D3D12
    // resources directly; no DX11 objects or shared handles exist.
    bool native = false;
    D3D12_RESOURCE_STATES nativeOutputState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES nativeIndirectState = D3D12_RESOURCE_STATE_COMMON;
    std::vector<SceneInput> cachedSceneInputs;
    bool sceneInputsValid = false;
    std::uint64_t dispatches = 0;
    HistoryKey historyKey{};
    bool historyValid = false;
    std::uint32_t accumulatedSamples = 0, sampleSequence = 0;
    std::uint64_t pipelineRevision = 0;
    GlobalIlluminationStatus giStatus;
    std::string message = "Hardware ray tracing has not been initialized.";

    bool createDescriptorHeap(std::string& error) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        desc.NumDescriptors = kGraphDescriptors + maxRayGraphTextures;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (failed(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&descriptors)),
                   "Create DXR descriptors", error)) return false;
        // The second block remains null. Bind those descriptors for whichever
        // branch the shared compute entry does not use, including when the
        // inactive resources still exist in a raster-owned state.
        const auto stride = device->GetDescriptorHandleIncrementSize(desc.Type);
        auto slot = descriptors->GetCPUDescriptorHandleForHeapStart();
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = uav.Format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        for (UINT index = 0; index < desc.NumDescriptors; ++index, slot.ptr += stride) {
            const UINT shaderSlot = index % kDxrDescriptorCount;
            if (index < kGraphDescriptors && (shaderSlot < 10 || shaderSlot == 14 || shaderSlot == 15))
                device->CreateUnorderedAccessView(nullptr, nullptr, &uav, slot);
            else device->CreateShaderResourceView(nullptr, &srv, slot);
        }
        return true;
    }

    ~Impl() {
        if (native) {
            // The shared raster device waits for idle during shutdown; the
            // native queue is not owned here, so do not submit extra work.
            return;
        }
        // A module owns all its DX12 submissions. Drain DX11 copies as well,
        // before shared resources/fences and the compiler library are released.
        if (queue && fence && context11 && fence11 && event.value) {
            std::string ignored;
            if (SUCCEEDED(context11->Signal(fence11.Get(), ++nextFence))) {
                context11->Flush(); wait(nextFence, ignored);
            }
            wait(submitted, ignored);
        }
    }
    bool wait(UINT64 value, std::string& error) const {
        if (!value || !fence || fence->GetCompletedValue() >= value) {
            if (fence && fence->GetCompletedValue() == UINT64_MAX) {
                error = "DXR device was removed."; return false;
            }
            return true;
        }
        if (!event.value) { error = "The DXR completion event is unavailable."; return false; }
        if (failed(fence->SetEventOnCompletion(value, event.value), "Set DXR completion event", error)) return false;
        const ULONGLONG deadline = GetTickCount64() + 10000;
        for (;;) {
            const UINT64 completed = fence->GetCompletedValue();
            if (completed == UINT64_MAX) { error = "DXR device was removed."; return false; }
            if (completed >= value) return true;
            if (device && failed(device->GetDeviceRemovedReason(), "DXR device removed", error)) return false;
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                error = "Timed out waiting for hardware ray tracing (10 seconds)."; return false;
            }
            // A previous timeout leaves a valid event registration behind. Its
            // later signal is only a wake-up: success always requires this
            // call's actual fence value, never merely WAIT_OBJECT_0.
            const DWORD result = WaitForSingleObject(event.value,
                static_cast<DWORD>(std::min<ULONGLONG>(250, deadline - now)));
            if (result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT) {
                error = "Cannot wait for hardware ray tracing (Win32 " + std::to_string(GetLastError()) + ").";
                return false;
            }
        }
    }
    bool createBuffer(std::uint64_t bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                      D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& resource, std::string& error) {
        const auto properties = heap(type); const auto description = bufferDescription(bytes, flags);
        return !failed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description,
            state, nullptr, IID_PPV_ARGS(&resource)), "Create DXR buffer", error);
    }
    bool prepareGpuTiming() {
        if (timingQueries) return true;
        UINT64 frequency = 0;
        if (FAILED(queue->GetTimestampFrequency(&frequency)) || !frequency) return false;
        D3D12_QUERY_HEAP_DESC description{};
        description.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        description.Count = maxTimingQueries;
        ComPtr<ID3D12QueryHeap> queries;
        if (FAILED(device->CreateQueryHeap(&description, IID_PPV_ARGS(&queries)))) return false;
        ComPtr<ID3D12Resource> readback;
        std::string ignored;
        if (!createBuffer(maxTimingQueries * sizeof(UINT64), D3D12_HEAP_TYPE_READBACK,
                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, readback, ignored)) return false;
        timingQueries = std::move(queries);
        timingReadback = std::move(readback);
        timingFrequency = frequency;
        return true;
    }
    // The existing allocator/upload reuse wait has completed this submission.
    void readCompletedGpuTiming() {
        if (!pendingTimingQueries) return;
        const UINT count = pendingTimingQueries;
        pendingTimingQueries = 0;
        std::array<UINT64, maxTimingQueries> ticks{};
        const D3D12_RANGE range{0, count * sizeof(UINT64)};
        void* mapped = nullptr;
        if (FAILED(timingReadback->Map(0, &range, &mapped))) return;
        std::memcpy(ticks.data(), mapped, range.End);
        const D3D12_RANGE noWrites{0, 0};
        timingReadback->Unmap(0, &noWrites);
        double milliseconds = 0.0;
        for (UINT index = 0; index < count; index += 2) {
            if (ticks[index + 1] < ticks[index]) return;
            milliseconds += static_cast<double>(ticks[index + 1] - ticks[index]) * 1000.0 /
                static_cast<double>(timingFrequency);
        }
        lastTiming = pendingTiming;
        lastTiming.gpuMs = milliseconds;
    }
    bool upload(const void* bytes, std::size_t size, ComPtr<ID3D12Resource>& resource, std::string& error) {
        if (!resource || resource->GetDesc().Width < size) {
            ComPtr<ID3D12Resource> candidate;
            if (!createBuffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                              D3D12_RESOURCE_FLAG_NONE, candidate, error)) return false;
            resource = std::move(candidate);
        }
        void* mapped = nullptr; const D3D12_RANGE readRange{0, 0};
        if (failed(resource->Map(0, &readRange, &mapped), "Map DXR upload", error)) return false;
        if (size) std::memcpy(mapped, bytes, size);
        const D3D12_RANGE writtenRange{0, size}; resource->Unmap(0, &writtenRange); return true;
    }
    // Called only after the preceding submission's fence. Rewriting the heap
    // while a trace is in flight would invalidate descriptors used by that trace.
    bool updateGraphTable(const MaterialTable& table, std::string& error) {
        if (graphUploadSubmitted) {
            for (const auto& texture : boundGraphTextures) texture->staging.Reset();
            graphUploadSubmitted = false;
        }
        if (graphRevision == table.revision) return true;
        if (!table.programs.empty() && !upload(table.programs.data(),
                table.programs.size() * sizeof(MaterialGraphConstants), graphPrograms, error)) return false;
        const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto slot = descriptors->GetCPUDescriptorHandleForHeapStart();
        slot.ptr += static_cast<SIZE_T>(kGraphDescriptors) * stride;
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        const auto size = std::max(table.textures.size(), boundGraphTextures.size());
        for (std::size_t i = 0; i < size; ++i, slot.ptr += stride) {
            auto* image = i < table.textures.size() ? table.textures[i]->image.Get() : nullptr;
            view.Format = image ? image->GetDesc().Format : DXGI_FORMAT_R8G8B8A8_UNORM;
            device->CreateShaderResourceView(image, &view, slot);
        }
        boundGraphTextures = table.textures;
        graphRevision = table.revision;
        return true;
    }
    void recordGraphUploads() {
        for (const auto& texture : boundGraphTextures) {
            if (!texture->staging) continue;
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = texture->staging.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = texture->footprint;
            dst.pResource = texture->image.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = dst.pResource;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            list->ResourceBarrier(1, &barrier);
        }
    }
    bool prepareDenoiseHistory(std::uint32_t w, std::uint32_t h, std::string& error) {
        if (historyIndirectRead && historyIndirectWrite && historyGeometryRead && historyGeometryWrite &&
            restirReservoirRead && restirReservoirWrite && restirDirectRead && restirDirectWrite &&
            width == w && height == h) return true;
        const auto properties = heap(D3D12_HEAP_TYPE_DEFAULT);
        const auto makeImage = [&](DXGI_FORMAT format, D3D12_RESOURCE_STATES initialState,
            ComPtr<ID3D12Resource>& resource, const char* operation) {
            D3D12_RESOURCE_DESC description{};
            description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            description.Width = w; description.Height = h;
            description.DepthOrArraySize = description.MipLevels = 1;
            description.Format = format; description.SampleDesc.Count = 1;
            description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            return !failed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description,
                initialState, nullptr, IID_PPV_ARGS(&resource)), operation, error);
        };
        ComPtr<ID3D12Resource> indirectRead, indirectWrite, geometryRead, geometryWrite;
        if (!makeImage(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                indirectRead, "Create GI history read image") ||
            !makeImage(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                indirectWrite, "Create GI history write image") ||
            !makeImage(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                geometryRead, "Create GI history geometry read image") ||
            !makeImage(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                geometryWrite, "Create GI history geometry write image") ||
            !makeImage(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                restirReservoirRead, "Create ReSTIR reservoir read image") ||
            !makeImage(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                restirReservoirWrite, "Create ReSTIR reservoir write image") ||
            !makeImage(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                restirDirectRead, "Create ReSTIR direct reservoir read image") ||
            !makeImage(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                restirDirectWrite, "Create ReSTIR direct reservoir write image")) return false;
        const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto descriptor = descriptors->GetCPUDescriptorHandleForHeapStart();
        descriptor.ptr += stride * 5;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        device->CreateUnorderedAccessView(indirectWrite.Get(), nullptr, &uav, descriptor);
        descriptor.ptr += stride;
        uav.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        device->CreateUnorderedAccessView(geometryWrite.Get(), nullptr, &uav, descriptor);
        descriptor.ptr += stride;
        // u7 is the primary previous-position image, written by prepareOutput.
        descriptor.ptr += stride;
        uav.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        device->CreateUnorderedAccessView(restirReservoirWrite.Get(), nullptr, &uav, descriptor);
        descriptor.ptr += stride;
        device->CreateUnorderedAccessView(restirDirectWrite.Get(), nullptr, &uav, descriptor);
        descriptor.ptr += stride;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(indirectRead.Get(), &srv, descriptor);
        descriptor.ptr += stride;
        srv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        device->CreateShaderResourceView(geometryRead.Get(), &srv, descriptor);
        descriptor.ptr += stride;
        device->CreateShaderResourceView(restirReservoirRead.Get(), &srv, descriptor);
        descriptor.ptr += stride;
        device->CreateShaderResourceView(restirDirectRead.Get(), &srv, descriptor);
        historyIndirectRead = std::move(indirectRead); historyIndirectWrite = std::move(indirectWrite);
        historyGeometryRead = std::move(geometryRead); historyGeometryWrite = std::move(geometryWrite);
        denoiseHistoryValid = false;
        restirHistoryValid = false;
        restirDirectHistoryValid = false;
        return true;
    }
    bool prepareOutput(std::uint32_t w, std::uint32_t h, UINT64 dx11Done, std::string& error) {
        if (native) {
            if (outputTexture && accumulationTexture && normalGuide && indirectTexture && albedoGuide &&
                primaryPreviousPosition && historyIndirectRead && historyIndirectWrite &&
                historyGeometryRead && historyGeometryWrite && restirReservoirRead && restirReservoirWrite && restirDirectRead && restirDirectWrite &&
                width == w && height == h) return true;
            // Native resources are consumed through the shared raster queue; no
            // cross-device ownership is involved, so only the previous native
            // submission must complete before replacing the image set.
            if (!wait(submitted, error)) return false;
            const auto properties = heap(D3D12_HEAP_TYPE_DEFAULT);
            const auto makeImage = [&](DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                D3D12_RESOURCE_STATES initialState, ComPtr<ID3D12Resource>& resource, const char* operation) {
                D3D12_RESOURCE_DESC description{};
                description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                description.Width = w; description.Height = h;
                description.DepthOrArraySize = description.MipLevels = 1;
                description.Format = format; description.SampleDesc.Count = 1;
                description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                description.Flags = flags;
                return !failed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description,
                    initialState, nullptr, IID_PPV_ARGS(&resource)), operation, error);
            };
            ComPtr<ID3D12Resource> candidateOutput, accumulationCandidate, normalCandidate, albedoCandidate, indirectCandidate, previousCandidate;
            if (!makeImage(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COMMON, candidateOutput, "Create native DXR image") ||
                !makeImage(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, accumulationCandidate, "Create native HDR path accumulation image") ||
                !makeImage(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, normalCandidate, "Create native realtime GI normal/depth guide") ||
                !makeImage(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, albedoCandidate, "Create native realtime GI material guide") ||
                !makeImage(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COMMON, indirectCandidate, "Create native HDR indirect lighting image") ||
                !makeImage(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, previousCandidate, "Create native primary previous-position image")) return false;
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            auto descriptor = descriptors->GetCPUDescriptorHandleForHeapStart();
            const auto descriptorStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (auto* resource : {candidateOutput.Get(), accumulationCandidate.Get(), normalCandidate.Get(),
                     indirectCandidate.Get(), albedoCandidate.Get()}) {
                view.Format = resource->GetDesc().Format;
                device->CreateUnorderedAccessView(resource, nullptr, &view, descriptor);
                descriptor.ptr += descriptorStride;
            }
            descriptor.ptr += descriptorStride * 2; // u5/u6 history write slots
            view.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            device->CreateUnorderedAccessView(previousCandidate.Get(), nullptr, &view, descriptor);
            outputTexture = std::move(candidateOutput);
            accumulationTexture = std::move(accumulationCandidate);
            normalGuide = std::move(normalCandidate); albedoGuide = std::move(albedoCandidate);
            indirectTexture = std::move(indirectCandidate);
            primaryPreviousPosition = std::move(previousCandidate);
            width = w; height = h;
            nativeOutputState = nativeIndirectState = D3D12_RESOURCE_STATE_COMMON;
            indirectReady = false;
            historyValid = false; accumulatedSamples = 0; sampleSequence = 0;
            if (!prepareDenoiseHistory(w, h, error)) return false;
            return true;
        }
        if (outputTexture && accumulationTexture && normalGuide && indirectTexture && albedoGuide &&
            primaryPreviousPosition && historyIndirectRead && historyIndirectWrite &&
            historyGeometryRead && historyGeometryWrite && restirReservoirRead && restirReservoirWrite && restirDirectRead && restirDirectWrite &&
            indirectView && width == w && height == h) return true;
        // Previous DX11 reads must finish before replacing a shared allocation
        // or its descriptor. Normal frame reuse remains GPU ordered.
        if (!wait(dx11Done, error)) return false;
        const auto properties = heap(D3D12_HEAP_TYPE_DEFAULT);
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        description.Width = w; description.Height = h;
        description.DepthOrArraySize = description.MipLevels = 1;
        description.Format = DXGI_FORMAT_R8G8B8A8_UNORM; description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        // DX11's shared-texture import contract requires a render-target-capable
        // 2D allocation even though this module writes it through a DX12 UAV.
        description.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        ComPtr<ID3D12Resource> candidate;
        if (failed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_SHARED, &description,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&candidate)), "Create shared DXR image", error)) return false;
        Handle sharedHandle;
        if (failed(device->CreateSharedHandle(candidate.Get(), nullptr, GENERIC_ALL, nullptr, &sharedHandle.value),
                   "Create DXR image shared handle", error)) return false;
        ComPtr<ID3D11Texture2D> candidate11;
        if (failed(device11->OpenSharedResource1(sharedHandle.value, IID_PPV_ARGS(&candidate11)), "Open DXR image in DX11", error)) {
            appendImportDiagnostics(device11.Get(), error); return false;
        }
        // All estimator/guide images stay in full-precision linear space. Only
        // the resolved indirect image crosses the DX12/DX11 ownership boundary.
        D3D12_RESOURCE_DESC hdrDescription = description;
        hdrDescription.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        hdrDescription.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> accumulationCandidate, normalCandidate, albedoCandidate, previousCandidate;
        const auto createPrivateImage = [&](ComPtr<ID3D12Resource>& resource, const char* operation) {
            return !failed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &hdrDescription,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&resource)), operation, error);
        };
        if (!createPrivateImage(accumulationCandidate, "Create HDR path accumulation image") ||
            !createPrivateImage(normalCandidate, "Create realtime GI normal/depth guide") ||
            !createPrivateImage(albedoCandidate, "Create realtime GI material guide") ||
            !createPrivateImage(previousCandidate, "Create primary previous-position guide")) return false;
        auto sharedHdrDescription = description;
        // DX11/DX12 interoperable HDR format. The estimator remains FP32;
        // only its resolved consumer image uses half precision.
        sharedHdrDescription.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        ComPtr<ID3D12Resource> indirectCandidate;
        if (failed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_SHARED, &sharedHdrDescription,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&indirectCandidate)),
                "Create shared HDR indirect lighting image", error)) return false;
        Handle indirectHandle;
        if (failed(device->CreateSharedHandle(indirectCandidate.Get(), nullptr, GENERIC_ALL, nullptr, &indirectHandle.value),
                "Share HDR indirect lighting image", error)) return false;
        ComPtr<ID3D11Texture2D> indirectCandidate11;
        if (failed(device11->OpenSharedResource1(indirectHandle.value, IID_PPV_ARGS(&indirectCandidate11)),
                "Open HDR indirect lighting image in DX11", error)) {
            appendImportDiagnostics(device11.Get(), error); return false;
        }
        ComPtr<ID3D11ShaderResourceView> indirectViewCandidate;
        if (failed(device11->CreateShaderResourceView(indirectCandidate11.Get(), nullptr, &indirectViewCandidate),
                "Create HDR indirect lighting SRV", error)) return false;
        // Every allocation and import exists before any live descriptor changes.
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = description.Format; view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        auto descriptor = descriptors->GetCPUDescriptorHandleForHeapStart();
        device->CreateUnorderedAccessView(candidate.Get(), nullptr, &view, descriptor);
        const auto descriptorStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        view.Format = hdrDescription.Format;
        for (auto* resource : {accumulationCandidate.Get(), normalCandidate.Get(), indirectCandidate.Get(), albedoCandidate.Get()}) {
            descriptor.ptr += descriptorStride;
            view.Format = resource->GetDesc().Format;
            device->CreateUnorderedAccessView(resource, nullptr, &view, descriptor);
        }
        descriptor.ptr += descriptorStride * 2; // u5/u6 history write slots
        view.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        device->CreateUnorderedAccessView(previousCandidate.Get(), nullptr, &view, descriptor);
        outputTexture = std::move(candidate); sharedOutput = std::move(candidate11); width = w; height = h;
        accumulationTexture = std::move(accumulationCandidate);
        normalGuide = std::move(normalCandidate); albedoGuide = std::move(albedoCandidate);
        primaryPreviousPosition = std::move(previousCandidate);
        indirectTexture = std::move(indirectCandidate); sharedIndirect = std::move(indirectCandidate11);
        indirectView = std::move(indirectViewCandidate); indirectReady = false;
        historyValid = false; accumulatedSamples = 0; sampleSequence = 0;
        if (!prepareDenoiseHistory(w, h, error)) return false;
        return true;
    }

    bool buildGeometry(const std::vector<XMFLOAT3>& positions, std::string& error) {
        const bool hasTriangles = !positions.empty();
        if (hasTriangles && !upload(positions.data(), positions.size() * sizeof(XMFLOAT3), vertexData, error)) return false;
        D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
        geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        // Non-opaque candidates preserve per-material Two-sided culling in the
        // query, including opposite face rules for receiver->light shadows.
        geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
        geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        geometry.Triangles.VertexCount = static_cast<UINT>(positions.size());
        geometry.Triangles.VertexBuffer.StartAddress = hasTriangles ? vertexData->GetGPUVirtualAddress() : 0;
        geometry.Triangles.VertexBuffer.StrideInBytes = sizeof(XMFLOAT3);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottom{};
        bottom.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        bottom.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY; bottom.NumDescs = 1;
        bottom.pGeometryDescs = &geometry; bottom.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bottomInfo{};
        if (hasTriangles) device->GetRaytracingAccelerationStructurePrebuildInfo(&bottom, &bottomInfo);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{};
        top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        top.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY; top.NumDescs = hasTriangles ? 1u : 0u;
        top.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO topInfo{};
        device->GetRaytracingAccelerationStructurePrebuildInfo(&top, &topInfo);
        if (!topInfo.ResultDataMaxSizeInBytes || (hasTriangles && !bottomInfo.ResultDataMaxSizeInBytes)) {
            error = "The DXR driver did not provide acceleration-structure allocation sizes."; return false;
        }
        ComPtr<ID3D12Resource> newBlas, newTlas, newScratch;
        if ((hasTriangles && !createBuffer(bottomInfo.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, newBlas, error)) ||
            !createBuffer(topInfo.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, newTlas, error) ||
            !createBuffer(std::max(bottomInfo.ScratchDataSizeInBytes, topInfo.ScratchDataSizeInBytes), D3D12_HEAP_TYPE_DEFAULT,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, newScratch, error)) return false;
        if (hasTriangles) {
            D3D12_RAYTRACING_INSTANCE_DESC instance{};
            instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
            instance.InstanceMask = 0xff; instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            instance.AccelerationStructure = newBlas->GetGPUVirtualAddress();
            if (!upload(&instance, sizeof(instance), instanceData, error)) return false;
            top.InstanceDescs = instanceData->GetGPUVirtualAddress();
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
            build.Inputs = bottom; build.DestAccelerationStructureData = newBlas->GetGPUVirtualAddress();
            build.ScratchAccelerationStructureData = newScratch->GetGPUVirtualAddress();
            list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
            uavBarrier(list.Get(), newBlas.Get()); uavBarrier(list.Get(), newScratch.Get());
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildTop{};
        buildTop.Inputs = top; buildTop.DestAccelerationStructureData = newTlas->GetGPUVirtualAddress();
        buildTop.ScratchAccelerationStructureData = newScratch->GetGPUVirtualAddress();
        list->BuildRaytracingAccelerationStructure(&buildTop, 0, nullptr); uavBarrier(list.Get(), newTlas.Get());
        blas = std::move(newBlas); tlas = std::move(newTlas); scratch = std::move(newScratch);
        return true;
    }
};

HardwareRayTracing::HardwareRayTracing() : impl_(std::make_unique<Impl>()) {}
HardwareRayTracing::~HardwareRayTracing() = default;

bool HardwareRayTracing::initialize(ID3D11Device* device11, ID3D11DeviceContext* context11, std::string& error) {
    error.clear();
    if (impl_->capable) return true;
    auto candidate = std::make_unique<Impl>();
    const auto fail = [&]() { impl_->message = error; return false; };
    if (!device11 || !context11) { error = "Hardware ray tracing requires an initialized DX11 device."; return fail(); }
    if (failed(device11->QueryInterface(IID_PPV_ARGS(&candidate->device11)), "Query DX11 shared-fence device", error) ||
        failed(context11->QueryInterface(IID_PPV_ARGS(&candidate->context11)), "Query DX11 shared-fence context", error)) return fail();
    ComPtr<ID3D11InfoQueue> validation11;
    if (SUCCEEDED(device11->QueryInterface(IID_PPV_ARGS(&validation11)))) {
        static std::once_flag validationOnce;
        std::call_once(validationOnce, [] {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
        });
    }
    ComPtr<IDXGIDevice> dxgiDevice; ComPtr<IDXGIAdapter> adapter;
    if (failed(device11->QueryInterface(IID_PPV_ARGS(&dxgiDevice)), "Query hardware RT adapter", error) ||
        failed(dxgiDevice->GetAdapter(&adapter), "Get hardware RT adapter", error) ||
        failed(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&candidate->device)), "Create same-adapter DX12 device", error)) return fail();
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
    if (failed(candidate->device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options)), "Query DXR tier", error)) return fail();
    if (options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) { error = "This adapter does not support DXR 1.1 hardware ray queries."; return fail(); }
    D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{D3D_SHADER_MODEL_6_5};
    if (failed(candidate->device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel)), "Query DXR Shader Model", error)) return fail();
    if (shaderModel.HighestShaderModel < D3D_SHADER_MODEL_6_5) { error = "Hardware ray tracing requires Shader Model 6.5."; return fail(); }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT format{DXGI_FORMAT_R8G8B8A8_UNORM};
    if (failed(candidate->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format)), "Query DXR output format", error)) return fail();
    if (!(format.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) { error = "The adapter cannot write the shared DXR image format."; return fail(); }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT accumulationFormat{DXGI_FORMAT_R32G32B32A32_FLOAT};
    if (failed(candidate->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &accumulationFormat,
               sizeof(accumulationFormat)), "Query HDR path accumulation format", error)) return fail();
    constexpr auto accumulationSupport = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    if ((accumulationFormat.Support2 & accumulationSupport) != accumulationSupport ||
        !(accumulationFormat.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D)) {
        error = "The adapter cannot read and write private FP32 HDR GI images."; return fail();
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT indirectFormat{DXGI_FORMAT_R16G16B16A16_FLOAT};
    if (failed(candidate->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &indirectFormat,
            sizeof(indirectFormat)), "Query shared HDR indirect lighting format", error)) return fail();
    if (!(indirectFormat.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ||
        !(indirectFormat.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
        error = "The adapter cannot write the shared FP16 HDR GI image."; return fail();
    }
    UINT hdrSupport11 = 0;
    if (failed(candidate->device11->CheckFormatSupport(DXGI_FORMAT_R16G16B16A16_FLOAT, &hdrSupport11),
            "Query DX11 HDR indirect lighting format", error)) return fail();
    constexpr UINT requiredHdr11 = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_LOAD |
        D3D11_FORMAT_SUPPORT_RENDER_TARGET;
    if ((hdrSupport11 & requiredHdr11) != requiredHdr11) {
        error = "The DX11 scene renderer cannot import and sample HDR indirect lighting."; return fail();
    }
    std::wstring executable(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) { error = "Cannot locate the DXR shader compiler beside the executable."; return fail(); }
    executable.resize(length);
    const auto compilerPath = std::filesystem::path(executable).parent_path() / "dxcompiler.dll";
    candidate->compilerLibrary.handle = LoadLibraryExW(compilerPath.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!candidate->compilerLibrary.handle) { error = "Hardware ray tracing requires dxcompiler.dll and dxil.dll beside RestArtEngine.exe."; return fail(); }
    const auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(candidate->compilerLibrary.handle, "DxcCreateInstance"));
    if (!create) { error = "The installed DXC library has no DxcCreateInstance entry point."; return fail(); }
    if (failed(create(CLSID_DxcUtils, IID_PPV_ARGS(&candidate->utils)), "Create DXC utilities", error) ||
        failed(create(CLSID_DxcCompiler, IID_PPV_ARGS(&candidate->compiler)), "Create DXC compiler", error)) return fail();
    D3D12_COMMAND_QUEUE_DESC queueDescription{}; queueDescription.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (failed(candidate->device->CreateCommandQueue(&queueDescription, IID_PPV_ARGS(&candidate->queue)), "Create DXR queue", error) ||
        failed(candidate->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&candidate->allocator)), "Create DXR command allocator", error) ||
        failed(candidate->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, candidate->allocator.Get(), nullptr,
            IID_PPV_ARGS(&candidate->list)), "Create DXR command list", error) ||
        failed(candidate->list->Close(), "Close initial DXR command list", error) ||
        failed(candidate->device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&candidate->fence)), "Create DXR shared fence", error)) return fail();
    Handle sharedFence;
    if (failed(candidate->device->CreateSharedHandle(candidate->fence.Get(), nullptr, GENERIC_ALL, nullptr, &sharedFence.value),
               "Share DXR fence", error) ||
        failed(candidate->device11->OpenSharedFence(sharedFence.value, IID_PPV_ARGS(&candidate->fence11)), "Open DXR fence in DX11", error)) return fail();
    candidate->event.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!candidate->event.value) { error = "Cannot create DXR completion event."; return fail(); }
    if (!candidate->createDescriptorHeap(error)) return fail();
    candidate->device.As(&candidate->infoQueue);
    candidate->capable = true;
    candidate->message = "D3D12 DXR 1.1 supported; hardware pipeline has not been compiled.";
    impl_ = std::move(candidate); return true;
}

bool HardwareRayTracing::initializeNative(ID3D12Device* device, ID3D12CommandQueue* queue, std::string& error) {
    error.clear();
    if (impl_->capable) return true;
    auto candidate = std::make_unique<Impl>();
    const auto fail = [&]() { impl_->message = error; return false; };
    if (!device || !queue) { error = "Native hardware ray tracing requires the raster D3D12 device and queue."; return fail(); }
    if (failed(device->QueryInterface(IID_PPV_ARGS(&candidate->device)), "Query DXR-native device", error)) return fail();
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
    if (failed(candidate->device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options)),
            "Query native DXR tier", error)) return fail();
    if (options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
        error = "This adapter does not support DXR 1.1 hardware ray queries."; return fail();
    }
    D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{D3D_SHADER_MODEL_6_5};
    if (failed(candidate->device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel)),
            "Query native DXR Shader Model", error)) return fail();
    if (shaderModel.HighestShaderModel < D3D_SHADER_MODEL_6_5) {
        error = "Hardware ray tracing requires Shader Model 6.5."; return fail();
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT outputFormat{DXGI_FORMAT_R8G8B8A8_UNORM};
    if (failed(candidate->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &outputFormat, sizeof(outputFormat)),
            "Query native DXR output format", error)) return fail();
    if (!(outputFormat.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
        error = "The adapter cannot write the native DXR image format."; return fail();
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT accumulationFormat{DXGI_FORMAT_R32G32B32A32_FLOAT};
    if (failed(candidate->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &accumulationFormat,
               sizeof(accumulationFormat)), "Query native HDR path accumulation format", error)) return fail();
    constexpr auto accumulationSupport = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    if ((accumulationFormat.Support2 & accumulationSupport) != accumulationSupport ||
        !(accumulationFormat.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D)) {
        error = "The adapter cannot read and write native FP32 HDR GI images."; return fail();
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT indirectFormat{DXGI_FORMAT_R16G16B16A16_FLOAT};
    if (failed(candidate->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &indirectFormat,
            sizeof(indirectFormat)), "Query native HDR indirect lighting format", error)) return fail();
    if (!(indirectFormat.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ||
        !(indirectFormat.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
        error = "The adapter cannot write the native FP16 HDR GI image."; return fail();
    }
    std::wstring executable(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) { error = "Cannot locate the DXR shader compiler beside the executable."; return fail(); }
    executable.resize(length);
    const auto compilerPath = std::filesystem::path(executable).parent_path() / "dxcompiler.dll";
    candidate->compilerLibrary.handle = LoadLibraryExW(compilerPath.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!candidate->compilerLibrary.handle) {
        error = "Hardware ray tracing requires dxcompiler.dll and dxil.dll beside RestArtEngine.exe."; return fail();
    }
    const auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(candidate->compilerLibrary.handle, "DxcCreateInstance"));
    if (!create) { error = "The installed DXC library has no DxcCreateInstance entry point."; return fail(); }
    if (failed(create(CLSID_DxcUtils, IID_PPV_ARGS(&candidate->utils)), "Create DXC utilities", error) ||
        failed(create(CLSID_DxcCompiler, IID_PPV_ARGS(&candidate->compiler)), "Create DXC compiler", error)) return fail();
    candidate->queue = queue;
    if (failed(candidate->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(&candidate->allocator)), "Create native DXR command allocator", error) ||
        failed(candidate->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, candidate->allocator.Get(),
            nullptr, IID_PPV_ARGS(&candidate->list)), "Create native DXR command list", error) ||
        failed(candidate->list->Close(), "Close initial native DXR command list", error) ||
        failed(candidate->device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(&candidate->fence)), "Create native DXR fence", error)) return fail();
    candidate->event.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!candidate->event.value) { error = "Cannot create native DXR completion event."; return fail(); }
    if (!candidate->createDescriptorHeap(error)) return fail();
    candidate->device.As(&candidate->infoQueue);
    candidate->native = true;
    candidate->capable = true;
    candidate->message = "Native D3D12 DXR 1.1 supported; hardware pipeline has not been compiled.";
    impl_ = std::move(candidate);
    return true;
}

bool HardwareRayTracing::supported() const { return impl_->capable; }

bool HardwareRayTracing::Impl::buildPipeline(const std::filesystem::path& shaderRoot,
        const std::filesystem::path& materialPath, const std::string& sceneSource,
        const std::string& materialSource, const std::string* customSource,
        ComPtr<ID3D12RootSignature>& rootCandidate, ComPtr<ID3D12PipelineState>& candidate, std::string& error) {
    error.clear(); auto& state = *this;
    if (!state.capable) { error = state.message; return false; }
    const auto sourcePath = std::filesystem::absolute(shaderRoot / "Private/HardwareRayTracing.hlsl").lexically_normal();
    std::string source;
    if (!readText(sourcePath, source, error)) return false;
    if (customSource) {
        source = "#define RAE_MATERIAL_GRAPH_LAYOUT 2\n#define RAE_DXR_GRAPH_TEXTURES " +
            std::to_string(maxRayGraphTextures) + "\n" + *customSource +
            "#line 1 \"Private/HardwareRayTracing.hlsl\"\n" + source;
    }
    ComPtr<Includes> includes;
    includes.Attach(new Includes(state.utils.Get(), shaderRoot, materialPath, sceneSource, materialSource));
    source = includes->rewrite(source, sourcePath.parent_path());
    const std::wstring sourceName = sourcePath.wstring();
    const auto projectInclude = std::filesystem::absolute(materialPath).parent_path().wstring();
    const auto pipelineInclude = sourcePath.parent_path().wstring();
    const auto shaderInclude = std::filesystem::absolute(shaderRoot).wstring();
    const auto engineMaterialInclude = std::filesystem::absolute(shaderRoot / "Materials").wstring();
    const wchar_t* arguments[] = {sourceName.c_str(), L"-E", L"CSMain", L"-T", L"cs_6_5", L"-HV", L"2021",
        L"-Ges", L"-WX", L"-O3", L"-Zpr", L"-I", projectInclude.c_str(), L"-I", pipelineInclude.c_str(),
        L"-I", shaderInclude.c_str(), L"-I", engineMaterialInclude.c_str()};
    const DxcBuffer buffer{source.data(), source.size(), DXC_CP_UTF8};
    ComPtr<IDxcResult> result;
    if (failed(state.compiler->Compile(&buffer, arguments, static_cast<UINT32>(std::size(arguments)), includes.Get(),
                                      IID_PPV_ARGS(&result)), "Compile hardware ray tracing shader", error)) return false;
    HRESULT status = E_FAIL;
    if (failed(result->GetStatus(&status), "Read DXR compiler status", error)) return false;
    if (FAILED(status)) {
        ComPtr<IDxcBlobUtf8> diagnostics;
        result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&diagnostics), nullptr);
        error = diagnostics && diagnostics->GetStringLength() ? std::string(diagnostics->GetStringPointer(), diagnostics->GetStringLength()) : "Hardware ray tracing shader compilation failed.";
        if (!includes->lastError.empty()) error += "\n" + includes->lastError;
        return false;
    }
    if (!validateShader(state.utils.Get(), result.Get(), customSource != nullptr, error)) return false;
    ComPtr<IDxcBlob> shader;
    if (failed(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&shader), nullptr), "Get DXR shader object", error)) return false;
    D3D12_ROOT_PARAMETER parameters[18]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; parameters[0].Descriptor.ShaderRegister = 0;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; parameters[1].Descriptor.ShaderRegister = 5;
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[2].Descriptor.ShaderRegister = 4;
    parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[3].Descriptor.ShaderRegister = 7;
    parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[4].Descriptor.ShaderRegister = 8;
    parameters[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; parameters[6].Descriptor.ShaderRegister = 7;
    parameters[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[7].Descriptor.ShaderRegister = 10;
    parameters[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[8].Descriptor.ShaderRegister = 11;
    parameters[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; parameters[9].Descriptor.ShaderRegister = 8;
    parameters[11].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; parameters[11].Descriptor.ShaderRegister = 9;
    D3D12_DESCRIPTOR_RANGE probeRange{}; probeRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    probeRange.NumDescriptors = 1; probeRange.BaseShaderRegister = 10;
    parameters[12].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[12].DescriptorTable.NumDescriptorRanges = 1;
    parameters[12].DescriptorTable.pDescriptorRanges = &probeRange;
    D3D12_DESCRIPTOR_RANGE probeDepthRange{}; probeDepthRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    probeDepthRange.NumDescriptors = 1; probeDepthRange.BaseShaderRegister = 11;
    parameters[13].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[13].DescriptorTable.NumDescriptorRanges = 1;
    parameters[13].DescriptorTable.pDescriptorRanges = &probeDepthRange;
    D3D12_DESCRIPTOR_RANGE probeHistoryRange{}; probeHistoryRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    probeHistoryRange.NumDescriptors = 2; probeHistoryRange.BaseShaderRegister = 16;
    parameters[14].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[14].DescriptorTable.NumDescriptorRanges = 1;
    parameters[14].DescriptorTable.pDescriptorRanges = &probeHistoryRange;
    D3D12_DESCRIPTOR_RANGE range{}; range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    range.NumDescriptors = 10; range.BaseShaderRegister = 0;
    parameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[5].DescriptorTable.NumDescriptorRanges = 1; parameters[5].DescriptorTable.pDescriptorRanges = &range;
    D3D12_DESCRIPTOR_RANGE srvs{}; srvs.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvs.NumDescriptors = 4; srvs.BaseShaderRegister = 12;
    parameters[10].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[10].DescriptorTable.NumDescriptorRanges = 1;
    parameters[10].DescriptorTable.pDescriptorRanges = &srvs;
    D3D12_ROOT_SIGNATURE_DESC rootDescription{};
    rootDescription.NumParameters = 15;
    rootDescription.pParameters = parameters;
    D3D12_DESCRIPTOR_RANGE graphTextures{};
    D3D12_STATIC_SAMPLER_DESC graphSampler{};
    if (customSource) {
        parameters[15].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        parameters[15].Descriptor.ShaderRegister = 18;
        parameters[16].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        parameters[16].Descriptor.ShaderRegister = 19;
        graphTextures.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        graphTextures.NumDescriptors = maxRayGraphTextures;
        graphTextures.BaseShaderRegister = 24;
        parameters[17].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[17].DescriptorTable = {1, &graphTextures};
        rootDescription.NumParameters = static_cast<UINT>(std::size(parameters));
        graphSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        graphSampler.AddressU = graphSampler.AddressV = graphSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        graphSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        graphSampler.MaxAnisotropy = 1;
        graphSampler.MaxLOD = D3D12_FLOAT32_MAX;
        graphSampler.ShaderRegister = 2;
        rootDescription.NumStaticSamplers = 1;
        rootDescription.pStaticSamplers = &graphSampler;
    }
    ComPtr<ID3DBlob> rootBlob, rootErrors;
    if (failed(D3D12SerializeRootSignature(&rootDescription, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &rootErrors), "Serialize DXR root signature", error)) {
        if (rootErrors) error += std::string(static_cast<const char*>(rootErrors->GetBufferPointer()), rootErrors->GetBufferSize());
        return false;
    }
    if (failed(state.device->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                IID_PPV_ARGS(&rootCandidate)), "Create DXR root signature", error)) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDescription{};
    pipelineDescription.pRootSignature = rootCandidate.Get();
    pipelineDescription.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
    return !failed(state.device->CreateComputePipelineState(&pipelineDescription, IID_PPV_ARGS(&candidate)),
                   "Create hardware ray tracing pipeline", error);
}

bool HardwareRayTracing::prepareGraphPipeline(const std::filesystem::path& shaderRoot,
        const std::filesystem::path& materialPath, const std::string& sceneSource,
        const std::string& materialSource, const std::string& customSource, std::string& error) {
    auto& state = *impl_;
    error.clear();
    if (state.graphPipeline && state.graphCustomSource == customSource) return true;
    if (!state.graphError.empty() && state.rejectedGraphSource == customSource) {
        error = state.graphError;
        return false;
    }
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> candidate;
    if (!state.buildPipeline(shaderRoot, materialPath, sceneSource, materialSource,
            &customSource, root, candidate, error)) {
        state.rejectedGraphSource = customSource;
        state.graphError = error;
        rae::diagnostics::runtimeDiagnostics().log(rae::diagnostics::MessageSeverity::Warning, "DXR Material", error);
        return false;
    }
    if (!state.wait(state.submitted, error)) return false;
    state.graphCustomSource = customSource;
    state.graphPipeline = std::move(candidate);
    state.graphRootSignature = std::move(root);
    state.graphError.clear();
    state.rejectedGraphSource.clear();
    return true;
}

bool HardwareRayTracing::preparePipeline(const std::filesystem::path& shaderRoot,
                                        const std::filesystem::path& materialPath,
                                        const std::string& sceneSource,
                                        const std::string& materialSource, std::string& error) {
    auto& state = *impl_;
    ComPtr<ID3D12RootSignature> rootCandidate, graphRoot;
    ComPtr<ID3D12PipelineState> candidate, graph;
    if (!state.buildPipeline(shaderRoot, materialPath, sceneSource, materialSource,
            nullptr, rootCandidate, candidate, error)) return false;
    if (state.graphPipeline && !state.buildPipeline(shaderRoot, materialPath, sceneSource, materialSource,
            &state.graphCustomSource, graphRoot, graph, error)) return false;
    if (!state.wait(state.submitted, error)) return false;
    state.pipeline = std::move(candidate); state.rootSignature = std::move(rootCandidate);
    state.graphPipeline = std::move(graph); state.graphRootSignature = std::move(graphRoot);
    state.graphError.clear();
    state.rejectedGraphSource.clear();
    ++state.pipelineRevision;
    state.probeHistoryValid = false;
    state.historyValid = false; state.accumulatedSamples = 0; state.sampleSequence = 0;
    state.denoiseHistoryValid = false; state.restirHistoryValid = false;
    state.restirDirectHistoryValid = false; state.previousViewProjection.fill(0.0f);
    state.indirectReady = false;
    state.giStatus.accumulatedSamples = 0;
    state.giStatus.effective = GlobalIlluminationMethod::Disabled;
    state.giStatus.reason = "Shader pipeline updated; accumulation restarts on the next lit frame.";
    state.message = "D3D12 DXR 1.1 hardware ray tracing ready.";
    return true;
}

std::shared_ptr<GraphTexture> HardwareRayTracing::createGraphTexture(std::uint32_t width, std::uint32_t height,
        std::span<const std::byte> pixels, bool srgb, std::string& error) {
    auto& state = *impl_;
    error.clear();
    if (!width || !height || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || static_cast<UINT64>(width) * height * 4 != pixels.size()) {
        error = "Invalid DXR material RGBA8 image.";
        return {};
    }
    auto texture = std::make_shared<GraphTexture>();
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    const auto properties = heap(D3D12_HEAP_TYPE_DEFAULT);
    if (failed(state.device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture->image)),
            "Create DXR material texture", error)) return {};
    UINT64 size = 0;
    state.device->GetCopyableFootprints(&desc, 0, 1, 0, &texture->footprint, nullptr, nullptr, &size);
    if (!state.createBuffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
            D3D12_RESOURCE_FLAG_NONE, texture->staging, error)) return {};
    void* mapped = nullptr;
    const D3D12_RANGE noReads{0, 0};
    if (failed(texture->staging->Map(0, &noReads, &mapped), "Map DXR material texture upload", error)) return {};
    const auto bytes = static_cast<SIZE_T>(width) * 4;
    for (SIZE_T row = 0; row < height; ++row)
        std::memcpy(static_cast<std::byte*>(mapped) + texture->footprint.Offset + row * texture->footprint.Footprint.RowPitch,
            pixels.data() + row * bytes, bytes);
    texture->staging->Unmap(0, nullptr);
    return texture;
}

bool HardwareRayTracing::releaseIdleGraphResources() {
    auto& state = *impl_;
    if (!state.capable || !state.fence || state.fence->GetCompletedValue() < state.submitted) return false;
    std::string ignored;
    if (!state.updateGraphTable({}, ignored)) return false;
    state.graphPrograms.Reset();
    state.graphInstances.Reset();
    return true;
}

bool HardwareRayTracing::render(const Frame& frame, const scene::World& world,
                               const assets::AssetLibrary& assets, const assets::MaterialAsset* materialOverride,
                               const MaterialTable& materials, std::string& error) {
    error.clear(); auto& state = *impl_;
    const auto targetSamples = std::clamp(frame.globalIllumination.targetSamples, 1u, kGiMaxTargetSamples);
    state.giStatus.requested = frame.globalIllumination.method;
    state.giStatus.requestedMode = frame.globalIllumination.mode;
    state.giStatus.requestedDenoiser = frame.globalIllumination.denoiser;
    state.giStatus.requestedMotionVectors = frame.globalIllumination.motionVectors;
    state.giStatus.effectiveMode = frame.globalIllumination.mode;
    state.giStatus.targetSamples = targetSamples;
    state.indirectReady = false;
    state.lastTiming = {};
    const auto fail = [&] {
        // A submitted batch may have partially written history even if its
        // synchronization fails. The next safe render must start from scratch.
        state.historyValid = false; state.accumulatedSamples = 0; state.sampleSequence = 0;
        state.denoiseHistoryValid = false;
        state.restirHistoryValid = false;
        state.restirDirectHistoryValid = false;
        state.probeHistoryValid = false;
        // Uploads/acceleration structures may already have changed before a
        // later failure. Rebuild their identities on a safe retry as well.
        state.positionHash = state.triangleHash = state.normalHash = state.uvVertexHash = state.uvTriangleHash = 0;
        state.geometryReady = false;
        state.sceneInputsValid = false;
        state.giStatus.accumulatedSamples = 0;
        state.giStatus.effective = GlobalIlluminationMethod::Disabled;
        state.message = "Hardware ray tracing failed: " + error;
        state.giStatus.reason = state.message;
        return false;
    };
    if (!state.capable || !state.pipeline) { error = state.message; return fail(); }
    const bool graphVariant = !materials.programs.empty();
    if (graphVariant && (!state.graphPipeline || state.graphCustomSource != materials.customSource ||
            materials.textures.size() > maxRayGraphTextures)) {
        error = "The DXR pipeline does not match the scene material graph table.";
        return fail();
    }
    if (frame.globalIllumination.method != GlobalIlluminationMethod::Disabled &&
        frame.globalIllumination.method != GlobalIlluminationMethod::PathTracing &&
        frame.globalIllumination.method != GlobalIlluminationMethod::ProbeGrid &&
        !(frame.reflectionOnly && (isScreenTraceGi(frame.globalIllumination.method) ||
            frame.globalIllumination.method == GlobalIlluminationMethod::SoftwareWorld))) {
        error = "The requested global illumination method is unavailable in this backend."; return fail();
    }
    if (frame.globalIllumination.mode != GlobalIlluminationMode::Progressive &&
        frame.globalIllumination.mode != GlobalIlluminationMode::Realtime) {
        error = "The requested global illumination execution mode is unavailable."; return fail();
    }
    if (!frame.width || !frame.height || frame.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || frame.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
        error = "Invalid hardware ray tracing output dimensions."; return fail();
    }
    if (frame.probeUpdate && !std::all_of(frame.probeGrid.begin(), frame.probeGrid.begin() + 3,
            [](float dimension) {
                return std::isfinite(dimension) && dimension >= 1.0f &&
                    dimension <= kGiMaxProbeGridAxis && std::floor(dimension) == dimension;
            })) {
        error = "Invalid DDGI probe grid dimensions."; return fail();
    }
    const bool imageDispatch = !frame.probeUpdate || frame.reflectionOnly;
    bool recording = false;
    try {
        if (!state.wait(state.submitted, error)) return fail();
        if (!state.updateGraphTable(materials, error)) return fail();
        state.readCompletedGpuTiming();
        UINT64 dx11Done = 0;
        if (state.native) {
            // Same device/queue as raster: the previous DXR submission already
            // completed; the raster list will be submitted after this one.
            if (imageDispatch && !state.prepareOutput(frame.width, frame.height, 0, error)) return fail();
        } else {
            // Release the prior DX11 copy/read before the DX12 queue writes again.
            dx11Done = ++state.nextFence;
            if (failed(state.context11->Signal(state.fence11.Get(), dx11Done), "Signal DX11-to-DXR fence", error)) return fail();
            state.context11->Flush();
            if (failed(state.queue->Wait(state.fence.Get(), dx11Done), "Wait for DX11 DXR image consumer", error))
                return fail();
            if (imageDispatch && !state.prepareOutput(frame.width, frame.height, dx11Done, error))
                return fail();
        }
        std::vector<RayTriangle> triangles;
        std::vector<XMFLOAT3> positions, normals;
        meshAttributes::RayUvData uvData;
        std::vector<RayGraphInstance> instances;
        auto nextSceneInputs = sceneInputs(world, assets, materialOverride, materials);
        const bool sceneChanged = !state.sceneInputsValid || !state.geometryReady || (graphVariant && !state.graphInstances) ||
            !state.triangleData || !state.normalData || !state.uvVertexData || !state.uvTriangleData || nextSceneInputs != state.cachedSceneInputs;
        auto positionHash = state.positionHash, triangleHash = state.triangleHash, normalHash = state.normalHash;
        auto uvVertexHash = state.uvVertexHash, uvTriangleHash = state.uvTriangleHash;
        auto triangleCount = state.triangleCount;
        if (sceneChanged) {
            rae::diagnostics::TraceScope gatherTrace("DXR scene rebuild", "Renderer CPU");
            if (!gather(world, assets, materialOverride,
                    state.sceneInputsValid ? &state.cachedSceneInputs : nullptr,
                    materials, instances, triangles, positions, normals, uvData, error)) return fail();
            if (graphVariant && !state.upload(instances.data(), instances.size() * sizeof(RayGraphInstance),
                    state.graphInstances, error)) return fail();
            positionHash = hashBytes(positions.data(), positions.size() * sizeof(XMFLOAT3));
            triangleHash = hashBytes(triangles.data(), triangles.size() * sizeof(RayTriangle));
            normalHash = hashBytes(normals.data(), normals.size() * sizeof(XMFLOAT3));
            uvVertexHash = hashBytes(uvData.vertices.data(), uvData.vertices.size() * sizeof(meshAttributes::PackedUv));
            uvTriangleHash = hashBytes(uvData.triangles.data(), uvData.triangles.size() * sizeof(meshAttributes::UvTriangle));
            triangleCount = static_cast<std::uint32_t>(triangles.size());
        }
        const bool pathRequested = !frame.probeUpdate && !frame.reflectionOnly &&
            frame.globalIllumination.method == GlobalIlluminationMethod::PathTracing;
        const bool pathLit = pathRequested && frame.sceneConstants[34] == 0.0f;
        const bool realtime = frame.globalIllumination.mode == GlobalIlluminationMode::Realtime;
        const bool realtimeLit = pathLit && realtime;
        // Realtime exports indirect transport only and normally keeps physical
        // visibility for secondary illumination. The global Disabled selection
        // is an explicit override for all light shadowing, including transport.
        const bool transportShadows = frame.sceneConstants[35] < 1.5f && (pathRequested && realtime ? true : frame.shadows);
        const bool imageShadows = frame.reflectionOnly ? frame.sceneConstants[35] < 1.5f : transportShadows;
        const std::uint32_t contributions = (frame.globalIllumination.indirectDiffuse ? 1u : 0u) |
            (frame.globalIllumination.indirectSpecular ? 2u : 0u);
        // Runtime callers may bypass project validation. Keep invalid floats out
        // of both shader arithmetic and the equality-based HDR history key.
        const float requestedDiffuseIntensity = frame.globalIllumination.indirectDiffuseIntensity;
        const float indirectDiffuseIntensity = !frame.globalIllumination.indirectDiffuse ? 0.0f :
            std::isfinite(requestedDiffuseIntensity)
                ? std::clamp(requestedDiffuseIntensity, 0.0f, kGiMaxIndirectDiffuseIntensity) : 1.0f;
        const auto maxBounces = std::clamp(frame.globalIllumination.maxBounces, 1u, kGiMaxBounces);
        HistoryKey nextHistory{};
        nextHistory.sceneConstants = frame.sceneConstants;
        nextHistory.sceneConstants[30] = 0.0f; // exposure belongs to display resolve
        nextHistory.sceneConstants[31] = 0.0f; // legacy preview reflections do not select GI lobes
        nextHistory.sceneConstants[34] = 0.0f; // debug views pause without poisoning HDR history
        nextHistory.sceneConstants[35] = 0.0f; // GI uses its own hardware shadow visibility
        nextHistory.inverseViewProjection = frame.inverseViewProjection;
        nextHistory.thinLens = frame.thinLens;
        nextHistory.lighting = frame.lighting;
        nextHistory.areaLight = frame.areaLight;
        nextHistory.positions = positionHash; nextHistory.triangles = triangleHash; nextHistory.normals = normalHash;
        nextHistory.uvVertices = uvVertexHash; nextHistory.uvTriangles = uvTriangleHash;
        nextHistory.pipelineRevision = state.pipelineRevision; nextHistory.epoch = frame.historyEpoch;
        nextHistory.materialRevision = materials.revision;
        nextHistory.viewId = frame.viewId;
        nextHistory.width = frame.width; nextHistory.height = frame.height; nextHistory.maxBounces = maxBounces;
        nextHistory.method = static_cast<std::uint32_t>(frame.globalIllumination.method);
        nextHistory.mode = static_cast<std::uint32_t>(frame.globalIllumination.mode);
        nextHistory.contributions = contributions; nextHistory.shadows = transportShadows;
        nextHistory.indirectDiffuseIntensity = indirectDiffuseIntensity;
        const std::uint32_t requestedBatch = std::min(
            std::clamp(frame.globalIllumination.samplesPerFrame, 1u, kGiMaxSamplesPerFrame), targetSamples);
        const bool restart = pathLit && (!state.historyValid || !(nextHistory == state.historyKey) ||
            (!realtime && targetSamples < state.accumulatedSamples) ||
            (realtime && state.sampleSequence > std::numeric_limits<std::uint32_t>::max() - requestedBatch));
        // Progressive counts all samples. Realtime keeps a bounded history
        // weight but advances a separate sequence so convergence never freezes.
        const std::uint32_t sampleOffset = restart ? 0u : std::min(state.accumulatedSamples, targetSamples);
        const std::uint32_t sequenceOffset = restart ? 0u : realtime ? state.sampleSequence : sampleOffset;
        const std::uint32_t batch = !pathLit ? 0u : realtime ? requestedBatch :
            std::min(requestedBatch, targetSamples - sampleOffset);
        // Null/empty scenes still bind valid upload buffers; the shader guards
        // traversal using outputInfo.z and renders the normal background.
        if ((!state.triangleData || triangleHash != state.triangleHash) &&
            !state.upload(triangles.data(), triangles.size() * sizeof(RayTriangle), state.triangleData, error)) return fail();
        if ((!state.normalData || normalHash != state.normalHash) &&
            !state.upload(normals.data(), normals.size() * sizeof(XMFLOAT3), state.normalData, error)) return fail();
        if ((!state.uvVertexData || uvVertexHash != state.uvVertexHash) &&
            !state.upload(uvData.vertices.data(), uvData.vertices.size() * sizeof(meshAttributes::PackedUv), state.uvVertexData, error)) return fail();
        if ((!state.uvTriangleData || uvTriangleHash != state.uvTriangleHash) &&
            !state.upload(uvData.triangles.data(), uvData.triangles.size() * sizeof(meshAttributes::UvTriangle), state.uvTriangleData, error)) return fail();
        // Realtime reconstruction mode: 0 off, 1 spatial, 2 temporal+spatial.
        const std::uint32_t denoiseMode = frame.globalIllumination.denoiser == GlobalIlluminationDenoiser::Off ? 0u
            : frame.globalIllumination.denoiser == GlobalIlluminationDenoiser::Spatial ? 1u : 2u;
        const bool temporalDenoise = realtimeLit && denoiseMode == 2;
        const bool restirIndirectCopy = realtimeLit &&
            frame.globalIllumination.sampling == GlobalIlluminationSampling::Restir &&
            frame.globalIllumination.restirIndirect;
        const bool restirDirectCopy = realtimeLit &&
            frame.globalIllumination.sampling == GlobalIlluminationSampling::Restir &&
            frame.globalIllumination.restirDirect;
        // Camera pose is deliberately excluded from the temporal-history key so
        // reprojection can reuse history across camera motion; geometry,
        // lighting, materials and projection changes still reset it.
        auto nextDenoiseKey = nextHistory;
        // Moving actors change world-space triangle hashes but must keep the
        // temporal history. Ignore the nine transform values only, never the
        // colour, roughness or metallic. Compare members, not struct padding.
        auto denoiseTopology = state.denoiseTopology;
        if (!state.sceneInputsValid || (sceneChanged && !std::equal(nextSceneInputs.begin(), nextSceneInputs.end(),
                state.cachedSceneInputs.begin(), state.cachedSceneInputs.end(), [](SceneInput current, const SceneInput& old) {
                    std::copy_n(old.values.begin(), 9, current.values.begin());
                    return current == old;
                }))) ++denoiseTopology;
        nextDenoiseKey.positions = 0; nextDenoiseKey.normals = 0;
        nextDenoiseKey.triangles = denoiseTopology;
        std::fill(nextDenoiseKey.sceneConstants.begin(), nextDenoiseKey.sceneConstants.begin() + 16, 0.0f);
        std::fill(nextDenoiseKey.sceneConstants.begin() + 16, nextDenoiseKey.sceneConstants.begin() + 20, 0.0f);
        std::fill(nextDenoiseKey.sceneConstants.begin() + 36, nextDenoiseKey.sceneConstants.begin() + 40, 0.0f);
        nextDenoiseKey.inverseViewProjection.fill(0.0f);
        nextDenoiseKey.thinLens.fill(0.0f);
        nextDenoiseKey.viewId = 0;
        const bool denoiseRestart = !temporalDenoise || !state.denoiseHistoryValid ||
            !(nextDenoiseKey == state.denoiseKey);
        std::array<float, 16> currentViewProjection{};
        std::copy_n(frame.sceneConstants.begin(), 16, currentViewProjection.begin());
        const DenoiseConstants denoise{state.previousViewProjection,
            {static_cast<float>(denoiseMode), 0.1f, denoiseRestart ? 1.0f : 0.0f,
                static_cast<float>(std::clamp(frame.globalIllumination.denoiseIterations, 1u, kGiMaxDenoiseIterations))}};
        // Root CBVs are 256-byte aligned. Each recorded dispatch binds its
        // own immutable constants until the allocator's fence completes.
        constexpr std::size_t denoiseOffset = 768;
        constexpr std::size_t lightingOffset = 1024;
        constexpr std::size_t lightingBytes = (sizeof(LightingConstants) + 255) & ~std::size_t(255);
        constexpr std::size_t probeOffset = (lightingOffset + lightingBytes + 255) & ~std::size_t(255);
        constexpr std::size_t inactiveProbeOffset = probeOffset + 256;
        // The second b5 slot serves either realtime resolve or probe update.
        constexpr std::size_t secondDispatchOffset = 512;
        std::array<unsigned char, inactiveProbeOffset + 256> constants{};
        std::memcpy(constants.data(), frame.sceneConstants.data(), sizeof(frame.sceneConstants));
        std::memcpy(constants.data() + denoiseOffset, &denoise, sizeof(denoise));
        std::memcpy(constants.data() + lightingOffset, &frame.lighting, sizeof(frame.lighting));
        std::array<float, 20> probeConstants{};
        std::copy_n(frame.probeGrid.begin(), 4, probeConstants.begin());
        std::copy_n(frame.probeOrigin.begin(), 4, probeConstants.begin() + 4);
        std::copy_n(frame.probeCellSize.begin(), 4, probeConstants.begin() + 16);
        const auto probeRays = std::clamp(frame.probeRayCount, 1u, kGiMaxProbeRays);
        const auto probeOrder = std::clamp(frame.globalIllumination.probeShOrder, 1u, 2u);
        const ProbeHistoryKey nextProbeKey{{frame.probeGrid[0], frame.probeGrid[1], frame.probeGrid[2]},
            frame.probeOrigin, frame.probeCellSize, frame.lighting,
            frame.areaLight, {positionHash, triangleHash, normalHash, uvVertexHash, uvTriangleHash},
            frame.historyEpoch, frame.viewId, probeRays, probeOrder, transportShadows, materials.revision};
        const bool probeHistoryValid = state.probeHistoryValid &&
            nextProbeKey == state.probeKey;
        const auto probeFrame = probeHistoryValid ? state.probeFrame : 0u;
        probeConstants[8] = static_cast<float>(probeRays);
        probeConstants[9] = probeHistoryValid ? 1.0f : 0.0f;
        probeConstants[11] = 1.0f;
        probeConstants[12] = static_cast<float>(probeOrder);
        probeConstants[15] = static_cast<float>(probeFrame);
        std::memcpy(constants.data() + probeOffset, probeConstants.data(), sizeof(probeConstants));
        std::uint32_t restirPacked = 0;
        if (frame.globalIllumination.sampling == GlobalIlluminationSampling::Restir) {
            restirPacked = std::clamp(frame.globalIllumination.restirCandidates, 1u, kGiMaxRestirCandidates);
            if (frame.globalIllumination.restirDirect) restirPacked += 100u;
            if (frame.globalIllumination.restirIndirect) restirPacked += 1000u;
            if (state.restirHistoryValid) restirPacked += 10000u;
            if (state.restirDirectHistoryValid) restirPacked += 100000u;
            if (frame.globalIllumination.restirSpatialReuse) restirPacked += 1000000u;
        }
        const HardwareConstants hardware{frame.inverseViewProjection,
            {frame.width, frame.height, triangleCount, imageShadows ? 1u : 0u},
            {frame.reflectionOnly ? 2.0f : (frame.reflections ? 1.0f : 0.0f), static_cast<float>(targetSamples), indirectDiffuseIntensity,
                static_cast<float>(restirPacked)},
            {sampleOffset, batch, maxBounces, pathRequested ? 1u : 0u},
            {static_cast<std::uint32_t>(frame.globalIllumination.mode), contributions, 0u, sequenceOffset}, frame.areaLight, frame.thinLens};
        std::memcpy(constants.data() + 256, &hardware, sizeof(hardware));
        auto secondDispatch = hardware;
        if (frame.probeUpdate) secondDispatch.outputInfo[3] = transportShadows ? 1u : 0u;
        else secondDispatch.giOptions[2] = 1;
        std::memcpy(constants.data() + secondDispatchOffset, &secondDispatch, sizeof(secondDispatch));
        if (!state.upload(constants.data(), constants.size(), state.constants, error)) return fail();
        if (frame.probeUpdate && !state.probeAtlasReady) {
            if (!state.wait(dx11Done, error)) return fail();
            D3D12_RESOURCE_DESC probeDescription{};
            probeDescription.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            probeDescription.Width = kProbeAtlasColumns;
            probeDescription.Height = kGiMaxProbeGridAxis;
            probeDescription.DepthOrArraySize = probeDescription.MipLevels = 1;
            probeDescription.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            probeDescription.SampleDesc.Count = 1;
            probeDescription.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            probeDescription.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (!state.native) probeDescription.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            const auto heapProperties = heap(D3D12_HEAP_TYPE_DEFAULT);
            const auto heapFlags = state.native ? D3D12_HEAP_FLAG_NONE : D3D12_HEAP_FLAG_SHARED;
            const auto createProbeImage = [&](ComPtr<ID3D12Resource>& texture,
                ComPtr<ID3D11Texture2D>& shared, const char* operation) {
                ComPtr<ID3D12Resource> candidate;
                if (failed(state.device->CreateCommittedResource(&heapProperties, heapFlags, &probeDescription,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&candidate)), operation, error)) return false;
                if (!state.native) {
                    Handle probeHandle;
                    if (failed(state.device->CreateSharedHandle(candidate.Get(), nullptr, GENERIC_ALL, nullptr,
                            &probeHandle.value), operation, error)) return false;
                    ComPtr<ID3D11Texture2D> probe11;
                    if (failed(state.device11->OpenSharedResource1(probeHandle.value, IID_PPV_ARGS(&probe11)),
                            operation, error)) return false;
                    shared = probe11;
                }
                texture = candidate;
                return true;
            };
            if (!createProbeImage(state.probeAtlasTexture, state.sharedProbeAtlas, "Create DDGI probe irradiance atlas") ||
                !createProbeImage(state.probeDepthTexture, state.sharedProbeDepth, "Create DDGI probe depth atlas")) return fail();
            const auto createHistory = [&](UINT width, ComPtr<ID3D12Resource>& history,
                                           const char* operation) {
                D3D12_RESOURCE_DESC description = probeDescription;
                description.Flags = D3D12_RESOURCE_FLAG_NONE;
                description.Width = width;
                return !failed(state.device->CreateCommittedResource(&heapProperties,
                    D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    nullptr, IID_PPV_ARGS(&history)), operation, error);
            };
            if (!createHistory(kProbeAtlasColumns, state.probeAtlasHistory, "Create DDGI SH history") ||
                !createHistory(kGiMaxProbeGridAxis * kGiMaxProbeGridAxis * kProbeDepthDirections,
                    state.probeDepthHistory, "Create DDGI directional depth history")) return fail();
            state.nativeProbeAtlasState = D3D12_RESOURCE_STATE_COMMON;
            state.probeAtlasReady = true;
            state.probeHistoryValid = false;
            D3D12_UNORDERED_ACCESS_VIEW_DESC probeView{};
            probeView.Format = probeDescription.Format;
            probeView.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            const auto increment = state.device->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            auto descriptor = state.descriptors->GetCPUDescriptorHandleForHeapStart();
            descriptor.ptr += static_cast<SIZE_T>(14) * increment;
            state.device->CreateUnorderedAccessView(state.probeAtlasTexture.Get(), nullptr, &probeView, descriptor);
            descriptor.ptr += increment;
            state.device->CreateUnorderedAccessView(state.probeDepthTexture.Get(), nullptr, &probeView, descriptor);
            descriptor.ptr += increment;
            state.device->CreateShaderResourceView(state.probeAtlasHistory.Get(), nullptr, descriptor);
            descriptor.ptr += increment;
            state.device->CreateShaderResourceView(state.probeDepthHistory.Get(), nullptr, descriptor);
        }
        if (failed(state.allocator->Reset(), "Reset DXR allocator", error) ||
            failed(state.list->Reset(state.allocator.Get(), graphVariant ? state.graphPipeline.Get() : state.pipeline.Get()),
                "Reset DXR command list", error)) return fail();
        recording = true;
        if (graphVariant) state.recordGraphUploads();
        const bool rebuild = !state.geometryReady || positionHash != state.positionHash || triangleCount != state.triangleCount;
        if (rebuild && !state.buildGeometry(positions, error)) {
            state.list->Close(); recording = false; state.geometryReady = false; return fail();
        }
        D3D12_RESOURCE_BARRIER transitions[2]{};
        const auto makeTransition = [](D3D12_RESOURCE_BARRIER& barrier, ID3D12Resource* resource,
            D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = resource;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = before;
            barrier.Transition.StateAfter = after;
        };
        // Native resources return to the states consumed by the raster pipeline:
        // the hardware image is copied to scene colour, the indirect image is
        // sampled by deferred/forward lighting.
        if (imageDispatch) {
            makeTransition(transitions[0], state.outputTexture.Get(),
                state.native ? state.nativeOutputState : D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            makeTransition(transitions[1], state.indirectTexture.Get(),
                state.native ? state.nativeIndirectState : D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            state.list->ResourceBarrier(static_cast<UINT>(std::size(transitions)), transitions);
        }
        ID3D12DescriptorHeap* heaps[] = {state.descriptors.Get()}; state.list->SetDescriptorHeaps(1, heaps);
        state.list->SetComputeRootSignature(graphVariant ? state.graphRootSignature.Get() : state.rootSignature.Get());
        state.list->SetComputeRootConstantBufferView(0, state.constants->GetGPUVirtualAddress());
        state.list->SetComputeRootConstantBufferView(1, state.constants->GetGPUVirtualAddress() + 256);
        state.list->SetComputeRootShaderResourceView(2, state.triangleData->GetGPUVirtualAddress());
        state.list->SetComputeRootShaderResourceView(3, state.tlas->GetGPUVirtualAddress());
        state.list->SetComputeRootShaderResourceView(4, state.normalData->GetGPUVirtualAddress());
        state.list->SetComputeRootConstantBufferView(6, state.constants->GetGPUVirtualAddress() + lightingOffset);
        state.list->SetComputeRootShaderResourceView(7, state.uvVertexData->GetGPUVirtualAddress());
        state.list->SetComputeRootShaderResourceView(8, state.uvTriangleData->GetGPUVirtualAddress());
        state.list->SetComputeRootConstantBufferView(9, state.constants->GetGPUVirtualAddress() + denoiseOffset);
        const auto descriptorStride = state.device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto bindTable = [&](UINT rootIndex, UINT slot) {
            auto table = state.descriptors->GetGPUDescriptorHandleForHeapStart();
            table.ptr += static_cast<UINT64>(descriptorStride) * slot;
            state.list->SetComputeRootDescriptorTable(rootIndex, table);
        };
        if (graphVariant) {
            state.list->SetComputeRootShaderResourceView(15, state.graphPrograms->GetGPUVirtualAddress());
            state.list->SetComputeRootShaderResourceView(16, state.graphInstances->GetGPUVirtualAddress());
            bindTable(17, kGraphDescriptors);
        }
        const auto bindDispatchResources = [&](bool updateProbes) {
            const UINT imageDescriptors = updateProbes ? kDxrDescriptorCount : 0;
            const UINT probeDescriptors = updateProbes ? 0 : kDxrDescriptorCount;
            bindTable(5, imageDescriptors);
            bindTable(10, imageDescriptors + 10);
            state.list->SetComputeRootConstantBufferView(11, state.constants->GetGPUVirtualAddress() +
                (updateProbes ? probeOffset : inactiveProbeOffset));
            bindTable(12, probeDescriptors + 14);
            bindTable(13, probeDescriptors + 15);
            bindTable(14, probeDescriptors + 16);
        };
        const bool timeDispatches = frame.timingFrameId != 0 && state.prepareGpuTiming();
        UINT timingCount = 0;
        const auto dispatch = [&](UINT groupsX, UINT groupsY) {
            if (timeDispatches)
                state.list->EndQuery(state.timingQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, timingCount++);
            state.list->Dispatch(groupsX, groupsY, 1);
            if (timeDispatches)
                state.list->EndQuery(state.timingQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, timingCount++);
        };
        if (imageDispatch) {
            bindDispatchResources(false);
            dispatch((frame.width + 7) / 8, (frame.height + 7) / 8);
            // Resolve reads the full trace image and its guides. The UAV
            // barrier also orders persistent history between frames.
            uavBarrier(state.list.Get(), nullptr);
        }
        if (realtimeLit) {
            state.list->SetComputeRootConstantBufferView(1, state.constants->GetGPUVirtualAddress() + secondDispatchOffset);
            dispatch((frame.width + 7) / 8, (frame.height + 7) / 8);
            uavBarrier(state.list.Get(), nullptr);
        }
        if (temporalDenoise) {
            D3D12_RESOURCE_BARRIER historyBarriers[4]{};
            const auto historyTransition = [](D3D12_RESOURCE_BARRIER& barrier, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = resource;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = before;
                barrier.Transition.StateAfter = after;
            };
            historyTransition(historyBarriers[0], state.historyIndirectWrite.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            historyTransition(historyBarriers[1], state.historyGeometryWrite.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            historyTransition(historyBarriers[2], state.historyIndirectRead.Get(),
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            historyTransition(historyBarriers[3], state.historyGeometryRead.Get(),
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            state.list->ResourceBarrier(4, historyBarriers);
            state.list->CopyResource(state.historyIndirectRead.Get(), state.historyIndirectWrite.Get());
            state.list->CopyResource(state.historyGeometryRead.Get(), state.historyGeometryWrite.Get());
            historyTransition(historyBarriers[0], state.historyIndirectWrite.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            historyTransition(historyBarriers[1], state.historyGeometryWrite.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            historyTransition(historyBarriers[2], state.historyIndirectRead.Get(),
                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            historyTransition(historyBarriers[3], state.historyGeometryRead.Get(),
                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            state.list->ResourceBarrier(4, historyBarriers);
        }
        const auto copyReservoir = [&](const ComPtr<ID3D12Resource>& readReservoir,
            const ComPtr<ID3D12Resource>& writeReservoir) {
            const auto transition = [](D3D12_RESOURCE_BARRIER& barrier, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = resource;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = before;
                barrier.Transition.StateAfter = after;
            };
            D3D12_RESOURCE_BARRIER barriers[2]{};
            transition(barriers[0], writeReservoir.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(barriers[1], readReservoir.Get(),
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            state.list->ResourceBarrier(2, barriers);
            state.list->CopyResource(readReservoir.Get(), writeReservoir.Get());
            transition(barriers[0], writeReservoir.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(barriers[1], readReservoir.Get(),
                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            state.list->ResourceBarrier(2, barriers);
        };
        if (restirIndirectCopy)
            copyReservoir(state.restirReservoirRead, state.restirReservoirWrite);
        if (restirDirectCopy)
            copyReservoir(state.restirDirectRead, state.restirDirectWrite);
        const auto probeDestination = state.native ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
            : D3D12_RESOURCE_STATE_COMMON;
        if (frame.probeUpdate) {
            state.list->SetComputeRootConstantBufferView(1, state.constants->GetGPUVirtualAddress() + secondDispatchOffset);
            bindDispatchResources(true);
            D3D12_RESOURCE_BARRIER probeBarriers[2]{};
            makeTransition(probeBarriers[0], state.probeAtlasTexture.Get(), state.nativeProbeAtlasState,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            makeTransition(probeBarriers[1], state.probeDepthTexture.Get(), state.nativeProbeAtlasState,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            state.list->ResourceBarrier(2, probeBarriers);
            const auto columns = static_cast<UINT>(frame.probeGrid[0] * frame.probeGrid[2]);
            const auto rows = static_cast<UINT>(frame.probeGrid[1]);
            dispatch((columns + 7) / 8, (rows + 7) / 8);
            const auto publishProbeAtlas = [&](ID3D12Resource* atlas, ID3D12Resource* history,
                                               UINT stride) {
                D3D12_RESOURCE_BARRIER barriers[2]{};
                makeTransition(barriers[0], atlas, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COPY_SOURCE);
                makeTransition(barriers[1], history, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_DEST);
                state.list->ResourceBarrier(2, barriers);
                D3D12_TEXTURE_COPY_LOCATION source{}, destination{};
                source.pResource = atlas;
                source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                destination.pResource = history;
                destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                const D3D12_BOX activeRegion{0, 0, 0, columns * stride, rows, 1};
                state.list->CopyTextureRegion(&destination, 0, 0, 0, &source, &activeRegion);
                makeTransition(barriers[0], atlas, D3D12_RESOURCE_STATE_COPY_SOURCE, probeDestination);
                makeTransition(barriers[1], history, D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                state.list->ResourceBarrier(2, barriers);
            };
            publishProbeAtlas(state.probeAtlasTexture.Get(), state.probeAtlasHistory.Get(),
                probeOrder == 2 ? 9u : 4u);
            publishProbeAtlas(state.probeDepthTexture.Get(), state.probeDepthHistory.Get(),
                kProbeDepthDirections);
        }
        if (imageDispatch) {
            for (auto& barrier : transitions)
                std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            if (state.native) {
                transitions[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                transitions[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            }
            // Shared bridge images return to COMMON before the DX11 wait;
            // native images return to raster-consumable states.
            state.list->ResourceBarrier(static_cast<UINT>(std::size(transitions)), transitions);
        }
        if (timingCount)
            state.list->ResolveQueryData(state.timingQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                0, timingCount, state.timingReadback.Get(), 0);
        const HRESULT closeResult = state.list->Close(); recording = false;
        if (failed(closeResult, "Close DXR command list", error)) { state.geometryReady = false; return fail(); }
        ID3D12CommandList* lists[] = {state.list.Get()}; state.queue->ExecuteCommandLists(1, lists);
        state.graphUploadSubmitted = graphVariant;
        if (imageDispatch && state.native) {
            state.nativeOutputState = D3D12_RESOURCE_STATE_COPY_SOURCE;
            state.nativeIndirectState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        if (frame.probeUpdate) state.nativeProbeAtlasState = probeDestination;
        const UINT64 completed = ++state.nextFence;
        // Even a failed signal must prevent allocator/upload reuse on a retry.
        // Waiting for the unsignaled value will fail safely or time out.
        state.submitted = completed;
        if (failed(state.queue->Signal(state.fence.Get(), completed), "Signal DXR completion fence", error)) return fail();
        if (!state.native &&
            failed(state.context11->Wait(state.fence11.Get(), completed), "Wait for hardware ray tracing in DX11", error)) return fail();
        if (failed(state.device->GetDeviceRemovedReason(), "Hardware ray tracing device status", error)) return fail();
        state.positionHash = positionHash; state.triangleHash = triangleHash; state.normalHash = normalHash;
        state.uvVertexHash = uvVertexHash; state.uvTriangleHash = uvTriangleHash;
        state.triangleCount = triangleCount; state.geometryReady = true;
        state.cachedSceneInputs = std::move(nextSceneInputs); state.sceneInputsValid = true;
        state.denoiseTopology = denoiseTopology;
        if (pathLit) {
            if (restart) ++state.giStatus.historyRevision;
            state.historyKey = nextHistory; state.historyValid = true;
            state.accumulatedSamples = std::min(sampleOffset + batch, targetSamples);
            state.sampleSequence = sequenceOffset + batch;
            state.giStatus.effective = GlobalIlluminationMethod::PathTracing;
            state.giStatus.reason = realtime
                ? "Realtime indirect lighting; sampling continuously with a bounded HDR history."
                : state.accumulatedSamples >= targetSamples ? "Target samples reached." : "Accumulating linear HDR samples.";
        } else if (pathRequested) {
            state.giStatus.effective = GlobalIlluminationMethod::Disabled;
            state.giStatus.reason = "Path tracing is paused in this viewport debug mode.";
        } else {
            state.historyValid = false; state.accumulatedSamples = 0; state.sampleSequence = 0;
            state.giStatus.effective = GlobalIlluminationMethod::Disabled;
            state.giStatus.reason = "Global illumination is disabled; using the hardware preview.";
        }
        state.giStatus.effectiveDenoiser = realtimeLit
            ? (denoiseMode == 2 ? GlobalIlluminationDenoiser::TemporalSpatial
                : denoiseMode == 1 ? GlobalIlluminationDenoiser::Spatial : GlobalIlluminationDenoiser::Off)
            : GlobalIlluminationDenoiser::Off;
        state.giStatus.effectiveMotionVectors = (realtimeLit && denoiseMode == 2)
            ? (frame.globalIllumination.motionVectors == GlobalIlluminationMotionVectors::CameraOnly
                ? GlobalIlluminationMotionVectors::CameraOnly : GlobalIlluminationMotionVectors::PerObject)
            : GlobalIlluminationMotionVectors::CameraOnly;
        state.giStatus.accumulatedSamples = state.accumulatedSamples;
        if (frame.probeUpdate) {
            if (!probeHistoryValid) ++state.giStatus.historyRevision;
            state.probeKey = nextProbeKey;
            state.probeHistoryValid = true;
            // float4 constants carry the frame count. This bound retains exact
            // integer increments and freezes only the running-average age.
            state.probeFrame = probeFrame >= 2047u ? 1024u : probeFrame + 1u;
            const char* probeSh = frame.globalIllumination.probeShOrder > 1 ? "SH-L2" : "SH-L1";
            state.giStatus.effective = GlobalIlluminationMethod::ProbeGrid;
            state.giStatus.effectiveMode = GlobalIlluminationMode::Realtime;
            state.giStatus.accumulatedSamples = 1;
            state.giStatus.reason = "Hardware ray-traced DDGI: " +
                std::to_string(probeRays) + " rays per probe, " + probeSh +
                " with directional visibility.";
        }
        state.indirectReady = realtimeLit || frame.reflectionOnly;
        state.dispatches += frame.probeUpdate && frame.reflectionOnly ? 2u : 1u;
        state.message = "D3D12 DXR 1.1 active: " + std::to_string(state.triangleCount) + " triangles. ";
        if (graphVariant) state.message += std::to_string(materials.programs.size()) + " material graph(s), " +
            std::to_string(materials.textures.size()) + " texture(s). ";
        if (pathRequested) {
            state.message += (realtime ? "Realtime GI " : "Progressive GI ") + std::to_string(state.accumulatedSamples) + "/" +
                std::to_string(targetSamples) + " samples; indirect diffuse " +
                (frame.globalIllumination.indirectDiffuse ? "on, " : "off, ") + "indirect specular " +
                (frame.globalIllumination.indirectSpecular ? "on. " : "off. ") + state.giStatus.reason;
        } else if (frame.reflectionOnly) {
            state.message += "Raster reflection rays active.";
        } else if (!frame.probeUpdate) {
            state.message += std::string(frame.reflections ? "Reflections on, " : "Reflections off, ") +
                (frame.shadows ? "shadows on." : "shadows off.");
        }
        state.previousViewProjection = currentViewProjection;
        state.denoiseKey = nextDenoiseKey;
        state.denoiseHistoryValid = temporalDenoise;
        state.restirKey = nextDenoiseKey;
        state.restirHistoryValid = realtimeLit &&
            frame.globalIllumination.sampling == GlobalIlluminationSampling::Restir &&
            frame.globalIllumination.restirIndirect;
        state.restirDirectHistoryValid = realtimeLit &&
            frame.globalIllumination.sampling == GlobalIlluminationSampling::Restir &&
            frame.globalIllumination.restirDirect;
        if (realtimeLit)
            state.message += std::string(" Denoiser: ") + (denoiseMode == 2 ? "temporal+spatial" :
                denoiseMode == 1 ? "spatial" : "off") + ".";
        if (pathRequested && frame.globalIllumination.sampling == GlobalIlluminationSampling::Restir)
            state.message += std::string(" Sampling: ReSTIR (direct ") +
                (frame.globalIllumination.restirDirect ? "on, " : "off, ") + "indirect " +
                (frame.globalIllumination.restirIndirect ? "on, " : "off, ") + "candidates " +
                std::to_string(frame.globalIllumination.restirCandidates) + ").";
        if (frame.probeUpdate)
            state.message += " Ray-traced DDGI probe atlas active (" +
                std::to_string(std::clamp(frame.probeRayCount, 1u, kGiMaxProbeRays)) +
                " rays per probe, 9216x32 " +
                std::string(frame.globalIllumination.probeShOrder > 1 ? "SH-L2" : "SH-L1") +
                " RGBA16F).";
        if (timingCount) {
            state.pendingTiming = {frame.timingFrameId, 0.0, frame.probeUpdate, frame.reflectionOnly};
            state.pendingTimingQueries = timingCount;
        }
        return true;
    } catch (const std::exception& exception) {
        if (recording) { state.list->Close(); state.geometryReady = false; }
        error = std::string("Unable to prepare hardware ray tracing: ") + exception.what();
        return fail();
    }
}

ID3D11Texture2D* HardwareRayTracing::output() const { return impl_->sharedOutput.Get(); }
ID3D11ShaderResourceView* HardwareRayTracing::indirectLighting() const {
    return impl_->indirectReady ? impl_->indirectView.Get() : nullptr;
}
bool HardwareRayTracing::nativeMode() const { return impl_->native; }
ID3D12Resource* HardwareRayTracing::nativeOutput() const {
    return impl_->native ? impl_->outputTexture.Get() : nullptr;
}
ID3D12Resource* HardwareRayTracing::nativeIndirect() const {
    return impl_->native && impl_->indirectReady ? impl_->indirectTexture.Get() : nullptr;
}
ID3D12Resource* HardwareRayTracing::nativeProbeAtlas() const {
    return impl_->native && impl_->probeAtlasReady ? impl_->probeAtlasTexture.Get() : nullptr;
}
ID3D11Texture2D* HardwareRayTracing::probeAtlas() const {
    return impl_->probeAtlasReady ? impl_->sharedProbeAtlas.Get() : nullptr;
}
ID3D12Resource* HardwareRayTracing::nativeProbeDepth() const {
    return impl_->native && impl_->probeAtlasReady ? impl_->probeDepthTexture.Get() : nullptr;
}
ID3D11Texture2D* HardwareRayTracing::probeDepth() const {
    return impl_->probeAtlasReady ? impl_->sharedProbeDepth.Get() : nullptr;
}
std::pair<std::uint32_t, std::uint32_t> HardwareRayTracing::probeAtlasSize() const {
    return {kProbeAtlasColumns, kGiMaxProbeGridAxis};
}
std::pair<std::uint32_t, std::uint32_t> HardwareRayTracing::nativeOutputSize() const {
    return {impl_->width, impl_->height};
}
std::string HardwareRayTracing::status() const { return impl_->message; }
std::vector<std::string> HardwareRayTracing::debugMessages() const {
    std::vector<std::string> result;
    const auto& queue = impl_->infoQueue;
    if (!queue) return result;
    const UINT64 total = queue->GetNumStoredMessages();
    const UINT64 first = total > 128 ? total - 128 : 0;
    for (UINT64 index = first; index < total; ++index) {
        SIZE_T bytes = 0;
        if (FAILED(queue->GetMessage(index, nullptr, &bytes)) || bytes > 1024 * 1024) continue;
        std::vector<unsigned char> storage(bytes);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        if (FAILED(queue->GetMessage(index, message, &bytes))) continue;
        const char* severity = message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "Corruption"
            : message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ? "Error"
            : message->Severity == D3D12_MESSAGE_SEVERITY_WARNING ? "Warning" : "Info";
        result.push_back(std::string(severity) + " [" + std::to_string(message->ID) + "] " +
            std::string(message->pDescription, message->DescriptionByteLength ? message->DescriptionByteLength - 1 : 0));
    }
    return result;
}
std::uint64_t HardwareRayTracing::dispatchCount() const { return impl_->dispatches; }
HardwareTransportTiming HardwareRayTracing::lastGpuTiming() const { return impl_->lastTiming; }
GlobalIlluminationStatus HardwareRayTracing::globalIlluminationStatus() const { return impl_->giStatus; }
std::uint32_t HardwareRayTracing::validationErrorCount() const {
    const auto& queue = impl_->infoQueue;
    if (!queue) return 0;
    std::uint32_t errors = 0;
    const auto count = queue->GetNumStoredMessagesAllowedByRetrievalFilter();
    for (UINT64 index = 0; index < count; ++index) {
        SIZE_T bytes = 0;
        if (FAILED(queue->GetMessage(index, nullptr, &bytes))) continue;
        std::vector<unsigned char> storage(bytes);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        if (SUCCEEDED(queue->GetMessage(index, message, &bytes)) &&
            (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION || message->Severity == D3D12_MESSAGE_SEVERITY_ERROR)) ++errors;
    }
    return errors;
}

} // namespace rae::renderer::d3d12
