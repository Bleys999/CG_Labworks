#include "fullscreen.hlsli"

Texture2D gRaw : register(t0);
Texture2D gDepth : register(t1);
Texture2D gNormal : register(t2);
SamplerState gPointClamp : register(s0);

cbuffer cbRtDenoise : register(b0)
{
    float4x4 gInvViewProj;
    float4 gCamera;
    float4 gParams;
};

float3 DecodeNormal(float3 enc)
{
    return normalize(enc * 2.0f - 1.0f);
}

float4 PS(FSOut pin) : SV_Target
{
    float4 center = gRaw.Sample(gPointClamp, pin.TexC);
    float raw = center.r;
    float blocker = center.g;
    if (gParams.y < 0.5f)
        return float4(raw, raw, center.b, 1.0f);

    float depth = gDepth.Sample(gPointClamp, pin.TexC).r;
    if (depth >= 1.0f || blocker <= 0.0f)
        return float4(raw, raw, center.b, 1.0f);

    float3 worldPos = ReconstructWorld(pin.TexC, depth, gInvViewProj);
    float viewDist = max(distance(worldPos, gCamera.xyz), 1.0f);
    float worldPerPixel = viewDist * gCamera.w * gParams.w * 2.0f;
    float penumbra = blocker * tan(max(gParams.x, 0.0f));
    float radiusPx = penumbra / max(worldPerPixel, 1e-4f);
    radiusPx = min(radiusPx, 5.0f);
    if (radiusPx < 0.75f)
        return float4(raw, raw, center.b, 1.0f);

    float3 nC = DecodeNormal(gNormal.Sample(gPointClamp, pin.TexC).xyz);
    float2 texel = float2(gParams.z, gParams.w);
    int R = (int)ceil(radiusPx);
    float acc = 0.0f;
    float wsum = 0.0f;
    [loop]
    for (int y = -R; y <= R; ++y)
    {
        [loop]
        for (int x = -R; x <= R; ++x)
        {
            float2 su = pin.TexC + float2(x, y) * texel;
            if (su.x < 0.0f || su.y < 0.0f || su.x > 1.0f || su.y > 1.0f)
                continue;
            float dS = gDepth.Sample(gPointClamp, su).r;
            if (dS >= 1.0f || abs(depth - dS) > 0.004f)
                continue;
            float3 nS = DecodeNormal(gNormal.Sample(gPointClamp, su).xyz);
            if (dot(nC, nS) < 0.55f)
                continue;
            float dist = length(float2(x, y));
            if (dist > radiusPx)
                continue;
            float w = exp(-dist * dist / max(radiusPx * radiusPx, 0.25f));
            acc += gRaw.Sample(gPointClamp, su).r * w;
            wsum += w;
        }
    }
    float filtered = wsum > 1e-5f ? acc / wsum : raw;
    return float4(filtered, raw, center.b, 1.0f);
}
