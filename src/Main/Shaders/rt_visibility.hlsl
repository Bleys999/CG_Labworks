#include "fullscreen.hlsli"

RaytracingAccelerationStructure gTlas : register(t3);
Texture2D gDepth : register(t0);
Texture2D gNormal : register(t1);
SamplerState gPointClamp : register(s0);

cbuffer cbRtShadow : register(b0)
{
    float4 gLightDir;
    float4 gRtParams;
    float4x4 gInvViewProj;
};

static const int RT_SAMPLES = 16;

float3 DecodeNormal(float3 enc)
{
    return normalize(enc * 2.0f - 1.0f);
}

float Hash21(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float2 Hash22(float2 p)
{
    float n = Hash21(p);
    return float2(n, Hash21(p + n + 0.21));
}

bool TraceHit(float3 origin, float3 dir, float tMax, out float hitT)
{
    hitT = tMax;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = 0.02f;
    ray.TMax = tMax;

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    q.TraceRayInline(gTlas, RAY_FLAG_FORCE_OPAQUE, 0xFF, ray);
    while (q.Proceed())
    {
    }

    if (q.CommittedStatus() == COMMITTED_NOTHING)
        return false;

    hitT = q.CommittedRayT();
    return true;
}

float StochasticVisibility(float3 worldPos, float3 N, float2 uv, out float blockerDist, out float hardVis)
{
    float3 L = normalize(-gLightDir.xyz);
    float slope = 1.0f - saturate(dot(N, L));
    float bias = gRtParams.z * (1.0f + slope * 10.0f);
    float3 origin = worldPos + N * bias + L * bias;
    float3 up = abs(L.y) < 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
    float3 t = normalize(cross(up, L));
    float3 b = cross(L, t);
    const float radius = gRtParams.x;
    float2 seed = uv * 4096.0f + 0.37f;

    float hardT;
    hardVis = TraceHit(origin, L, gRtParams.y, hardT) ? 0.0f : 1.0f;

    float acc = 0.0f;
    blockerDist = 1e8f;
    bool anyHit = false;
    [loop]
    for (int i = 0; i < RT_SAMPLES; ++i)
    {
        float2 h = Hash22(seed + (float)i * 13.17f);
        float a = h.x * 6.2831853f;
        float rh = sqrt(h.y) * radius;
        float3 dir = normalize(L + (t * cos(a) + b * sin(a)) * rh);
        float hitT;
        if (TraceHit(origin, dir, gRtParams.y, hitT))
        {
            anyHit = true;
            blockerDist = min(blockerDist, hitT);
            acc += 0.0f;
        }
        else
        {
            acc += 1.0f;
        }
    }
    if (!anyHit)
        blockerDist = 0.0f;
    return acc / (float)RT_SAMPLES;
}

float4 PS(FSOut pin) : SV_Target
{
    float depth = gDepth.Sample(gPointClamp, pin.TexC).r;
    if (depth >= 1.0f)
        return float4(1.0f, 0.0f, 1.0f, 1.0f);

    float3 N = DecodeNormal(gNormal.Sample(gPointClamp, pin.TexC).xyz);
    float3 worldPos = ReconstructWorld(pin.TexC, depth, gInvViewProj);
    float blocker = 0.0f;
    float hard = 1.0f;
    float vis = StochasticVisibility(worldPos, N, pin.TexC, blocker, hard);
    return float4(vis, blocker, hard, 1.0f);
}
