cbuffer cbMesh : register(b0)
{
    float4x4 gWorldViewProj;
    float4x4 gWorld;
    float gMeshletDebug;
    float3 gPad;
};

struct Vertex
{
    float4 Pos;
    float4 Normal;
    float4 Tex;
    float4 Color;
};

struct Meshlet
{
    uint VertOffset;
    uint VertCount;
    uint PrimOffset;
    uint PrimCount;
};

StructuredBuffer<Vertex> gVertices : register(t0);
StructuredBuffer<Meshlet> gMeshlets : register(t1);
Buffer<uint> gUnique : register(t2);
Buffer<uint> gPrims : register(t3);

struct MeshOut
{
    float4 PosH : SV_Position;
    float3 NormalW : NORMAL;
    float2 TexC : TEXCOORD0;
    nointerpolation uint MeshletId : TEXCOORD1;
    float4 Color : COLOR0;
};

struct GBufferOut
{
    float4 Albedo : SV_Target0;
    float4 Normal : SV_Target1;
};

[NumThreads(128, 1, 1)]
[OutputTopology("triangle")]
void MS(
    uint gtid : SV_GroupIndex,
    uint3 gid : SV_GroupID,
    out vertices MeshOut verts[64],
    out indices uint3 tris[126])
{
    Meshlet m = gMeshlets[gid.x];
    SetMeshOutputCounts(m.VertCount, m.PrimCount);

    if (gtid < m.VertCount)
    {
        Vertex v = gVertices[gUnique[m.VertOffset + gtid]];
        MeshOut o;
        o.PosH = mul(float4(v.Pos.xyz, 1.0f), gWorldViewProj);
        o.NormalW = mul(float4(v.Normal.xyz, 0.0f), gWorld).xyz;
        o.TexC = v.Tex.xy;
        o.MeshletId = gid.x;
        o.Color = v.Color;
        verts[gtid] = o;
    }

    if (gtid < m.PrimCount)
    {
        uint packed = gPrims[m.PrimOffset + gtid];
        tris[gtid] = uint3(packed & 255u, (packed >> 8) & 255u, (packed >> 16) & 255u);
    }
}

float3 MeshletColor(uint id)
{
    float n = frac(sin(float(id) * 12.9898f) * 43758.5453f);
    return saturate(float3(
        frac(n * 6.13f + 0.15f),
        frac(n * 3.71f + 0.42f),
        frac(n * 2.17f + 0.73f)));
}

GBufferOut PS(MeshOut pin)
{
    GBufferOut o;
    float3 n = normalize(pin.NormalW);
    float3 skin = pin.Color.rgb;
    if (gMeshletDebug > 0.5f)
        skin = MeshletColor(pin.MeshletId);
    o.Albedo = float4(skin, lerp(0.55f, 0.32f, pin.Color.a));
    o.Normal = float4(n * 0.5f + 0.5f, pin.Color.a);
    return o;
}
