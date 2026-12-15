// Primary rays in realtime mode meet the same pixel centres as rasterization.
// Geometry.w is a ray length here. History stores view-space forward depth so
// we can compare the reprojected point in the previous camera's coordinates.
float3 RealtimePosition(uint2 pixel, float distance)
{
    float3 origin, direction;
    float farDistance;
    PathPrimaryRay(pixel, 0.5, origin, direction, farDistance);
    return origin + direction * distance;
}

bool ProjectGiHistory(float3 position, out float2 previousPixel, out float depth)
{
    float4 clip = mul(float4(position, 1.0), denoisePreviousViewProjection);
    float3 ndc = clip.xyz / max(clip.w, 1e-6);
    float2 uv = ndc.xy * float2(0.5, -0.5) + 0.5;
    previousPixel = uv * float2(outputInfo.xy) - 0.5;
    depth = cameraForward.w > 0.5 ? lerp(cameraLensParams.x, cameraLensParams.y, ndc.z) : clip.w;
    return clip.w > 0.0 && ndc.z >= 0.0 && ndc.z <= 1.0 && all(uv >= 0.0) && all(uv < 1.0);
}

bool GiHistoryMatches(int2 address, float depth, float tolerance, float3 normal, float4 material)
{
    if (any(address < 0) || any(address >= int2(outputInfo.xy))) return false;
    float4 previous = denoisePreviousGeometry.Load(int3(address, 0));
    if (previous.w <= 0.0 || abs(previous.w - depth) > tolerance || dot(previous.xyz, normal) < 0.94)
        return false;
    float4 delta = material - denoisePreviousMaterial.Load(int3(address, 0));
    return dot(delta.xyz, delta.xyz) < 0.025 && abs(delta.w) < 0.10;
}

// Reuse the previous candidate estimate only on the reprojected surface.
// Neither a background pixel nor a newly exposed surface inherits a neighbour.
float3 ReuseGiReservoir(float3 current, float3 previousPosition, float4 geometry, float4 material, uint flags)
{
    float2 projected;
    float depth;
    if (geometry.w <= 0.0 || (flags & 128u) == 0 ||
        !ProjectGiHistory(previousPosition, projected, depth)) return current;
    int2 centre = int2(floor(projected + 0.5));
    float tolerance = max(0.002 * depth, 1.5 * CameraPixelFootprint(previousPosition, float(outputInfo.y)));
    if (!GiHistoryMatches(centre, depth, tolerance, geometry.xyz, material)) return current;
    float4 previous = restirPreviousReservoir.Load(int3(centre, 0));
    if (previous.w <= 0.0) return current;
    float roughness = fmod(material.w, 2.0);
    if ((flags & 64u) != 0u && roughness > 0.2)
    {
        float3 sum = 0.0;
        float count = 0.0;
        [loop] for (int y = -1; y <= 1; ++y)
        [loop] for (int x = -1; x <= 1; ++x)
        {
            int2 neighbour = centre + int2(x, y);
            if ((x == 0 && y == 0) ||
                !GiHistoryMatches(neighbour, depth, tolerance, geometry.xyz, material)) continue;
            float4 tap = restirPreviousReservoir.Load(int3(neighbour, 0));
            if (tap.w <= 0.0) continue;
            sum += tap.rgb;
            count += 1.0;
        }
        if (count > 0.0) previous.rgb = lerp(previous.rgb, sum / count, 0.2);
    }
    return lerp(current, previous.rgb, min(0.8, 1.0 - denoiseOptions.y));
}

void ResolveRealtimeGi(uint2 pixel)
{
    float4 geometry = primaryGeometry[pixel];
    float4 material = primaryMaterial[pixel];
    float3 position = RealtimePosition(pixel, geometry.w);
    bool temporal = denoiseOptions.x >= 1.5;
    if (temporal || ((uint)traceOptions.w & 256u) != 0)
    {
        denoiseHistoryGeometry[pixel] = float4(geometry.xyz, geometry.w > 0.0 ? CameraDepth(position) : 0.0);
        denoiseHistoryMaterial[pixel] = material;
    }
    if (geometry.w <= 0.0)
    {
        indirectLightingOutput[pixel] = 0.0;
        if (temporal) denoiseHistoryIndirect[pixel] = 0.0;
        return;
    }
    float roughness = fmod(material.w, 2.0);
    float footprint = CameraPixelFootprint(position, float(outputInfo.y));
    float3 raw = pathAccumulation[pixel].rgb;
    float3 resolved = raw;
    if (denoiseOptions.x >= 0.5)
    {
        // Keep near-mirror reflections sharp. For rough surfaces filter only
        // neighbours on the same plane/normal and with similar material values.
        // Longer iteration counts add wider 5x5 taps (multi-scale approximation
        // of a-trous) instead of repeating the same one-pixel kernel.
        int radius = roughness < 0.12 ? 0 : 2;
        float3 sum = 0.0;
        float total = 0.0;
        float3 brightest = 0.0;
        float brightestWeight = 0.0;
        uint iterations = clamp((uint)denoiseOptions.w, 1u, 4u);
        if (radius > 0)
        {
            [loop] for (uint iteration = 0; iteration < iterations; ++iteration)
            {
                int step = int(1u << min(iteration, 3u));
                float iterationWeight = exp(-float(iteration) * 0.3);
                float3 peak = 0.0;
                float peakWeight = 0.0;
                [loop] for (int y = -radius; y <= radius; ++y)
                [loop] for (int x = -radius; x <= radius; ++x)
                {
                    int2 neighbour = int2(pixel) + int2(x, y) * step;
                    if (any(neighbour < 0) || any(neighbour >= int2(outputInfo.xy))) continue;
                    float4 otherGeometry = primaryGeometry[neighbour];
                    if (otherGeometry.w <= 0.0) continue;
                    float cosine = saturate(dot(geometry.xyz, otherGeometry.xyz));
                    if (cosine < 0.9) continue;
                    float4 otherMaterial = primaryMaterial[neighbour];
                    float3 delta = RealtimePosition(uint2(neighbour), otherGeometry.w) - position;
                    float planeDistance = abs(dot(delta, geometry.xyz));
                    float3 colorDelta = material.rgb - otherMaterial.rgb;
                    if (abs(material.w - otherMaterial.w) > 0.20) continue;
                    float weight = exp(-float(x*x + y*y) / 4.0) * iterationWeight
                        * pow(cosine, 32.0) * exp(-planeDistance / footprint)
                        * exp(-dot(colorDelta, colorDelta) * 32.0 - abs(material.w - otherMaterial.w) * 32.0);
                    float3 radiance = pathAccumulation[neighbour].rgb;
                    sum += radiance * weight;
                    if (weight > 0.01 && PathLuminance(radiance) > PathLuminance(peak))
                    {
                        peak = radiance;
                        peakWeight = weight;
                    }
                    total += weight;
                }
                // The same bright path may appear at several scales.
                brightest += peak * peakWeight;
                brightestWeight += peakWeight;
            }
            // Suppress isolated, high-energy samples on rough receivers only.
            // Preserve the chromaticity of the sample. Nearby bright samples
            // raise the limit, retaining coherent highlights and bright edges.
            if (temporal && roughness > 0.35 && total - brightestWeight > 3.0 && brightestWeight > 0.0)
            {
                float rest = max(0.0, PathLuminance(sum - brightest)) / (total - brightestWeight);
                float peak = PathLuminance(brightest) / brightestWeight;
                float keep = saturate((8.0 * rest + 0.001) / max(peak, 1e-6));
                sum -= brightest * (1.0 - keep) * smoothstep(0.35, 0.7, roughness);
            }
            resolved = sum / max(total, 1e-8);
        }
        else
        {
            resolved = raw;
        }
    }
    if (temporal)
    {
        float age = 1.0;
        float2 projected;
        float depth;
        if (denoiseOptions.z < 0.5 && ProjectGiHistory(primaryPreviousPosition[pixel].xyz, projected, depth))
        {
            // Filter each bilinear tap independently. Never interpolate depth
            // first, as that could construct a false match at a silhouette.
            int2 base = int2(floor(projected));
            float2 blend = frac(projected);
            float4 sum = 0.0;
            float coverage = 0.0;
            float tolerance = max(0.002 * depth, 1.5 * footprint);
            [unroll] for (int j = 0; j < 2; ++j)
            [unroll] for (int i = 0; i < 2; ++i)
            {
                int2 address = base + int2(i, j);
                float2 weight = lerp(1.0 - blend, blend, float2(i, j));
                float tap = weight.x * weight.y;
                if (tap < 1e-5 || !GiHistoryMatches(address, depth, tolerance, geometry.xyz, material)) continue;
                float4 prior = denoisePreviousIndirect.Load(int3(address, 0));
                if (prior.w <= 0.0) continue;
                sum += prior * tap;
                coverage += tap;
            }
            if (coverage > 0.1)
            {
                float4 previous = sum / coverage;
                float motion = length(projected - float2(pixel));
                float confidence = coverage / (1.0 + motion * lerp(1.0, 0.07, smoothstep(0.05, 0.35, roughness)));
                // Bound moving history using the current receiving surface only.
                // A static high-variance pixel needs its previous illumination
                // even when this frame's individual path happened to miss.
                if (motion > 0.1 || coverage < 0.99 || length(primaryPreviousPosition[pixel].xyz - position) > footprint * 0.1)
                {
                    float3 low = min(raw, resolved), high = max(raw, resolved);
                    [loop] for (int y = -1; y <= 1; ++y)
                    [loop] for (int x = -1; x <= 1; ++x)
                    {
                        int2 neighbour = int2(pixel) + int2(x, y);
                        if (any(neighbour < 0) || any(neighbour >= int2(outputInfo.xy))) continue;
                        float4 other = primaryGeometry[neighbour];
                        float4 delta = primaryMaterial[neighbour] - material;
                        if (other.w <= 0.0 || dot(geometry.xyz, other.xyz) < 0.94 ||
                            abs(geometry.w - other.w) > tolerance * 2.0 ||
                            dot(delta.xyz, delta.xyz) > 0.025 || abs(delta.w) > 0.1) continue;
                        float3 sample = pathAccumulation[neighbour].rgb;
                        low = min(low, sample);
                        high = max(high, sample);
                    }
                    previous.rgb = clamp(previous.rgb, low, high);
                }
                age = min(1.0 + previous.w * confidence, min(32.0, rcp(denoiseOptions.y)));
                float historyWeight = min(1.0 - rcp(age), confidence);
                resolved = lerp(resolved, previous.rgb, historyWeight);
            }
        }
        denoiseHistoryIndirect[pixel] = float4(clamp(resolved, 0.0, 65504.0), age);
    }
    indirectLightingOutput[pixel] = float4(clamp(resolved, 0.0, 65504.0), 1.0);
}
