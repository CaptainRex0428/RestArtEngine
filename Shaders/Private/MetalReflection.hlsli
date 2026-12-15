// Shared Smith visibility for the path integrator and the reflected direction
// sampled from the distribution of *visible* GGX normals.
float GgxSmithG1(float cosine, float alphaSquared)
{
    return 2.0 * cosine / max(cosine + sqrt(alphaSquared +
        (1.0 - alphaSquared) * cosine * cosine), 1e-8);
}

float MetalGlossBlend(float roughness)
{
    return smoothstep(0.05, 0.115, roughness);
}

struct MetalReflectionLobe
{
    float3 normal;
    float3 view;
    float3 stretched;
    float3 tangent;
    float3 bitangent;
    float alpha;
    float projected;
    float2 orientation;
};

MetalReflectionLobe MetalLobe(float3 normal, float3 view, float roughness)
{
    MetalReflectionLobe lobe;
    lobe.normal = normal;
    lobe.view = view;
    lobe.alpha = roughness * roughness;
    float nv = saturate(dot(normal, view));
    float3 planar = view - normal * nv;
    lobe.stretched = normalize(normal * nv + lobe.alpha * planar);
    float3 axis = cross(normal, planar);
    float3 frameX = normalize(cross(abs(normal.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0), normal));
    lobe.tangent = dot(axis, axis) > 1e-8 ? normalize(axis) : frameX;
    // Keep azimuth fixed on a plane, even as the view crosses its normal.
    lobe.orientation = float2(dot(frameX, lobe.tangent), dot(frameX, cross(normal, lobe.tangent)));
    lobe.bitangent = cross(lobe.stretched, lobe.tangent);
    lobe.projected = 0.5 + 0.5 * saturate(dot(lobe.stretched, normal));
    return lobe;
}

float3 MetalGlossRay(MetalReflectionLobe lobe, uint2 pixel, uint tap, out float weight)
{
    // Jitter within strata without changing them each frame. Give more
    // samples to the long GGX tail, weighting by the derivative of the warp.
    // Complementary radii make the two pair weights sum to exactly two.
    uint seed = pixel.x * 0x1f1f1f1fu + pixel.y * 0x9e3779b9u;
    seed = (seed ^ (seed >> 16)) * 0x7feb352du;
    seed = (seed ^ (seed >> 15)) * 0x846ca68bu;
    float2 jitter = (float2(seed & 65535u, seed >> 16u) + 0.5) / 65536.0;
    // Both coordinates are invertible as a pair modulo five. A 5x5
    // footprint sees all 25 ranks before jitter. Narrower footprints
    // randomize azimuth more to break up sparse, repeating outer hits.
    uint stratum = (pixel.x + 2u * pixel.y) % 5u + 5u * ((2u * pixel.x + pixel.y) % 5u);
    float rank = frac((float(stratum) + 3.0 * jitter.x - 1.0) / 25.0);
    float s = rank * 0.5;
    if (tap & 1u) s = 1.0 - s;
    float u = s + 0.9 * s * (1.0 - s);
    weight = 1.0 + 0.9 * (1.0 - 2.0 * s);
    float rotation = lerp(0.65, 0.13, smoothstep(0.02, 0.075, lobe.alpha));
    float phase = PI * frac(float(stratum) * 0.61803399 + float(tap & 1u) * 0.5 + jitter.y * rotation);
    float2 disk = float2(cos(phase), sin(phase)) * sqrt(u);
    if (tap >= 2u) disk = -disk;
    disk = disk.x * lobe.orientation + disk.y * float2(-lobe.orientation.y, lobe.orientation.x);

    // Project the hemisphere visible from the stretched view onto the disk.
    // Compress its lower half at grazing angles, then undo the GGX stretch.
    disk.y = lerp(sqrt(saturate(1.0 - disk.x * disk.x)), disk.y, lobe.projected);
    float3 hemisphere = lobe.tangent * disk.x + lobe.bitangent * disk.y +
        lobe.stretched * sqrt(saturate(1.0 - dot(disk, disk)));
    float cosine = saturate(dot(hemisphere, lobe.normal));
    float3 halfway = normalize(hemisphere * lobe.alpha + lobe.normal * ((1.0 - lobe.alpha) * cosine));
    return reflect(-lobe.view, halfway);
}
