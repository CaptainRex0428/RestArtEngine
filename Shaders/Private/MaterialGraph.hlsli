#ifndef RAE_MATERIAL_GRAPH_HLSLI
#define RAE_MATERIAL_GRAPH_HLSLI
// Shared with assets::MaterialOp and MaterialGraphConstants. Register zero
// represents a disconnected input; valid node results occupy slots 1..16.
// Older hosts compile the same on-disk shader tree without a layout define.
#ifndef RAE_MATERIAL_GRAPH_LAYOUT
#define RAE_MATERIAL_GRAPH_LAYOUT 1
#endif
#if RAE_MATERIAL_GRAPH_LAYOUT != 1 && RAE_MATERIAL_GRAPH_LAYOUT != 2
#error Unsupported material graph constant buffer layout
#endif
#if defined(RAE_DXR_GRAPH_TEXTURES)
struct RayMaterialGraph
#else
cbuffer MaterialGraphConstants : register(b11)
#endif
{
    uint4 graphProgram; // instruction count, base color, roughness, metallic
    uint4 graphInstructions[16]; // opcode, a, b, c
    float4 graphValues[16]; // constants, or UV set and texture binding
#if RAE_MATERIAL_GRAPH_LAYOUT == 2
    float4 graphInputDefaults[48]; // A/B/C fallbacks for each Custom HLSL instruction
#endif
};
#if defined(RAE_DXR_GRAPH_TEXTURES)
// One instance references a shared program and the transform of the actual
// hit Actor. UV-less built-ins use the same local projection as raster draws.
struct RayGraphInstance
{
    row_major float4x4 worldToObject;
    uint4 info; // program, projection, reserved, reserved
};
StructuredBuffer<RayMaterialGraph> rayMaterialGraphs : register(t18);
StructuredBuffer<RayGraphInstance> rayGraphInstances : register(t19);
Texture2D<float4> rayGraphTextures[RAE_DXR_GRAPH_TEXTURES] : register(t24);
#else
Texture2D<float4> graphTexture0 : register(t24);
Texture2D<float4> graphTexture1 : register(t25);
Texture2D<float4> graphTexture2 : register(t26);
Texture2D<float4> graphTexture3 : register(t27);
#endif
SamplerState graphSampler : register(s2);

#ifndef RAE_GRAPH_CUSTOM_DEFINED
float4 EvaluateGraphCustom(uint i, float4 a, float4 b, float4 c) { return a; }
#endif

float2 GraphUv(uint channel, GeometryOutput input, uint projection)
{
    if (channel == 1) return input.uv01.zw;
    if (channel == 2) return input.uv23.xy;
    if (channel == 3) return input.uv23.zw;
    // Built-in geometry predates explicit UV streams. Project in object
    // space so preview rotation, instancing and camera motion never slide UVs.
    const float3 p = input.localPosition;
    if (projection == 2) {
        const float3 n = normalize(p);
        return float2(atan2(n.z, n.x) / (2 * PI) + 0.5, acos(clamp(n.y, -1, 1)) / PI);
    }
    if (projection == 3) return p.xz / 24.0 + 0.5;
    if (projection == 4) {
        const float3 axis = abs(p);
        const float2 uv = axis.x >= max(axis.y, axis.z) ? p.zy : (axis.y >= axis.z ? p.xz : p.xy);
        return uv * 0.5 + 0.5;
    }
    return input.uv01.xy;
}

float4 GraphSample(uint slot, float2 uv)
{
    // The current texture uploader supplies one mip. Explicit LOD keeps
    // sampling defined in the per-material instruction loop.
    float4 color = 1.0;
#if defined(RAE_DXR_GRAPH_TEXTURES)
    // Different rays in one wave can hit unrelated materials.
    if (slot < RAE_DXR_GRAPH_TEXTURES)
        color = rayGraphTextures[NonUniformResourceIndex(slot)].SampleLevel(graphSampler, uv, 0);
#else
    if (slot == 0) color = graphTexture0.SampleLevel(graphSampler, uv, 0);
    else if (slot == 1) color = graphTexture1.SampleLevel(graphSampler, uv, 0);
    else if (slot == 2) color = graphTexture2.SampleLevel(graphSampler, uv, 0);
    else if (slot == 3) color = graphTexture3.SampleLevel(graphSampler, uv, 0);
#endif
    return color;
}

#if defined(RAE_DXR_GRAPH_TEXTURES)
void ApplyRayMaterialGraph(uint token, float3 position, float4 uv01, float4 uv23, inout Surface surface)
{
    if (token == 0) return;
    const uint instance = token - 1;
    const uint2 binding = rayGraphInstances[instance].info.xy;
    const uint projection = binding.y;
    const uint4 graphProgram = rayMaterialGraphs[binding.x].graphProgram;
    GeometryOutput input = (GeometryOutput)0;
    input.uv01 = uv01;
    input.uv23 = uv23;
    if (projection > 1)
        input.localPosition = mul(float4(position, 1), rayGraphInstances[instance].worldToObject).xyz;
#else
void ApplyRasterMaterialGraph(GeometryOutput input, inout Surface surface)
{
    if (objectParameters.z == 0) return;
    const uint projection = (uint)objectParameters.z;
#endif
    float4 values[17];
    values[0] = 0;
    [loop] for (uint i = 0; i < graphProgram.x; ++i) {
#if defined(RAE_DXR_GRAPH_TEXTURES)
        const uint4 op = rayMaterialGraphs[binding.x].graphInstructions[i];
        const float4 param = rayMaterialGraphs[binding.x].graphValues[i];
#else
        const uint4 op = graphInstructions[i];
        const float4 param = graphValues[i];
#endif
        const float4 a = values[op.y];
        float4 result;
        switch (op.x) {
            case 0: result = param.xxxx; break;
            case 1: result = param; break;
            case 2: result = float4(GraphUv((uint)param.x, input, projection), 0, 1); break;
            case 3: result = GraphSample((uint)param.y, op.y ? a.xy : GraphUv((uint)param.x, input, projection)); break;
            case 4: result = a + values[op.z]; break;
            case 5: result = a * values[op.z]; break;
            case 6: result = lerp(a, values[op.z], values[op.w].x); break;
            case 7: result = saturate(a); break;
            case 8: result = a[(uint)param.x].xxxx; break;
            case 9:
#if defined(RAE_DXR_GRAPH_TEXTURES)
                result = EvaluateGraphCustom((uint)param.x,
                    op.y ? a : rayMaterialGraphs[binding.x].graphInputDefaults[i * 3],
                    op.z ? values[op.z] : rayMaterialGraphs[binding.x].graphInputDefaults[i * 3 + 1],
                    op.w ? values[op.w] : rayMaterialGraphs[binding.x].graphInputDefaults[i * 3 + 2]);
#elif RAE_MATERIAL_GRAPH_LAYOUT == 2
                result = EvaluateGraphCustom(i,
                    op.y ? a : graphInputDefaults[i * 3],
                    op.z ? values[op.z] : graphInputDefaults[i * 3 + 1],
                    op.w ? values[op.w] : graphInputDefaults[i * 3 + 2]);
#else
                result = EvaluateGraphCustom(i, a, values[op.z], values[op.w]);
#endif
                break;
            default: result = 0; break;
        }
        values[i + 1] = result;
    }
    if (graphProgram.y) surface.albedo = max(0, values[graphProgram.y].rgb);
    if (graphProgram.z) surface.roughness = clamp(values[graphProgram.z].x, 0.045, 1);
    if (graphProgram.w) surface.metallic = saturate(values[graphProgram.w].x);
}
#endif
