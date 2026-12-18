#include "AppleObject.h"
#include "../../../Common/Assets/Texture.h"
#include "../../../Common/Assets/tiny_obj_loader.h"
#include "../../../Common/Rendering/GBuffer.h"
#include "../../../Common/Rendering/RenderingSystem.h"
#include <algorithm>
#include <cfloat>
#include <fstream>
#include <unordered_map>

using namespace DirectX;
using Microsoft::WRL::ComPtr;

namespace
{
    struct GpuVertex
    {
        XMFLOAT4 Pos;
        XMFLOAT4 Normal;
        XMFLOAT4 Tex;
        XMFLOAT4 Color;
    };

    struct GpuMeshlet
    {
        UINT VertOffset;
        UINT VertCount;
        UINT PrimOffset;
        UINT PrimCount;
    };

    static_assert(sizeof(GpuVertex) == 64, "vertex stride");
    static_assert(sizeof(GpuMeshlet) == 16, "meshlet stride");

    template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename Inner>
    struct alignas(void*) StreamItem
    {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Kind = Type;
        Inner Data{};
    };

    std::string ExeDirectory()
    {
        char exePath[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exePath, MAX_PATH);
        char* slash = strrchr(exePath, '\\');
        if (slash)
            *slash = 0;
        return std::string(exePath);
    }

    ComPtr<ID3DBlob> LoadCso(const wchar_t* fileName)
    {
        wchar_t exePath[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        wchar_t* slash = wcsrchr(exePath, L'\\');
        if (slash)
            *slash = 0;
        const std::wstring candidates[] = {
            std::wstring(exePath) + L"\\Shaders\\" + fileName,
            std::wstring(L"Shaders\\") + fileName,
            std::wstring(L"..\\Shaders\\") + fileName
        };
        for (const std::wstring& path : candidates)
        {
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            if (!in)
                continue;
            const std::streamsize size = in.tellg();
            if (size <= 0)
                continue;
            in.seekg(0, std::ios::beg);
            std::vector<char> bytes((size_t)size);
            if (!in.read(bytes.data(), size))
                continue;
            ComPtr<ID3DBlob> blob;
            ThrowIfFailed(D3DCreateBlob((SIZE_T)size, blob.GetAddressOf()));
            memcpy(blob->GetBufferPointer(), bytes.data(), (size_t)size);
            return blob;
        }
        OutputDebugStringW((std::wstring(L"Missing shader ") + fileName + L"\n").c_str());
        return nullptr;
    }

    bool MeshShadersSupported(ID3D12Device* device)
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 options = {};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options))))
            return false;
        return options.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
    }

    bool BuildMeshlets(
        const std::vector<UINT>& indices,
        UINT vertexCount,
        std::vector<GpuMeshlet>& meshlets,
        std::vector<UINT>& unique,
        std::vector<UINT>& prims)
    {
        const UINT kMaxVerts = 64;
        const UINT kMaxPrims = 126;
        std::vector<UINT> slot(vertexCount, 0xffffffffu);
        std::vector<UINT> touched;
        std::vector<UINT> verts;
        std::vector<UINT> faces;
        touched.reserve(kMaxVerts);
        auto flush = [&]()
        {
            if (faces.empty())
                return;
            GpuMeshlet m{};
            m.VertOffset = (UINT)unique.size();
            m.VertCount = (UINT)verts.size();
            m.PrimOffset = (UINT)prims.size();
            m.PrimCount = (UINT)faces.size();
            unique.insert(unique.end(), verts.begin(), verts.end());
            prims.insert(prims.end(), faces.begin(), faces.end());
            meshlets.push_back(m);
            for (UINT id : touched)
                slot[id] = 0xffffffffu;
            touched.clear();
            verts.clear();
            faces.clear();
        };

        for (size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            const UINT tri[3] = { indices[i], indices[i + 1], indices[i + 2] };
            UINT fresh = 0;
            for (UINT id : tri)
            {
                if (id >= vertexCount)
                    return false;
                if (slot[id] == 0xffffffffu)
                    ++fresh;
            }
            if (!faces.empty() && (verts.size() + fresh > kMaxVerts || faces.size() + 1 > kMaxPrims))
                flush();
            UINT loc[3];
            for (int k = 0; k < 3; ++k)
            {
                if (slot[tri[k]] == 0xffffffffu)
                {
                    loc[k] = (UINT)verts.size();
                    slot[tri[k]] = loc[k];
                    touched.push_back(tri[k]);
                    verts.push_back(tri[k]);
                }
                else
                {
                    loc[k] = slot[tri[k]];
                }
            }
            faces.push_back(loc[0] | (loc[1] << 8) | (loc[2] << 16));
        }
        flush();

        UINT total = 0;
        for (const GpuMeshlet& m : meshlets)
        {
            total += m.PrimCount;
            for (UINT p = 0; p < m.PrimCount; ++p)
            {
                const UINT packed = prims[m.PrimOffset + p];
                const UINT a = packed & 255u;
                const UINT b = (packed >> 8) & 255u;
                const UINT c = (packed >> 16) & 255u;
                if (a >= m.VertCount || b >= m.VertCount || c >= m.VertCount)
                    return false;
            }
        }
        return total == (UINT)(indices.size() / 3);
    }
}

AppleObject::AppleObject(const std::string& name)
    : GameObject(name)
{
}

void AppleObject::Place(float x, float groundY, float z)
{
    SetScale(mFitScale, mFitScale, mFitScale);
    SetPosition(x, groundY - mMinY * mFitScale, z);
}

void AppleObject::Update(const GameTimer&)
{
}

void AppleObject::UpdateConstantBuffer(FXMMATRIX view, FXMMATRIX proj)
{
    if (!mCB)
        return;
    const XMMATRIX world = GetWorldMatrix();
    MeshConstants cb{};
    XMStoreFloat4x4(&cb.WorldViewProj, XMMatrixTranspose(world * view * proj));
    XMStoreFloat4x4(&cb.World, XMMatrixTranspose(world));
    cb.MeshletDebug = mMeshletDebug ? 1.0f : 0.0f;
    mCB->CopyData(0, cb);
}

void AppleObject::Draw(ID3D12GraphicsCommandList* cmdList)
{
    if (!mReady || !mPSO)
        return;
    ComPtr<ID3D12GraphicsCommandList6> cmd6;
    if (FAILED(cmdList->QueryInterface(IID_PPV_ARGS(&cmd6))))
        return;

    cmd6->SetGraphicsRootSignature(mRootSignature.Get());
    cmd6->SetPipelineState(mPSO.Get());
    cmd6->SetGraphicsRootConstantBufferView(0, mCB->Resource()->GetGPUVirtualAddress());
    ID3D12DescriptorHeap* heap = mHeap.Get();
    cmd6->SetDescriptorHeaps(1, &heap);
    cmd6->SetGraphicsRootDescriptorTable(1, mHeap->GetGPUDescriptorHandleForHeapStart());
    cmd6->DispatchMesh(mMeshletCount, 1, 1);

    if (mRendering)
        mRendering->ApplyGeometryPass(cmdList);
}

bool AppleObject::Initialize(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList, TextureManager*)
{
    if (!MeshShadersSupported(device))
    {
        OutputDebugStringA("Mesh shaders are not supported\n");
        return true;
    }

    std::string objPath = ExeDirectory() + "\\models\\TREN.obj";
    std::string texPath = ExeDirectory() + "\\models\\TREN.png";
    if (!LoadAndBuild(device, cmdList, objPath, texPath))
    {
        MessageBoxA(nullptr, "TREN.obj was not loaded", "Train", MB_OK);
        return false;
    }
    if (!BuildPipeline(device))
    {
        MessageBoxA(nullptr, "Mesh shader pipeline was not created", "Apple", MB_OK);
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.NumDescriptors = 5;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&mHeap)));

    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(mHeap->GetCPUDescriptorHandleForHeapStart());

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Buffer.FirstElement = 0;
    srv.Buffer.NumElements = mVertexCount;
    srv.Buffer.StructureByteStride = sizeof(GpuVertex);
    device->CreateShaderResourceView(mVertices.Get(), &srv, cpu);
    cpu.Offset(1, inc);

    srv.Buffer.NumElements = mMeshletCount;
    srv.Buffer.StructureByteStride = sizeof(GpuMeshlet);
    device->CreateShaderResourceView(mMeshlets.Get(), &srv, cpu);
    cpu.Offset(1, inc);

    srv.Format = DXGI_FORMAT_R32_UINT;
    srv.Buffer.NumElements = (UINT)(mUnique->GetDesc().Width / sizeof(UINT));
    srv.Buffer.StructureByteStride = 0;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
    device->CreateShaderResourceView(mUnique.Get(), &srv, cpu);
    cpu.Offset(1, inc);

    srv.Buffer.NumElements = (UINT)(mPrims->GetDesc().Width / sizeof(UINT));
    device->CreateShaderResourceView(mPrims.Get(), &srv, cpu);
    cpu.Offset(1, inc);

    if (mAlbedo && mAlbedo->GetResource())
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC tex{};
        tex.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        tex.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        tex.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(mAlbedo->GetResource(), &tex, cpu);
    }

    mReady = true;
    return true;
}

bool AppleObject::LoadAndBuild(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList, const std::string& objPath, const std::string& texPath)
{
    tinyobj::attrib_t attrib;
    std::vector<tinyobj::shape_t> shapes;
    std::vector<tinyobj::material_t> materials;
    std::string warn, err;
    std::string mtlDir;
    const auto slash = objPath.find_last_of("\\/");
    if (slash != std::string::npos)
        mtlDir = objPath.substr(0, slash);
    if (!tinyobj::LoadObj(&attrib, &shapes, &materials, &warn, &err, objPath.c_str(), mtlDir.empty() ? nullptr : mtlDir.c_str(), true))
    {
        OutputDebugStringA(err.c_str());
        return false;
    }
    if (attrib.vertices.size() < 9 || shapes.empty())
        return false;

    const UINT srcCount = (UINT)(attrib.vertices.size() / 3);
    struct Corner { UINT vi; UINT ti; UINT ni; UINT rgba; };
    struct CornerKey
    {
        UINT vi, ti, ni, rgba;
        bool operator==(const CornerKey& o) const
        {
            return vi == o.vi && ti == o.ti && ni == o.ni && rgba == o.rgba;
        }
    };
    struct CornerHash
    {
        size_t operator()(const CornerKey& k) const
        {
            size_t h = k.vi;
            h ^= (size_t)k.ni + 0x9e3779b9u + (h << 6) + (h >> 2);
            h ^= (size_t)k.ti + 0x9e3779b9u + (h << 6) + (h >> 2);
            h ^= (size_t)k.rgba + 0x9e3779b9u + (h << 6) + (h >> 2);
            return h;
        }
    };
    size_t indexHint = 0;
    for (const auto& shape : shapes)
        indexHint += shape.mesh.indices.size();
    std::vector<Corner> corners;
    corners.reserve(indexHint);
    std::vector<XMFLOAT3> accum(srcCount, XMFLOAT3(0, 0, 0));
    std::vector<char> seen(srcCount, 0);
    XMFLOAT3 bmin(FLT_MAX, FLT_MAX, FLT_MAX);
    XMFLOAT3 bmax(-FLT_MAX, -FLT_MAX, -FLT_MAX);

    auto packColor = [](float r, float g, float b, float metal)
    {
        auto ch = [](float x)
        {
            int v = (int)(x * 255.0f + 0.5f);
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            return (UINT)v;
        };
        return ch(r) | (ch(g) << 8) | (ch(b) << 16) | (ch(metal) << 24);
    };

    auto position = [&](UINT vi)
    {
        return XMVectorSet(
            attrib.vertices[3 * (size_t)vi + 0],
            attrib.vertices[3 * (size_t)vi + 1],
            attrib.vertices[3 * (size_t)vi + 2],
            1.0f);
    };

    for (const auto& shape : shapes)
    {
        size_t indexOffset = 0;
        for (size_t f = 0; f < shape.mesh.num_face_vertices.size(); ++f)
        {
            const int fv = shape.mesh.num_face_vertices[f];
            if (fv != 3)
            {
                indexOffset += (size_t)fv;
                continue;
            }
            int matId = -1;
            if (f < shape.mesh.material_ids.size())
                matId = shape.mesh.material_ids[f];
            float cr = 0.45f, cg = 0.47f, cb = 0.50f, metal = 0.05f;
            if (matId >= 0 && (size_t)matId < materials.size())
            {
                const tinyobj::material_t& mat = materials[(size_t)matId];
                cr = mat.diffuse[0];
                cg = mat.diffuse[1];
                cb = mat.diffuse[2];
                const std::string& name = mat.name;
                if (name.find("metal") != std::string::npos || name.find("dorado") != std::string::npos || name.find("placa") != std::string::npos)
                    metal = 0.85f;
            }
            const UINT rgba = packColor(cr, cg, cb, metal);
            Corner face[3];
            bool faceOk = true;
            for (int v = 0; v < 3; ++v)
            {
                const tinyobj::index_t idx = shape.mesh.indices[indexOffset + (size_t)v];
                if (idx.vertex_index < 0 || (size_t)idx.vertex_index >= srcCount)
                {
                    faceOk = false;
                    break;
                }
                face[v].vi = (UINT)idx.vertex_index;
                face[v].ti = 0xffffffffu;
                face[v].ni = 0xffffffffu;
                face[v].rgba = rgba;
                if (idx.texcoord_index >= 0 && (size_t)idx.texcoord_index * 2 + 1 < attrib.texcoords.size())
                    face[v].ti = (UINT)idx.texcoord_index;
                if (idx.normal_index >= 0 && (size_t)idx.normal_index * 3 + 2 < attrib.normals.size())
                    face[v].ni = (UINT)idx.normal_index;
                if (!seen[face[v].vi])
                {
                    const float x = attrib.vertices[3 * (size_t)face[v].vi + 0];
                    const float y = attrib.vertices[3 * (size_t)face[v].vi + 1];
                    const float z = attrib.vertices[3 * (size_t)face[v].vi + 2];
                    bmin.x = (std::min)(bmin.x, x);
                    bmin.y = (std::min)(bmin.y, y);
                    bmin.z = (std::min)(bmin.z, z);
                    bmax.x = (std::max)(bmax.x, x);
                    bmax.y = (std::max)(bmax.y, y);
                    bmax.z = (std::max)(bmax.z, z);
                    seen[face[v].vi] = 1;
                }
            }
            if (!faceOk)
            {
                indexOffset += 3;
                continue;
            }
            const XMVECTOR n = XMVector3Cross(
                XMVectorSubtract(position(face[1].vi), position(face[0].vi)),
                XMVectorSubtract(position(face[2].vi), position(face[0].vi)));
            for (int k = 0; k < 3; ++k)
            {
                if (face[k].ni == 0xffffffffu)
                {
                    XMFLOAT3 cur = accum[face[k].vi];
                    XMStoreFloat3(&accum[face[k].vi], XMVectorAdd(XMLoadFloat3(&cur), n));
                }
                corners.push_back(face[k]);
            }
            indexOffset += 3;
        }
    }

    const float cx = 0.5f * (bmin.x + bmax.x);
    const float cz = 0.5f * (bmin.z + bmax.z);
    const float spanX = bmax.x - bmin.x;
    const float spanY = bmax.y - bmin.y;
    const float spanZ = bmax.z - bmin.z;
    std::unordered_map<CornerKey, UINT, CornerHash> weld;
    weld.reserve(corners.size() / 3);
    std::vector<GpuVertex> vertices;
    std::vector<UINT> srcOf;
    std::vector<UINT> normalOf;
    std::vector<UINT> indices;
    vertices.reserve(srcCount);
    srcOf.reserve(srcCount);
    normalOf.reserve(srcCount);
    indices.reserve(corners.size());
    auto unpack = [](UINT rgba, int shift)
    {
        return (float)((rgba >> shift) & 255u) / 255.0f;
    };
    for (const Corner& c : corners)
    {
        const CornerKey key{ c.vi, c.ti, c.ni, c.rgba };
        const auto it = weld.find(key);
        if (it != weld.end())
        {
            indices.push_back(it->second);
            continue;
        }
        GpuVertex vert{};
        vert.Pos = XMFLOAT4(
            attrib.vertices[3 * (size_t)c.vi + 0] - cx,
            attrib.vertices[3 * (size_t)c.vi + 1] - bmin.y,
            attrib.vertices[3 * (size_t)c.vi + 2] - cz,
            1.0f);
        if (c.ti != 0xffffffffu)
        {
            vert.Tex = XMFLOAT4(
                attrib.texcoords[2 * (size_t)c.ti + 0],
                1.0f - attrib.texcoords[2 * (size_t)c.ti + 1],
                0.0f,
                0.0f);
        }
        vert.Color = XMFLOAT4(unpack(c.rgba, 0), unpack(c.rgba, 8), unpack(c.rgba, 16), unpack(c.rgba, 24));
        const UINT id = (UINT)vertices.size();
        vertices.push_back(vert);
        srcOf.push_back(c.vi);
        normalOf.push_back(c.ni);
        weld.emplace(key, id);
        indices.push_back(id);
    }
    for (UINT i = 0; i < (UINT)vertices.size(); ++i)
    {
        XMVECTOR n = XMVectorSet(0, 1, 0, 0);
        if (normalOf[i] != 0xffffffffu)
        {
            const size_t ni = normalOf[i];
            n = XMVectorSet(
                attrib.normals[3 * ni + 0],
                attrib.normals[3 * ni + 1],
                attrib.normals[3 * ni + 2],
                0.0f);
        }
        else
            n = XMLoadFloat3(&accum[srcOf[i]]);
        if (XMVectorGetX(XMVector3LengthSq(n)) < 1e-12f)
            n = XMVectorSet(0, 1, 0, 0);
        XMStoreFloat4(&vertices[i].Normal, XMVector3Normalize(n));
    }

    const UINT vertexCount = (UINT)vertices.size();
    std::vector<GpuMeshlet> meshlets;
    std::vector<UINT> unique;
    std::vector<UINT> prims;
    if (!BuildMeshlets(indices, vertexCount, meshlets, unique, prims))
        return false;

    auto upload = [&](const void* data, UINT bytes, ComPtr<ID3D12Resource>& dst)
    {
        ComPtr<ID3D12Resource> up;
        dst = d3dUtil::CreateDefaultBuffer(device, cmdList, data, bytes, up);
        mUploads.push_back(up);
    };
    upload(vertices.data(), (UINT)(vertices.size() * sizeof(GpuVertex)), mVertices);
    upload(meshlets.data(), (UINT)(meshlets.size() * sizeof(GpuMeshlet)), mMeshlets);
    upload(unique.data(), (UINT)(unique.size() * sizeof(UINT)), mUnique);
    upload(prims.data(), (UINT)(prims.size() * sizeof(UINT)), mPrims);

    mVertexCount = vertexCount;
    mTriangleCount = (UINT)(indices.size() / 3);
    mMeshletCount = (UINT)meshlets.size();
    mMinY = 0.0f;
    const float longest = (std::max)(spanX, (std::max)(spanY, spanZ));
    mFitScale = 28.0f / (std::max)(longest, 0.001f);

    BoundingBox local;
    local.Center = XMFLOAT3(0.0f, 0.5f * spanY, 0.0f);
    local.Extents = XMFLOAT3(0.5f * spanX, 0.5f * spanY, 0.5f * spanZ);
    SetLocalBounds(local);

    mAlbedo = std::make_shared<Texture>();
    if (!mAlbedo->Load(device, cmdList, texPath))
        mAlbedo->Create1x1RGBA8(device, cmdList, 180, 40, 30, 255);

    mCB = std::make_unique<UploadBuffer<MeshConstants>>(device, 1, true);
    return mMeshletCount > 0;
}

bool AppleObject::BuildPipeline(ID3D12Device* device)
{
    ComPtr<ID3DBlob> ms = LoadCso(L"apple_mesh.ms.cso");
    ComPtr<ID3DBlob> ps = LoadCso(L"apple_mesh.ps.cso");
    if (!ms || !ps)
        return false;

    CD3DX12_DESCRIPTOR_RANGE range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0);
    CD3DX12_ROOT_PARAMETER params[2];
    params[0].InitAsConstantBufferView(0);
    params[1].InitAsDescriptorTable(1, &range);
    CD3DX12_STATIC_SAMPLER_DESC samp(
        0,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP);
    CD3DX12_ROOT_SIGNATURE_DESC rs(2, params, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_NONE);
    ComPtr<ID3DBlob> sig;
    ComPtr<ID3DBlob> err;
    ThrowIfFailed(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, sig.GetAddressOf(), err.GetAddressOf()));
    ThrowIfFailed(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&mRootSignature)));

    struct alignas(void*) MeshStream
    {
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> Root;
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> MS;
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> PS;
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> Blend;
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> SampleMask;
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> Raster;
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> Depth;
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> Topology;
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> RTs;
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> Dsv;
        StreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> Sample;
    } stream;

    stream.Root.Data = mRootSignature.Get();
    stream.MS.Data = { ms->GetBufferPointer(), ms->GetBufferSize() };
    stream.PS.Data = { ps->GetBufferPointer(), ps->GetBufferSize() };
    stream.Blend.Data = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    stream.SampleMask.Data = UINT_MAX;
    stream.Raster.Data = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    stream.Raster.Data.CullMode = D3D12_CULL_MODE_NONE;
    stream.Depth.Data = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    stream.Topology.Data = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    stream.RTs.Data.NumRenderTargets = 2;
    stream.RTs.Data.RTFormats[0] = GBuffer::AlbedoFormat;
    stream.RTs.Data.RTFormats[1] = GBuffer::NormalFormat;
    stream.Dsv.Data = GBuffer::DepthFormat;
    stream.Sample.Data.Count = 1;

    ComPtr<ID3D12Device2> device2;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device2))))
        return false;
    D3D12_PIPELINE_STATE_STREAM_DESC desc{};
    desc.SizeInBytes = sizeof(stream);
    desc.pPipelineStateSubobjectStream = &stream;
    const HRESULT hr = device2->CreatePipelineState(&desc, IID_PPV_ARGS(&mPSO));
    if (FAILED(hr))
    {
        OutputDebugStringA("Mesh PSO creation failed\n");
        return false;
    }
    return true;
}
